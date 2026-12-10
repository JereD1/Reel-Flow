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
 * ReelFlow clip player: a private media source that plays one clip with
 * its edits applied.
 *   - frame-accurate In/Out (seeks to the keyframe before, then decodes
 *     forward to the exact frame before showing anything)
 *   - slow-motion ranges (speed eases down and back up, mid-clip)
 *   - zoom ranges (our own zoom filter on the clip, eased in and out)
 *   - cut ranges (pieces removed from the middle; playback skips them)
 * Used by the playlist source and by the editor's preview.
 */

#pragma once

#include <obs.h>

#ifdef __cplusplus
extern "C" {
#endif

enum rf_marker_type {
	RF_MARKER_ZOOM = 0,
	RF_MARKER_SLOW = 1,
	RF_MARKER_CUT = 2, /* this part is cut out: playback jumps over it */
};

struct rf_marker {
	enum rf_marker_type type;
	int64_t start_ms;
	int64_t end_ms;
	double zoom;  /* zoom: 1.0 = none */
	double x, y;  /* zoom: focus point, 0..1 of the frame */
	double speed; /* slow: 0.1 .. 1.0 */
	bool mute;    /* slow: silence the sound while slowed */
};

#define RF_MAX_MARKERS 64

struct rf_edit {
	int64_t in_ms;
	int64_t out_ms; /* 0 = end of file */
	int fade_ms;    /* blend into the next clip; -1 = playlist default */
	bool enabled;   /* ticked in the playlist */
	size_t num_markers;
	struct rf_marker markers[RF_MAX_MARKERS];
};

/* Defaults: whole clip, playlist blend, enabled, no markers. */
void rf_edit_init(struct rf_edit *edit);

/* Read one clip's entry from "clip_edits" (NULL obj = defaults). */
void rf_edit_from_data(struct rf_edit *edit, obs_data_t *obj);

/* Wall-clock ms it takes to play media time from_ms..to_ms with the
 * edit's slow motion (eased ramps included). */
double rf_edit_play_ms(const struct rf_edit *edit, int64_t from_ms, int64_t to_ms);

/* Create a clip player. It opens the file, jumps to the In point and shows
 * that frame; with start_paused it then waits for rf_clip_play(). */
obs_source_t *rf_clip_create(const char *path, const struct rf_edit *edit, bool start_paused);

/* Replace the clip's edits while it plays (trims, speed, zoom). */
void rf_clip_set_edit(obs_source_t *clip, const struct rf_edit *edit);

/* True once the file is open and the first frame (at the In point or a
 * seek target) has been decoded and shown. */
bool rf_clip_ready(obs_source_t *clip);

/* True if the file could not be opened or decoded. */
bool rf_clip_failed(obs_source_t *clip);

/* Start or pause playback. */
void rf_clip_play(obs_source_t *clip, bool play);

/* Jump to a time in the file (ms), frame-accurately. Keeps paused/playing. */
void rf_clip_seek(obs_source_t *clip, int64_t ms);

extern struct obs_source_info reelflow_clip_info;
extern struct obs_source_info reelflow_zoom_info;

#ifdef __cplusplus
}
#endif
