/*
ReelFlow for OBS
Copyright (C) 2026 JereD1

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

/*
 * ReelFlow source (phase 1): a playlist of video clips where each clip
 * blends into the next one.
 *
 * How it works:
 *   - The source owns a private "fade_transition" (OBS's built-in Fade).
 *   - Each clip is a private "ffmpeg_source" (OBS's built-in Media Source).
 *   - When the current clip gets within `fade_ms` of its end, the next clip
 *     is created and the transition fades from the current clip to it. The
 *     transition handles both the picture and the sound crossfade.
 *   - All playlist switching happens in video_tick (graphics thread). UI
 *     callbacks (media controls, settings) only set requests under a mutex.
 */

#include <obs-module.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>
#include <plugin-support.h>

#include <stdlib.h>
#include <string.h>

#define S_PLAYLIST "playlist"
#define S_FADE_MS "fade_ms"
#define S_LOOP "loop"

#define T_(s) obs_module_text(s)

static const char *media_exts[] = {".mp4", ".mkv", ".mov",  ".webm", ".avi", ".flv", ".ts",
				   ".m4v", ".mpg", ".mpeg", ".gif",  ".wmv", NULL};

enum cd_request {
	REQ_NONE = 0,
	REQ_NEXT,
	REQ_PREV,
	REQ_RESTART,
	REQ_STOP,
	REQ_SELECT,
};

struct reelflow {
	obs_source_t *source;
	obs_source_t *transition;

	pthread_mutex_t mutex; /* guards everything below */
	DARRAY(char *) files;
	obs_source_t *cur; /* clip currently shown (or fading in) */
	char *cur_path;
	size_t index; /* index of cur in files */
	int fade_ms;
	bool loop;
	bool stopped;     /* user pressed stop, or playlist finished */
	bool needs_start; /* start playlist on next tick */
	enum cd_request request;
	size_t request_index; /* target for REQ_SELECT */
	int consecutive_errors;

	volatile bool transitioning;
	uint32_t width, height;
};

/* ------------------------------------------------------------------------- */
/* Playlist helpers                                                          */

static bool is_media_file(const char *path)
{
	const char *ext = strrchr(path, '.');
	if (!ext)
		return false;
	for (const char **e = media_exts; *e; e++) {
		if (astrcmpi(ext, *e) == 0)
			return true;
	}
	return false;
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void free_files(struct reelflow *cd)
{
	for (size_t i = 0; i < cd->files.num; i++)
		bfree(cd->files.array[i]);
	da_free(cd->files);
}

static void add_path(struct reelflow *cd, const char *path)
{
	os_dir_t *dir = os_opendir(path);
	if (!dir) {
		char *copy = bstrdup(path);
		da_push_back(cd->files, &copy);
		return;
	}

	/* A folder: add its media files, sorted by name. */
	DARRAY(char *) found;
	da_init(found);
	struct os_dirent *ent;
	while ((ent = os_readdir(dir)) != NULL) {
		if (ent->directory || !is_media_file(ent->d_name))
			continue;
		struct dstr full = {0};
		dstr_printf(&full, "%s/%s", path, ent->d_name);
		da_push_back(found, &full.array);
	}
	os_closedir(dir);

	if (found.num)
		qsort(found.array, found.num, sizeof(char *), cmp_str);
	for (size_t i = 0; i < found.num; i++)
		da_push_back(cd->files, &found.array[i]);
	da_free(found);
}

static obs_source_t *create_clip(const char *path)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_bool(s, "is_local_file", true);
	obs_data_set_string(s, "local_file", path);
	obs_data_set_bool(s, "looping", false);
	obs_data_set_bool(s, "restart_on_activate", false);
	obs_data_set_bool(s, "close_when_inactive", false);
	obs_data_set_bool(s, "clear_on_media_end", false); /* hold last frame during fade */
	obs_data_set_bool(s, "hw_decode", true);

	obs_source_t *clip = obs_source_create_private("ffmpeg_source", "reelflow-clip", s);
	obs_data_release(s);
	return clip;
}

/* Must be called with cd->mutex held, from the graphics thread. */
static void show_clip(struct reelflow *cd, size_t index, int fade_ms)
{
	if (index >= cd->files.num)
		return;

	const char *path = cd->files.array[index];
	obs_source_t *next = create_clip(path);
	if (!next)
		return;

	if (fade_ms > 0 && cd->cur) {
		os_atomic_set_bool(&cd->transitioning, true);
		if (!obs_transition_start(cd->transition, OBS_TRANSITION_MODE_AUTO, (uint32_t)fade_ms, next)) {
			os_atomic_set_bool(&cd->transitioning, false);
			obs_transition_set(cd->transition, next);
		}
	} else {
		obs_transition_set(cd->transition, next);
	}

	/* The transition keeps its own references; drop ours to the old clip. */
	obs_source_release(cd->cur);
	cd->cur = next;
	bfree(cd->cur_path);
	cd->cur_path = bstrdup(path);
	cd->index = index;
	cd->stopped = false;

	obs_log(LOG_INFO, "[ReelFlow] playing %zu/%zu: %s (fade %d ms)", index + 1, cd->files.num, path, fade_ms);
}

static void stop_playback(struct reelflow *cd)
{
	obs_transition_set(cd->transition, NULL);
	obs_source_release(cd->cur);
	cd->cur = NULL;
	cd->stopped = true;
}

/* Index of the clip after cur, or SIZE_MAX if the playlist is finished. */
static size_t next_index(struct reelflow *cd)
{
	if (!cd->files.num)
		return SIZE_MAX;
	size_t n = cd->index + 1;
	if (n >= cd->files.num)
		n = cd->loop ? 0 : SIZE_MAX;
	return n;
}

/* ------------------------------------------------------------------------- */
/* Source callbacks                                                          */

static const char *cd_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return T_("ReelFlow");
}

static void on_transition_stop(void *data, calldata_t *cd_)
{
	UNUSED_PARAMETER(cd_);
	struct reelflow *cd = data;
	os_atomic_set_bool(&cd->transitioning, false);
}

static void update_size(struct reelflow *cd)
{
	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi))
		return;
	if (ovi.base_width == cd->width && ovi.base_height == cd->height)
		return;
	cd->width = ovi.base_width;
	cd->height = ovi.base_height;
	obs_transition_set_size(cd->transition, cd->width, cd->height);
}

static void cd_update(void *data, obs_data_t *settings)
{
	struct reelflow *cd = data;

	pthread_mutex_lock(&cd->mutex);

	cd->fade_ms = (int)obs_data_get_int(settings, S_FADE_MS);
	cd->loop = obs_data_get_bool(settings, S_LOOP);

	free_files(cd);
	obs_data_array_t *arr = obs_data_get_array(settings, S_PLAYLIST);
	size_t count = obs_data_array_count(arr);
	for (size_t i = 0; i < count; i++) {
		obs_data_t *item = obs_data_array_item(arr, i);
		const char *path = obs_data_get_string(item, "value");
		if (path && *path)
			add_path(cd, path);
		obs_data_release(item);
	}
	obs_data_array_release(arr);

	/* Keep playing the current clip if it is still in the list; just fix
	 * up its position so "next" continues from the right place. */
	bool found = false;
	if (cd->cur_path) {
		for (size_t i = 0; i < cd->files.num; i++) {
			if (strcmp(cd->files.array[i], cd->cur_path) == 0) {
				cd->index = i;
				found = true;
				break;
			}
		}
	}
	if (!found)
		cd->index = SIZE_MAX; /* next clip will be index 0 */

	if (!cd->cur && cd->files.num)
		cd->needs_start = true;
	cd->consecutive_errors = 0;

	pthread_mutex_unlock(&cd->mutex);
}

/* ------------------------------------------------------------------------- */
/* Proc handlers, used by the dock                                           */

/* void select_index(int index): jump to a clip, blending into it. */
static void proc_select_index(void *data, calldata_t *params)
{
	struct reelflow *cd = data;
	long long index = calldata_int(params, "index");
	pthread_mutex_lock(&cd->mutex);
	if (index >= 0 && (size_t)index < cd->files.num) {
		cd->request = REQ_SELECT;
		cd->request_index = (size_t)index;
	}
	pthread_mutex_unlock(&cd->mutex);
}

/* void get_status(out int index, out int count, out string files)
 * files: every clip path (folders expanded), separated by '\n'.
 * index: the clip being shown, or -1. */
static void proc_get_status(void *data, calldata_t *params)
{
	struct reelflow *cd = data;
	struct dstr files = {0};

	pthread_mutex_lock(&cd->mutex);
	for (size_t i = 0; i < cd->files.num; i++) {
		if (i)
			dstr_cat_ch(&files, '\n');
		dstr_cat(&files, cd->files.array[i]);
	}
	long long index = (cd->cur && cd->index < cd->files.num) ? (long long)cd->index : -1;
	long long count = (long long)cd->files.num;
	pthread_mutex_unlock(&cd->mutex);

	calldata_set_int(params, "index", index);
	calldata_set_int(params, "count", count);
	calldata_set_string(params, "files", files.array ? files.array : "");
	dstr_free(&files);
}

static void *cd_create(obs_data_t *settings, obs_source_t *source)
{
	struct reelflow *cd = bzalloc(sizeof(*cd));
	cd->source = source;
	cd->index = SIZE_MAX;
	pthread_mutex_init(&cd->mutex, NULL);
	da_init(cd->files);

	cd->transition = obs_source_create_private("fade_transition", "reelflow-fade", NULL);
	if (!cd->transition) {
		obs_log(LOG_ERROR, "[ReelFlow] could not create fade transition");
		pthread_mutex_destroy(&cd->mutex);
		bfree(cd);
		return NULL;
	}
	obs_transition_set_scale_type(cd->transition, OBS_TRANSITION_SCALE_ASPECT);
	obs_transition_set_alignment(cd->transition, OBS_ALIGN_CENTER);
	update_size(cd);
	obs_source_add_active_child(source, cd->transition);

	signal_handler_connect(obs_source_get_signal_handler(cd->transition), "transition_stop", on_transition_stop,
			       cd);

	proc_handler_t *ph = obs_source_get_proc_handler(source);
	proc_handler_add(ph, "void select_index(int index)", proc_select_index, cd);
	proc_handler_add(ph, "void get_status(out int index, out int count, out string files)", proc_get_status, cd);

	cd_update(cd, settings);
	return cd;
}

static void cd_destroy(void *data)
{
	struct reelflow *cd = data;

	signal_handler_disconnect(obs_source_get_signal_handler(cd->transition), "transition_stop", on_transition_stop,
				  cd);
	obs_source_remove_active_child(cd->source, cd->transition);
	obs_transition_clear(cd->transition);
	obs_source_release(cd->transition);
	obs_source_release(cd->cur);

	free_files(cd);
	bfree(cd->cur_path);
	pthread_mutex_destroy(&cd->mutex);
	bfree(cd);
}

static void cd_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_FADE_MS, 1500);
	obs_data_set_default_bool(settings, S_LOOP, true);
}

static obs_properties_t *cd_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	struct dstr filter = {0};
	dstr_copy(&filter, T_("MediaFiles"));
	dstr_cat(&filter, " (");
	for (const char **e = media_exts; *e; e++) {
		dstr_cat(&filter, e == media_exts ? "*" : " *");
		dstr_cat(&filter, *e);
	}
	dstr_cat(&filter, ");;");
	dstr_cat(&filter, T_("AllFiles"));
	dstr_cat(&filter, " (*.*)");

	obs_properties_add_editable_list(props, S_PLAYLIST, T_("Playlist"), OBS_EDITABLE_LIST_TYPE_FILES, filter.array,
					 NULL);
	dstr_free(&filter);

	obs_property_t *p = obs_properties_add_int_slider(props, S_FADE_MS, T_("FadeDuration"), 0, 10000, 100);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, T_("FadeDuration.Description"));

	obs_properties_add_bool(props, S_LOOP, T_("Loop"));
	return props;
}

static void cd_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct reelflow *cd = data;

	update_size(cd);

	pthread_mutex_lock(&cd->mutex);

	enum cd_request req = cd->request;
	cd->request = REQ_NONE;

	switch (req) {
	case REQ_STOP:
		stop_playback(cd);
		goto unlock;
	case REQ_RESTART:
		if (cd->files.num)
			show_clip(cd, cd->index < cd->files.num ? cd->index : 0, 0);
		goto unlock;
	case REQ_NEXT: {
		size_t n = cd->index + 1 < cd->files.num ? cd->index + 1 : 0;
		show_clip(cd, n, cd->cur ? cd->fade_ms : 0);
		goto unlock;
	}
	case REQ_PREV: {
		size_t n = (cd->index == 0 || cd->index >= cd->files.num) ? cd->files.num - 1 : cd->index - 1;
		if (cd->files.num)
			show_clip(cd, n, cd->cur ? cd->fade_ms : 0);
		goto unlock;
	}
	case REQ_SELECT:
		if (cd->request_index < cd->files.num)
			show_clip(cd, cd->request_index, cd->cur ? cd->fade_ms : 0);
		goto unlock;
	case REQ_NONE:
		break;
	}

	if (!cd->cur) {
		if (cd->needs_start && cd->files.num) {
			cd->needs_start = false;
			show_clip(cd, 0, 0);
		}
		goto unlock;
	}

	enum obs_media_state state = obs_source_media_get_state(cd->cur);

	if (state == OBS_MEDIA_STATE_ERROR) {
		/* Bad or missing file: skip it with a cut, but give up if the
		 * whole playlist is failing. */
		if (++cd->consecutive_errors >= (int)cd->files.num) {
			obs_log(LOG_WARNING, "[ReelFlow] every clip failed to open; stopping");
			stop_playback(cd);
			goto unlock;
		}
		size_t n = next_index(cd);
		if (n == SIZE_MAX)
			stop_playback(cd);
		else
			show_clip(cd, n, 0);
		goto unlock;
	}

	if (state == OBS_MEDIA_STATE_PLAYING)
		cd->consecutive_errors = 0;

	/* Don't start another fade while one is still running. */
	if (os_atomic_load_bool(&cd->transitioning))
		goto unlock;

	int64_t duration = obs_source_media_get_duration(cd->cur);
	int64_t time = obs_source_media_get_time(cd->cur);
	bool ended = state == OBS_MEDIA_STATE_ENDED;

	int64_t fade = cd->fade_ms;
	if (duration > 0 && fade > duration / 2)
		fade = duration / 2; /* short clips: never fade for more than half */

	bool near_end = state == OBS_MEDIA_STATE_PLAYING && duration > 0 && time > 0 && duration - time <= fade;

	if (near_end || ended) {
		size_t n = next_index(cd);
		if (n == SIZE_MAX) {
			if (ended)
				cd->stopped = true; /* hold the last frame */
		} else {
			show_clip(cd, n, ended ? 0 : (int)fade);
		}
	}

unlock:
	pthread_mutex_unlock(&cd->mutex);
}

static void cd_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct reelflow *cd = data;
	obs_source_video_render(cd->transition);
}

static uint32_t cd_get_width(void *data)
{
	struct reelflow *cd = data;
	return cd->width;
}

static uint32_t cd_get_height(void *data)
{
	struct reelflow *cd = data;
	return cd->height;
}

/*
 * Audio: OBS doesn't allow a composite source to also be an audio source,
 * and only audio sources get an Audio Mixer entry (volume, monitoring,
 * filters). So ReelFlow is a plain audio source that supplies its own mix:
 * each audio tick, OBS renders the private Fade transition first (it is
 * our child in enum_active_sources), then calls this to take the result
 * (track 1, already crossfaded) and feed it in as this source's audio.
 */
static bool cd_audio_mix(void *data, uint64_t *ts_out, struct audio_output_data *audio_output, size_t channels,
			 size_t sample_rate)
{
	UNUSED_PARAMETER(sample_rate);
	struct reelflow *cd = data;
	obs_source_t *tr = cd->transition;

	if (obs_source_audio_pending(tr))
		return false;

	uint64_t ts = obs_source_get_audio_timestamp(tr);
	if (!ts)
		return false;

	struct obs_source_audio_mix child;
	obs_source_get_audio_mix(tr, &child);

	for (size_t ch = 0; ch < channels; ch++)
		memcpy(audio_output->data[ch], child.output[0].data[ch], AUDIO_OUTPUT_FRAMES * sizeof(float));

	*ts_out = ts;
	return true;
}

static void cd_enum_sources(void *data, obs_source_enum_proc_t cb, void *param)
{
	struct reelflow *cd = data;
	cb(cd->source, cd->transition, param);
}

/* ------------------------------------------------------------------------- */
/* Media controls (also gives OBS hotkeys and the media control bar for free) */

static obs_source_t *get_cur_ref(struct reelflow *cd)
{
	pthread_mutex_lock(&cd->mutex);
	obs_source_t *cur = obs_source_get_ref(cd->cur);
	pthread_mutex_unlock(&cd->mutex);
	return cur;
}

static void set_request(struct reelflow *cd, enum cd_request req)
{
	pthread_mutex_lock(&cd->mutex);
	cd->request = req;
	if (req != REQ_STOP && !cd->cur)
		cd->needs_start = true;
	pthread_mutex_unlock(&cd->mutex);
}

static void cd_play_pause(void *data, bool pause)
{
	struct reelflow *cd = data;
	obs_source_t *cur = get_cur_ref(cd);
	if (cur) {
		obs_source_media_play_pause(cur, pause);
		obs_source_release(cur);
	} else if (!pause) {
		set_request(cd, REQ_RESTART);
	}
}

static void cd_restart(void *data)
{
	set_request(data, REQ_RESTART);
}

static void cd_stop(void *data)
{
	set_request(data, REQ_STOP);
}

static void cd_next(void *data)
{
	set_request(data, REQ_NEXT);
}

static void cd_previous(void *data)
{
	set_request(data, REQ_PREV);
}

static int64_t cd_get_duration(void *data)
{
	obs_source_t *cur = get_cur_ref(data);
	int64_t d = cur ? obs_source_media_get_duration(cur) : 0;
	obs_source_release(cur);
	return d;
}

static int64_t cd_get_time(void *data)
{
	obs_source_t *cur = get_cur_ref(data);
	int64_t t = cur ? obs_source_media_get_time(cur) : 0;
	obs_source_release(cur);
	return t;
}

static void cd_set_time(void *data, int64_t ms)
{
	obs_source_t *cur = get_cur_ref(data);
	if (cur) {
		obs_source_media_set_time(cur, ms);
		obs_source_release(cur);
	}
}

static enum obs_media_state cd_get_state(void *data)
{
	struct reelflow *cd = data;
	obs_source_t *cur = get_cur_ref(cd);
	enum obs_media_state s = cur ? obs_source_media_get_state(cur) : OBS_MEDIA_STATE_STOPPED;
	obs_source_release(cur);
	return s;
}

struct obs_source_info reelflow_source_info = {
	.id = "reelflow_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA |
			OBS_SOURCE_DO_NOT_DUPLICATE,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.get_name = cd_get_name,
	.create = cd_create,
	.destroy = cd_destroy,
	.update = cd_update,
	.get_defaults = cd_get_defaults,
	.get_properties = cd_get_properties,
	.video_tick = cd_video_tick,
	.video_render = cd_video_render,
	.get_width = cd_get_width,
	.get_height = cd_get_height,
	.audio_mix = cd_audio_mix,
	.enum_active_sources = cd_enum_sources,
	.enum_all_sources = cd_enum_sources,
	.media_play_pause = cd_play_pause,
	.media_restart = cd_restart,
	.media_stop = cd_stop,
	.media_next = cd_next,
	.media_previous = cd_previous,
	.media_get_duration = cd_get_duration,
	.media_get_time = cd_get_time,
	.media_set_time = cd_set_time,
	.media_get_state = cd_get_state,
};
