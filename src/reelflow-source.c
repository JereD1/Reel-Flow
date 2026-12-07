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
 *   - Each clip is a private "reelflow_clip" (reelflow-clip.c): ReelFlow's
 *     own player, which applies the clip's trim, slow-motion and zoom.
 *   - A little before the current clip reaches its blend point, the next
 *     enabled clip is opened paused at its In point. When it is ready and
 *     the blend point arrives, it starts playing and the transition fades
 *     the picture from the current clip to it.
 *   - Sound: each clip's decoded audio is captured (audio capture callback)
 *     and re-output as this source's own audio. During a blend the outgoing
 *     clip's audio is faded out and mixed into the incoming clip's audio
 *     (equal-power curve). Doing it this way makes ReelFlow behave like a
 *     normal Media Source: Audio Mixer entry, monitoring, filters, tracks.
 *   - All playlist switching happens in video_tick (graphics thread). UI
 *     callbacks (media controls, settings) only set requests under a mutex.
 */

#include <obs-module.h>
#include <util/darray.h>
#include <util/deque.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>
#include <plugin-support.h>

#include "reelflow-clip.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define S_PLAYLIST "playlist"
#define S_FADE_MS "fade_ms"
#define S_LOOP "loop"
#define S_CLIP_EDITS "clip_edits" /* object: clip path -> {in, out, fade, enabled, markers} */

/* Open the next clip this long before it is needed. */
#define PRELOAD_MS 2000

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
	DARRAY(struct rf_edit) edits; /* same order as files */
	obs_source_t *cur;            /* clip currently shown (or fading in) */
	char *cur_path;
	size_t index;          /* index of cur in files */
	obs_source_t *pending; /* next clip, opening paused at its In point */
	size_t pending_index;
	bool pending_now; /* switch to pending as soon as it is ready */
	int pending_fade;
	int fade_ms;
	bool loop;
	bool stopped;     /* user pressed stop, or playlist finished */
	bool needs_start; /* start playlist on next tick */
	enum cd_request request;
	size_t request_index; /* target for REQ_SELECT */
	int consecutive_errors;

	volatile bool transitioning;

	/* audio (guarded by audio_mutex; never call into OBS's audio capture
	 * add/remove functions while holding it) */
	pthread_mutex_t audio_mutex;
	obs_source_t *a_lead;                      /* clip whose audio is output (ref held via cur) */
	obs_source_t *a_out;                       /* clip fading out (we hold this ref) */
	uint64_t fade_start, fade_end;             /* os_gettime_ns() */
	struct deque out_fifo[MAX_AUDIO_CHANNELS]; /* faded-out samples waiting to be mixed */
	DARRAY(float) mixbuf[MAX_AUDIO_CHANNELS];
	DARRAY(float) tmpbuf;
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
	da_free(cd->edits);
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

static const struct rf_edit *get_edit(struct reelflow *cd, size_t index)
{
	static struct rf_edit none;
	if (index < cd->edits.num)
		return &cd->edits.array[index];
	rf_edit_init(&none);
	return &none;
}

static bool clip_enabled(struct reelflow *cd, size_t index)
{
	return index < cd->files.num && get_edit(cd, index)->enabled;
}

/* How long clip `index` blends into the next one. */
static int fade_for(struct reelflow *cd, size_t index)
{
	const struct rf_edit *e = get_edit(cd, index);
	return e->fade_ms >= 0 ? e->fade_ms : cd->fade_ms;
}

/* ------------------------------------------------------------------------- */
/* Audio                                                                     */

#define HALF_PI 1.57079632679f

static void clear_fifo(struct reelflow *cd)
{
	for (size_t ch = 0; ch < MAX_AUDIO_CHANNELS; ch++)
		deque_free(&cd->out_fifo[ch]);
}

/* Called from each clip's media thread with its decoded audio, already in
 * OBS's output format (float planar, output sample rate and channels). */
static void clip_audio_cb(void *param, obs_source_t *src, const struct audio_data *ad, bool muted)
{
	UNUSED_PARAMETER(muted);
	struct reelflow *cd = param;
	audio_t *audio = obs_get_audio();
	size_t channels = audio_output_get_channels(audio);
	uint32_t rate = audio_output_get_sample_rate(audio);
	uint32_t frames = ad->frames;

	if (!frames || channels > MAX_AUDIO_CHANNELS)
		return;

	pthread_mutex_lock(&cd->audio_mutex);

	uint64_t now = os_gettime_ns();
	bool fading = cd->a_out != NULL;
	float t = 1.0f;
	if (fading && cd->fade_end > cd->fade_start) {
		t = now <= cd->fade_start
			    ? 0.0f
			    : (float)((double)(now - cd->fade_start) / (double)(cd->fade_end - cd->fade_start));
		if (t > 1.0f)
			t = 1.0f;
	}

	if (fading && src == cd->a_out) {
		/* Outgoing clip: fade out and queue for mixing. */
		float g = cosf(t * HALF_PI);
		da_resize(cd->tmpbuf, frames);
		for (size_t ch = 0; ch < channels; ch++) {
			const float *in = (const float *)ad->data[ch];
			for (uint32_t i = 0; i < frames; i++)
				cd->tmpbuf.array[i] = in ? in[i] * g : 0.0f;
			deque_push_back(&cd->out_fifo[ch], cd->tmpbuf.array, frames * sizeof(float));

			/* never let it lag behind by more than half a second */
			size_t max = (rate / 2) * sizeof(float);
			if (cd->out_fifo[ch].size > max)
				deque_pop_front(&cd->out_fifo[ch], NULL, cd->out_fifo[ch].size - max);
		}

	} else if (src == cd->a_lead) {
		/* Current clip: fade in (if blending), mix in the outgoing clip,
		 * and output as ReelFlow's audio. */
		float g = fading ? sinf(t * HALF_PI) : 1.0f;
		size_t avail = fading ? cd->out_fifo[0].size / sizeof(float) : 0;
		size_t take = avail < frames ? avail : frames;

		struct obs_source_audio out = {0};
		da_resize(cd->tmpbuf, frames);
		for (size_t ch = 0; ch < channels; ch++) {
			da_resize(cd->mixbuf[ch], frames);
			float *m = cd->mixbuf[ch].array;
			const float *in = (const float *)ad->data[ch];
			for (uint32_t i = 0; i < frames; i++)
				m[i] = in ? in[i] * g : 0.0f;

			if (take) {
				deque_pop_front(&cd->out_fifo[ch], cd->tmpbuf.array, take * sizeof(float));
				for (size_t i = 0; i < take; i++)
					m[i] += cd->tmpbuf.array[i];
			}

			out.data[ch] = (const uint8_t *)m;
		}

		out.frames = frames;
		out.speakers = (enum speaker_layout)channels;
		out.format = AUDIO_FORMAT_FLOAT_PLANAR;
		out.samples_per_sec = rate;
		out.timestamp = ad->timestamp;
		obs_source_output_audio(cd->source, &out);
	}

	pthread_mutex_unlock(&cd->audio_mutex);
}

/* End any audio fade-out in progress. audio_mutex must NOT be held. */
static void drop_outgoing_audio(struct reelflow *cd)
{
	pthread_mutex_lock(&cd->audio_mutex);
	obs_source_t *out = cd->a_out;
	cd->a_out = NULL;
	clear_fifo(cd);
	pthread_mutex_unlock(&cd->audio_mutex);

	if (out) {
		obs_source_remove_audio_capture_callback(out, clip_audio_cb, cd);
		obs_source_release(out);
	}
}

/* Stop outputting audio from the current clip. audio_mutex must NOT be held. */
static void drop_lead_audio(struct reelflow *cd)
{
	pthread_mutex_lock(&cd->audio_mutex);
	cd->a_lead = NULL;
	pthread_mutex_unlock(&cd->audio_mutex);
	if (cd->cur)
		obs_source_remove_audio_capture_callback(cd->cur, clip_audio_cb, cd);
}

/* ------------------------------------------------------------------------- */
/* Playback                                                                  */

static void drop_pending(struct reelflow *cd)
{
	obs_source_release(cd->pending);
	cd->pending = NULL;
	cd->pending_now = false;
}

/* Open clip `index` paused at its In point, ready to be shown.
 * Must be called with cd->mutex held. */
static void prepare_clip(struct reelflow *cd, size_t index)
{
	if (cd->pending && cd->pending_index == index)
		return;
	drop_pending(cd);
	if (index >= cd->files.num)
		return;
	cd->pending = rf_clip_create(cd->files.array[index], get_edit(cd, index), true);
	cd->pending_index = index;
}

/* Start the pending clip and blend into it. Must be called with cd->mutex
 * held, from the graphics thread, once rf_clip_ready(cd->pending). */
static void show_pending(struct reelflow *cd, int fade_ms)
{
	obs_source_t *next = cd->pending;
	size_t index = cd->pending_index;
	cd->pending = NULL;
	cd->pending_now = false;
	if (!next)
		return;

	bool fade = fade_ms > 0 && cd->cur;

	/* A blend still running from before ends now. */
	drop_outgoing_audio(cd);
	obs_source_add_audio_capture_callback(next, clip_audio_cb, cd);
	rf_clip_play(next, true);

	if (fade) {
		os_atomic_set_bool(&cd->transitioning, true);
		if (!obs_transition_start(cd->transition, OBS_TRANSITION_MODE_AUTO, (uint32_t)fade_ms, next)) {
			os_atomic_set_bool(&cd->transitioning, false);
			obs_transition_set(cd->transition, next);
		}
	} else {
		obs_transition_set(cd->transition, next);
	}

	/* Audio: the new clip leads; the old one fades out (or stops at once). */
	obs_source_t *old = cd->cur;
	pthread_mutex_lock(&cd->audio_mutex);
	cd->a_lead = next;
	if (fade) {
		uint64_t now = os_gettime_ns();
		cd->a_out = old; /* our reference moves to a_out */
		cd->fade_start = now;
		cd->fade_end = now + (uint64_t)fade_ms * 1000000ULL;
		old = NULL;
	}
	pthread_mutex_unlock(&cd->audio_mutex);

	/* The transition keeps its own references; drop ours to the old clip. */
	if (old) {
		obs_source_remove_audio_capture_callback(old, clip_audio_cb, cd);
		obs_source_release(old);
	}
	cd->cur = next;
	bfree(cd->cur_path);
	cd->cur_path = bstrdup(cd->files.array[index]);
	cd->index = index;
	cd->stopped = false;

	obs_log(LOG_INFO, "[ReelFlow] playing %zu/%zu: %s (fade %d ms)", index + 1, cd->files.num, cd->cur_path,
		fade_ms);
}

/* Jump to clip `index`: open it and blend in as soon as it is ready. */
static void select_clip(struct reelflow *cd, size_t index)
{
	if (index >= cd->files.num)
		return;
	prepare_clip(cd, index);
	cd->pending_now = true;
	cd->pending_fade = cd->cur ? fade_for(cd, cd->index) : 0;
}

static void stop_playback(struct reelflow *cd)
{
	drop_pending(cd);
	drop_outgoing_audio(cd);
	drop_lead_audio(cd);
	obs_transition_set(cd->transition, NULL);
	obs_source_release(cd->cur);
	cd->cur = NULL;
	bfree(cd->cur_path);
	cd->cur_path = NULL;
	cd->stopped = true;
}

/* First enabled clip at or after `from` (wrapping if `wrap`), or SIZE_MAX. */
static size_t find_enabled(struct reelflow *cd, size_t from, bool wrap)
{
	size_t n = cd->files.num;
	for (size_t k = 0; k < n; k++) {
		size_t i = from + k;
		if (i >= n) {
			if (!wrap)
				return SIZE_MAX;
			i -= n;
		}
		if (clip_enabled(cd, i))
			return i;
	}
	return SIZE_MAX;
}

/* Index of the enabled clip after cur, or SIZE_MAX if the playlist is finished. */
static size_t next_index(struct reelflow *cd)
{
	if (!cd->files.num)
		return SIZE_MAX;
	size_t from = cd->index < cd->files.num ? cd->index + 1 : 0;
	return find_enabled(cd, from, cd->loop);
}

static size_t prev_index(struct reelflow *cd)
{
	size_t n = cd->files.num;
	for (size_t k = 1; k <= n; k++) {
		size_t base = cd->index < n ? cd->index : 0;
		size_t i = (base + n * 2 - k) % n;
		if (clip_enabled(cd, i))
			return i;
	}
	return SIZE_MAX;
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

	obs_data_t *edits = obs_data_get_obj(settings, S_CLIP_EDITS);
	da_resize(cd->edits, cd->files.num);
	for (size_t i = 0; i < cd->files.num; i++) {
		obs_data_t *obj = edits ? obs_data_get_obj(edits, cd->files.array[i]) : NULL;
		rf_edit_from_data(&cd->edits.array[i], obj);
		obs_data_release(obj);
	}
	obs_data_release(edits);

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
		cd->index = SIZE_MAX; /* next clip will be the first enabled one */
	else if (cd->cur)
		rf_clip_set_edit(cd->cur, get_edit(cd, cd->index)); /* new zooms/slow-mo apply now */

	/* The clip we had lined up may have been edited, moved or unticked:
	 * drop it; the tick opens the right one again with the new edits. */
	if (cd->pending) {
		bool now = cd->pending_now;
		size_t idx = cd->pending_index;
		drop_pending(cd);
		if (now && idx < cd->files.num)
			select_clip(cd, idx);
	}

	/* Auto-start when the source is created (or gets its first clips), but
	 * never restart after the user pressed Stop: saving an edit also comes
	 * through here. */
	if (!cd->cur && !cd->stopped && cd->files.num)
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
	pthread_mutex_init(&cd->audio_mutex, NULL);
	da_init(cd->files);

	cd->transition = obs_source_create_private("fade_transition", "reelflow-fade", NULL);
	if (!cd->transition) {
		obs_log(LOG_ERROR, "[ReelFlow] could not create fade transition");
		pthread_mutex_destroy(&cd->mutex);
		pthread_mutex_destroy(&cd->audio_mutex);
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
	drop_pending(cd);
	drop_outgoing_audio(cd);
	drop_lead_audio(cd);
	obs_source_release(cd->cur);

	free_files(cd);
	bfree(cd->cur_path);
	clear_fifo(cd);
	for (size_t ch = 0; ch < MAX_AUDIO_CHANNELS; ch++)
		da_free(cd->mixbuf[ch]);
	da_free(cd->tmpbuf);
	pthread_mutex_destroy(&cd->mutex);
	pthread_mutex_destroy(&cd->audio_mutex);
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

	/* Audio fade-out finished? (small margin for buffered audio) */
	pthread_mutex_lock(&cd->audio_mutex);
	bool fade_done = cd->a_out && os_gettime_ns() > cd->fade_end + 250000000ULL;
	pthread_mutex_unlock(&cd->audio_mutex);
	if (fade_done)
		drop_outgoing_audio(cd);

	enum cd_request req = cd->request;
	cd->request = REQ_NONE;

	switch (req) {
	case REQ_STOP:
		stop_playback(cd);
		goto unlock;
	case REQ_RESTART: {
		/* Finished playlist: start over from the top. */
		size_t n = (cd->index < cd->files.num && !cd->stopped) ? cd->index : find_enabled(cd, 0, true);
		if (n != SIZE_MAX)
			select_clip(cd, n);
		break;
	}
	case REQ_NEXT: {
		size_t n = find_enabled(cd, cd->index < cd->files.num ? cd->index + 1 : 0, true);
		if (n != SIZE_MAX)
			select_clip(cd, n);
		break;
	}
	case REQ_PREV: {
		size_t n = prev_index(cd);
		if (n != SIZE_MAX)
			select_clip(cd, n);
		break;
	}
	case REQ_SELECT:
		select_clip(cd, cd->request_index);
		break;
	case REQ_NONE:
		break;
	}

	if (!cd->cur && !cd->pending && cd->needs_start) {
		cd->needs_start = false;
		size_t n = find_enabled(cd, 0, false);
		if (n != SIZE_MAX)
			select_clip(cd, n);
	}

	/* A clip we asked for: show it the moment it is ready. */
	if (cd->pending && cd->pending_now) {
		if (rf_clip_failed(cd->pending)) {
			obs_log(LOG_WARNING, "[ReelFlow] can't play %s", cd->files.array[cd->pending_index]);
			size_t failed = cd->pending_index;
			drop_pending(cd);
			if (++cd->consecutive_errors < (int)cd->files.num) {
				size_t n = find_enabled(cd, failed + 1, cd->loop);
				if (n != SIZE_MAX && n != failed)
					select_clip(cd, n);
			}
		} else if (rf_clip_ready(cd->pending) && !os_atomic_load_bool(&cd->transitioning)) {
			cd->consecutive_errors = 0;
			show_pending(cd, cd->pending_fade);
		}
		goto unlock;
	}

	if (!cd->cur)
		goto unlock;

	enum obs_media_state state = obs_source_media_get_state(cd->cur);
	if (state == OBS_MEDIA_STATE_ERROR) {
		size_t n = next_index(cd);
		if (n == SIZE_MAX || ++cd->consecutive_errors >= (int)cd->files.num) {
			stop_playback(cd);
		} else {
			select_clip(cd, n);
			cd->pending_fade = 0;
		}
		goto unlock;
	}
	if (state == OBS_MEDIA_STATE_PAUSED)
		goto unlock; /* nothing moves while paused */

	/* Don't start another fade while one is still running. */
	if (os_atomic_load_bool(&cd->transitioning))
		goto unlock;

	const struct rf_edit *e = get_edit(cd, cd->index);
	int64_t duration = obs_source_media_get_duration(cd->cur);
	int64_t time = obs_source_media_get_time(cd->cur);

	/* Trimmed end: the clip "ends" at its Out point. */
	int64_t end = duration;
	if (e->out_ms > 0 && (end <= 0 || e->out_ms < end))
		end = e->out_ms;
	bool ended = state == OBS_MEDIA_STATE_ENDED;

	int64_t fade = fade_for(cd, cd->index);
	int64_t length = end - e->in_ms;
	if (length > 0 && fade > length / 2)
		fade = length / 2; /* short clips: never fade for more than half */

	/* Media time left. Slow motion stretches it, but blending a little
	 * early only matters in slowed tails, so this is close enough. */
	int64_t left = end > 0 ? end - time : INT64_MAX;

	size_t n = next_index(cd);
	if (n == SIZE_MAX) {
		if (ended)
			cd->stopped = true; /* playlist finished: hold the last frame */
		goto unlock;
	}

	/* Open the next clip ahead of time so the blend starts on cue. */
	if (ended || left <= fade + PRELOAD_MS)
		prepare_clip(cd, n);

	if (ended || left <= fade) {
		if (cd->pending && rf_clip_ready(cd->pending)) {
			show_pending(cd, ended ? 0 : (int)fade);
		} else if (cd->pending && rf_clip_failed(cd->pending)) {
			/* skip it: try the one after on the next tick */
			size_t bad = cd->pending_index;
			drop_pending(cd);
			size_t after = find_enabled(cd, bad + 1, cd->loop);
			if (after != SIZE_MAX && after != bad) {
				select_clip(cd, after);
				cd->pending_fade = ended ? 0 : (int)fade;
			}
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
		pthread_mutex_lock(&cd->mutex);
		cd->index = SIZE_MAX;
		cd->needs_start = true;
		pthread_mutex_unlock(&cd->mutex);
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
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA |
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
