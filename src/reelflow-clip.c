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
 * ReelFlow clip player (see reelflow-clip.h).
 *
 * One decoder thread per clip:
 *   - Seeking jumps to the keyframe before the target, then decodes and
 *     throws away frames until it reaches the exact target frame, so trims
 *     and scrubbing are frame-accurate.
 *   - Playback is paced against a clock that maps media time to wall time
 *     through the clip's speed map (slow-motion markers), so the speed can
 *     change at any frame without reopening the file.
 *   - Video frames are handed to OBS as soon as they are due (async,
 *     unbuffered); audio is converted to OBS's format and time-stamped on
 *     the same clock. While slowed, audio is stretched (lower pitch) or
 *     muted, per marker.
 *   - Slow motion and zoom ease in and out of each marker. Zoom is drawn
 *     by a private filter on the clip that scales part of the frame up to
 *     the full size, following the playback clock between frames.
 */

#include <obs-module.h>
#include <graphics/vec4.h>
#include <util/platform.h>
#include <util/threading.h>
#include <plugin-support.h>

#include "reelflow-clip.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Edits                                                                     */

void rf_edit_init(struct rf_edit *edit)
{
	memset(edit, 0, sizeof(*edit));
	edit->fade_ms = -1;
	edit->enabled = true;
}

static double clampd(double v, double lo, double hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

void rf_edit_from_data(struct rf_edit *edit, obs_data_t *obj)
{
	rf_edit_init(edit);
	if (!obj)
		return;

	edit->in_ms = obs_data_get_int(obj, "in");
	edit->out_ms = obs_data_get_int(obj, "out");
	if (obs_data_has_user_value(obj, "fade"))
		edit->fade_ms = (int)obs_data_get_int(obj, "fade");
	if (obs_data_has_user_value(obj, "enabled"))
		edit->enabled = obs_data_get_bool(obj, "enabled");
	if (edit->in_ms < 0)
		edit->in_ms = 0;
	if (edit->out_ms > 0 && edit->out_ms <= edit->in_ms)
		edit->out_ms = 0;

	obs_data_array_t *arr = obs_data_get_array(obj, "markers");
	size_t count = obs_data_array_count(arr);
	for (size_t i = 0; i < count && edit->num_markers < RF_MAX_MARKERS; i++) {
		obs_data_t *mo = obs_data_array_item(arr, i);
		struct rf_marker m = {0};
		const char *type = obs_data_get_string(mo, "type");
		m.type = strcmp(type, "slow") == 0 ? RF_MARKER_SLOW
						   : (strcmp(type, "cut") == 0 ? RF_MARKER_CUT : RF_MARKER_ZOOM);
		m.start_ms = obs_data_get_int(mo, "start");
		m.end_ms = obs_data_get_int(mo, "end");
		m.zoom = obs_data_has_user_value(mo, "zoom") ? obs_data_get_double(mo, "zoom") : 1.5;
		m.x = obs_data_has_user_value(mo, "x") ? obs_data_get_double(mo, "x") : 0.5;
		m.y = obs_data_has_user_value(mo, "y") ? obs_data_get_double(mo, "y") : 0.5;
		m.speed = obs_data_has_user_value(mo, "speed") ? obs_data_get_double(mo, "speed") : 0.5;
		m.mute = obs_data_get_bool(mo, "mute");
		m.zoom = clampd(m.zoom, 1.0, 4.0);
		m.x = clampd(m.x, 0.0, 1.0);
		m.y = clampd(m.y, 0.0, 1.0);
		m.speed = clampd(m.speed, 0.1, 1.0);
		if (m.start_ms < 0)
			m.start_ms = 0;
		if (m.end_ms > m.start_ms)
			edit->markers[edit->num_markers++] = m;
		obs_data_release(mo);
	}
	obs_data_array_release(arr);
}

/* Slow motion and zoom ease in and out over this long (or a third of a
 * short marker), instead of jumping. */
#define RAMP_MS 600.0

static double ease(double k)
{
	k = clampd(k, 0.0, 1.0);
	return k * k * (3.0 - 2.0 * k); /* smoothstep */
}

/* 0..1: how far into marker m media time t is (eased in, held, eased out). */
static double marker_weight(const struct rf_marker *m, double t)
{
	double a = (double)m->start_ms, b = (double)m->end_ms;
	if (t < a || t >= b)
		return 0.0;
	double ramp = (b - a) / 3.0 < RAMP_MS ? (b - a) / 3.0 : RAMP_MS;
	if (ramp <= 0.0)
		return 1.0;
	if (t < a + ramp)
		return ease((t - a) / ramp);
	if (t > b - ramp)
		return ease((b - t) / ramp);
	return 1.0;
}

/* Playback speed inside slow marker m at media time t. */
static double marker_speed(const struct rf_marker *m, double t)
{
	return 1.0 + (m->speed - 1.0) * marker_weight(m, t);
}

/* Extra wall time slow marker m adds while playing media range [a, b]. */
static double slow_extra(const struct rf_marker *m, double a, double b)
{
	if (a < (double)m->start_ms)
		a = (double)m->start_ms;
	if (b > (double)m->end_ms)
		b = (double)m->end_ms;
	if (b <= a)
		return 0.0;
	/* Simpson's rule over 1/speed - 1; smooth, so few steps are plenty. */
	const int n = 32;
	double h = (b - a) / n;
	double sum = 0.0;
	for (int i = 0; i <= n; i++) {
		double f = 1.0 / marker_speed(m, a + h * i) - 1.0;
		sum += f * (i == 0 || i == n ? 1.0 : (i % 2 ? 4.0 : 2.0));
	}
	return sum * h / 3.0;
}

/* Wall-clock ms needed to play media time 0..t, given the slow markers. */
static double wall_ms(const struct rf_edit *e, double t)
{
	double w = t;
	for (size_t i = 0; i < e->num_markers; i++) {
		const struct rf_marker *m = &e->markers[i];
		if (m->type == RF_MARKER_SLOW) {
			w += slow_extra(m, 0.0, t);
		} else if (m->type == RF_MARKER_CUT) {
			/* cut pieces take no time at all */
			double b = (double)m->end_ms < t ? (double)m->end_ms : t;
			if (b > (double)m->start_ms)
				w -= b - (double)m->start_ms;
		}
	}
	return w;
}

/* If media time t is inside a cut piece: where playback continues after it
 * (following cuts that touch). Otherwise -1. */
static int64_t cut_end_at(const struct rf_edit *e, int64_t t)
{
	int64_t end = -1;
	for (bool moved = true; moved;) {
		moved = false;
		int64_t at = end >= 0 ? end : t;
		for (size_t i = 0; i < e->num_markers; i++) {
			const struct rf_marker *m = &e->markers[i];
			if (m->type == RF_MARKER_CUT && at >= m->start_ms && at < m->end_ms) {
				end = m->end_ms;
				moved = true;
			}
		}
	}
	return end;
}

/* Where playback of the clip starts: its In point, or after a cut there. */
static int64_t start_ms(const struct rf_edit *e)
{
	int64_t end = cut_end_at(e, e->in_ms);
	return end >= 0 ? end : e->in_ms;
}

double rf_edit_play_ms(const struct rf_edit *edit, int64_t from_ms, int64_t to_ms)
{
	return wall_ms(edit, (double)to_ms) - wall_ms(edit, (double)from_ms);
}

/* Media time reached `w` wall ms after media time `from` (inverse of wall_ms). */
static double media_after(const struct rf_edit *e, double from, double w)
{
	if (w <= 0.0)
		return from;
	double target = wall_ms(e, from) + w;
	double lo = from, hi = from + w; /* never faster than normal speed... */
	for (size_t i = 0; i < e->num_markers; i++) {
		const struct rf_marker *m = &e->markers[i];
		if (m->type == RF_MARKER_CUT && (double)m->end_ms > from)
			hi += (double)(m->end_ms - m->start_ms); /* ...except over cuts */
	}
	for (int i = 0; i < 24 && hi - lo > 0.05; i++) {
		double mid = (lo + hi) * 0.5;
		if (wall_ms(e, mid) < target)
			lo = mid;
		else
			hi = mid;
	}
	return (lo + hi) * 0.5;
}

static const struct rf_marker *slow_at(const struct rf_edit *e, int64_t t)
{
	for (size_t i = 0; i < e->num_markers; i++) {
		const struct rf_marker *m = &e->markers[i];
		if (m->type == RF_MARKER_SLOW && t >= m->start_ms && t < m->end_ms)
			return m;
	}
	return NULL;
}

/* Zoom factor and focus at media time t (1.0 = no zoom). */
static double zoom_at(const struct rf_edit *e, double t, double *fx, double *fy)
{
	for (size_t i = 0; i < e->num_markers; i++) {
		const struct rf_marker *m = &e->markers[i];
		if (m->type != RF_MARKER_ZOOM)
			continue;
		double k = marker_weight(m, t);
		if (k <= 0.0)
			continue;
		*fx = m->x;
		*fy = m->y;
		return 1.0 + (m->zoom - 1.0) * k;
	}
	return 1.0;
}

/* ------------------------------------------------------------------------- */
/* Player                                                                    */

struct rf_clip {
	obs_source_t *source;
	obs_source_t *zoom; /* our zoom filter on the clip */
	char *path;

	pthread_mutex_t mutex; /* guards the fields down to `anchor_media` */
	struct rf_edit edit;
	bool paused;
	bool stop;
	int64_t seek_req; /* -1 = none */
	bool reanchor;
	uint64_t anchor_sys; /* os_gettime_ns() when anchor_media was shown */
	int64_t anchor_media;

	volatile bool ready;
	volatile bool failed;
	volatile bool ended;
	volatile long long cur_ms;
	volatile long long duration_ms;

	os_event_t *wake;
	pthread_t thread;
	bool thread_ok;

	/* decoder state, decoder thread only */
	AVFormatContext *fmt;
	AVCodecContext *vctx;
	AVCodecContext *actx;
	int vidx;
	int aidx;
	AVPacket *pkt;
	AVFrame *frame;
	int64_t start_us;
	struct SwrContext *swr;
	int swr_in_rate;
	int swr_in_fmt;
	AVChannelLayout swr_in_layout;
	uint8_t **abuf;
	int abuf_samples;
	struct SwsContext *sws;
	uint8_t *sws_data[4];
	int sws_linesize[4];
	int sws_w, sws_h;
	uint32_t out_rate;
	size_t out_ch;
};

static void wake_thread(struct rf_clip *c)
{
	os_event_signal(c->wake);
}

/* ---- opening ---- */

static AVCodecContext *open_codec(AVFormatContext *fmt, int idx)
{
	if (idx < 0)
		return NULL;
	AVStream *st = fmt->streams[idx];
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec)
		return NULL;
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return NULL;
	if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
		avcodec_free_context(&ctx);
		return NULL;
	}
	ctx->pkt_timebase = st->time_base;
	ctx->thread_count = 0;
	if (avcodec_open2(ctx, codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		return NULL;
	}
	return ctx;
}

static bool open_file(struct rf_clip *c)
{
	if (avformat_open_input(&c->fmt, c->path, NULL, NULL) < 0) {
		obs_log(LOG_WARNING, "[ReelFlow] can't open %s", c->path);
		return false;
	}
	if (avformat_find_stream_info(c->fmt, NULL) < 0)
		return false;

	c->vidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	c->aidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_AUDIO, -1, c->vidx, NULL, 0);
	c->vctx = open_codec(c->fmt, c->vidx);
	c->actx = open_codec(c->fmt, c->aidx);
	if (!c->vctx) {
		obs_log(LOG_WARNING, "[ReelFlow] no playable video in %s", c->path);
		return false;
	}
	if (!c->actx)
		c->aidx = -1;

	for (unsigned i = 0; i < c->fmt->nb_streams; i++) {
		if ((int)i != c->vidx && (int)i != c->aidx)
			c->fmt->streams[i]->discard = AVDISCARD_ALL;
	}

	c->start_us = c->fmt->start_time != AV_NOPTS_VALUE ? c->fmt->start_time : 0;
	c->duration_ms = c->fmt->duration > 0 ? c->fmt->duration / 1000 : 0;
	c->pkt = av_packet_alloc();
	c->frame = av_frame_alloc();

	audio_t *audio = obs_get_audio();
	c->out_rate = audio_output_get_sample_rate(audio);
	c->out_ch = audio_output_get_channels(audio);
	return c->pkt && c->frame;
}

static void close_file(struct rf_clip *c)
{
	if (c->sws)
		sws_freeContext(c->sws);
	if (c->sws_data[0])
		av_freep(&c->sws_data[0]);
	if (c->abuf) {
		av_freep(&c->abuf[0]);
		av_freep(&c->abuf);
	}
	swr_free(&c->swr);
	av_channel_layout_uninit(&c->swr_in_layout);
	av_frame_free(&c->frame);
	av_packet_free(&c->pkt);
	avcodec_free_context(&c->vctx);
	avcodec_free_context(&c->actx);
	avformat_close_input(&c->fmt);
}

/* ---- time ---- */

static int64_t frame_ms(struct rf_clip *c, AVFrame *f, int idx)
{
	int64_t pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
	if (pts == AV_NOPTS_VALUE)
		return c->cur_ms;
	int64_t ms = av_rescale_q(pts, c->fmt->streams[idx]->time_base, (AVRational){1, 1000});
	return ms - c->start_us / 1000;
}

/* os time at which media time t is due. Call with mutex held. */
static uint64_t due_ns(struct rf_clip *c, int64_t t)
{
	double delta = wall_ms(&c->edit, (double)t) - wall_ms(&c->edit, (double)c->anchor_media);
	int64_t ns = (int64_t)c->anchor_sys + (int64_t)(delta * 1000000.0);
	return ns > 0 ? (uint64_t)ns : 0;
}

/* ---- video ---- */

static enum video_format to_obs_format(int fmt, bool *full)
{
	*full = false;
	switch (fmt) {
	case AV_PIX_FMT_YUVJ420P:
		*full = true;
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_YUV420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_YUYV422:
		return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_UYVY422:
		return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YUVJ422P:
		*full = true;
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUVJ444P:
		*full = true;
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_YUV444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_RGBA:
		*full = true;
		return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA:
		*full = true;
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_BGR0:
		*full = true;
		return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_YUV422P10LE:
		return VIDEO_FORMAT_I210;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

static enum video_colorspace to_obs_colorspace(const AVFrame *f, uint8_t *trc)
{
	*trc = VIDEO_TRC_DEFAULT;
	switch (f->colorspace) {
	case AVCOL_SPC_BT709:
		return f->color_trc == AVCOL_TRC_IEC61966_2_1 ? VIDEO_CS_SRGB : VIDEO_CS_709;
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_FCC:
		return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
	case AVCOL_SPC_BT2020_CL:
		if (f->color_trc == AVCOL_TRC_ARIB_STD_B67) {
			*trc = VIDEO_TRC_HLG;
			return VIDEO_CS_2100_HLG;
		}
		if (f->color_trc == AVCOL_TRC_SMPTE2084) {
			*trc = VIDEO_TRC_PQ;
			return VIDEO_CS_2100_PQ;
		}
		return VIDEO_CS_709;
	default:
		return f->height >= 720 ? VIDEO_CS_709 : VIDEO_CS_601;
	}
}

static void output_video(struct rf_clip *c, AVFrame *f, uint64_t ts)
{
	struct obs_source_frame of = {0};
	bool full = false;
	enum video_format vf = to_obs_format(f->format, &full);
	if (f->color_range == AVCOL_RANGE_JPEG)
		full = true;

	if (vf == VIDEO_FORMAT_NONE || f->linesize[0] < 0) {
		/* Unusual format: convert to I420. */
		if (!c->sws_data[0] || c->sws_w != f->width || c->sws_h != f->height) {
			if (c->sws_data[0])
				av_freep(&c->sws_data[0]);
			if (av_image_alloc(c->sws_data, c->sws_linesize, f->width, f->height, AV_PIX_FMT_YUV420P, 32) <
			    0)
				return;
			c->sws_w = f->width;
			c->sws_h = f->height;
		}
		c->sws = sws_getCachedContext(c->sws, f->width, f->height, f->format, f->width, f->height,
					      AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
		if (!c->sws)
			return;
		sws_scale(c->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, c->sws_data,
			  c->sws_linesize);
		for (int i = 0; i < 4; i++) {
			of.data[i] = c->sws_data[i];
			of.linesize[i] = (uint32_t)c->sws_linesize[i];
		}
		vf = VIDEO_FORMAT_I420;
	} else {
		for (int i = 0; i < 4 && i < MAX_AV_PLANES; i++) {
			of.data[i] = f->data[i];
			of.linesize[i] = (uint32_t)f->linesize[i];
		}
	}

	uint8_t trc;
	enum video_colorspace cs = to_obs_colorspace(f, &trc);
	of.width = (uint32_t)f->width;
	of.height = (uint32_t)f->height;
	of.timestamp = ts;
	of.format = vf;
	of.full_range = full;
	of.trc = trc;
	video_format_get_parameters_for_format(cs, full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL, vf, of.color_matrix,
					       of.color_range_min, of.color_range_max);
	obs_source_output_video(c->source, &of);
}

/* ---- audio ---- */

static void output_audio(struct rf_clip *c, AVFrame *f)
{
	int64_t t = frame_ms(c, f, c->aidx);

	pthread_mutex_lock(&c->mutex);
	struct rf_edit *e = &c->edit;
	bool outside = t < e->in_ms || (e->out_ms > 0 && t >= e->out_ms) || cut_end_at(e, t) >= 0;
	const struct rf_marker *slow = slow_at(e, t);
	bool mute = slow && slow->mute;
	/* Average speed over this block of sound, so the pitch glides through
	 * the slow-motion ramps instead of jumping. */
	double speed = 1.0;
	if (slow && f->sample_rate > 0 && f->nb_samples > 0) {
		double len = (double)f->nb_samples * 1000.0 / (double)f->sample_rate;
		double wall = wall_ms(e, (double)t + len) - wall_ms(e, (double)t);
		if (wall > 0.0)
			speed = clampd(len / wall, 0.1, 1.0);
	}
	/* Just resumed (or started after opening paused): the anchor is from
	 * when it stopped, so sound decoded before the next picture would be
	 * stamped in the past. Restart the clock from now, as the picture will. */
	if (c->reanchor && !c->paused) {
		c->anchor_sys = os_gettime_ns();
		c->anchor_media = c->cur_ms;
		c->reanchor = false;
	}
	uint64_t ts = due_ns(c, t);
	pthread_mutex_unlock(&c->mutex);

	if (outside || mute || c->out_ch == 0)
		return;

	/* (Re)create the resampler when the input format changes. */
	if (!c->swr || c->swr_in_rate != f->sample_rate || c->swr_in_fmt != f->format ||
	    av_channel_layout_compare(&c->swr_in_layout, &f->ch_layout) != 0) {
		swr_free(&c->swr);
		AVChannelLayout out_layout;
		av_channel_layout_default(&out_layout, (int)c->out_ch);
		if (swr_alloc_set_opts2(&c->swr, &out_layout, AV_SAMPLE_FMT_FLTP, (int)c->out_rate, &f->ch_layout,
					f->format, f->sample_rate, 0, NULL) < 0 ||
		    swr_init(c->swr) < 0) {
			swr_free(&c->swr);
			av_channel_layout_uninit(&out_layout);
			return;
		}
		av_channel_layout_uninit(&out_layout);
		av_channel_layout_uninit(&c->swr_in_layout);
		av_channel_layout_copy(&c->swr_in_layout, &f->ch_layout);
		c->swr_in_rate = f->sample_rate;
		c->swr_in_fmt = f->format;
	}

	int need = swr_get_out_samples(c->swr, f->nb_samples);
	if (need <= 0)
		return;
	if (need > c->abuf_samples) {
		if (c->abuf) {
			av_freep(&c->abuf[0]);
			av_freep(&c->abuf);
		}
		if (av_samples_alloc_array_and_samples(&c->abuf, NULL, (int)c->out_ch, need, AV_SAMPLE_FMT_FLTP, 0) <
		    0) {
			c->abuf_samples = 0;
			return;
		}
		c->abuf_samples = need;
	}

	int got = swr_convert(c->swr, c->abuf, need, (const uint8_t **)f->extended_data, f->nb_samples);
	if (got <= 0)
		return;

	struct obs_source_audio a = {0};
	for (size_t ch = 0; ch < c->out_ch && ch < MAX_AV_PLANES; ch++)
		a.data[ch] = c->abuf[ch];
	a.frames = (uint32_t)got;
	a.speakers = (enum speaker_layout)c->out_ch;
	a.format = AUDIO_FORMAT_FLOAT_PLANAR;
	/* Slowed: declare a lower rate so OBS stretches it to fill the time. */
	a.samples_per_sec = (uint32_t)((double)c->out_rate * speed + 0.5);
	a.timestamp = ts;
	obs_source_output_audio(c->source, &a);
}

/* ---- playback loop ---- */

enum wait_result { WAIT_SHOW, WAIT_ABORT, WAIT_END };

/* Wait until media time t is due. Handles pausing. WAIT_ABORT means a seek
 * or stop came in; WAIT_END means t is past the Out point. */
static enum wait_result wait_until_due(struct rf_clip *c, int64_t t, uint64_t *ts_out)
{
	for (;;) {
		pthread_mutex_lock(&c->mutex);
		if (c->stop || c->seek_req >= 0) {
			pthread_mutex_unlock(&c->mutex);
			return WAIT_ABORT;
		}
		if (c->edit.out_ms > 0 && t >= c->edit.out_ms) {
			pthread_mutex_unlock(&c->mutex);
			return WAIT_END;
		}
		if (c->paused) {
			c->reanchor = true;
			pthread_mutex_unlock(&c->mutex);
			os_event_timedwait(c->wake, 20);
			continue;
		}

		uint64_t now = os_gettime_ns();
		if (c->reanchor) {
			c->anchor_sys = now;
			c->anchor_media = c->cur_ms;
			c->reanchor = false;
		}
		uint64_t due = due_ns(c, t);

		/* Fell far behind (slow machine, debugger): resync instead of racing. */
		if (now > due + 500000000ULL) {
			c->anchor_sys = now;
			c->anchor_media = t;
			due = now;
		}
		pthread_mutex_unlock(&c->mutex);

		if (now >= due) {
			*ts_out = due;
			return WAIT_SHOW;
		}
		uint64_t wait_ms = (due - now) / 1000000ULL;
		if (wait_ms > 10)
			wait_ms = 10;
		if (wait_ms == 0)
			os_sleepto_ns(due);
		else
			os_event_timedwait(c->wake, (unsigned long)wait_ms);
	}
}

static void set_ended(struct rf_clip *c)
{
	c->ended = true;
}

/* Seek to target ms: decode forward from the keyframe before it and show
 * the first frame at or after it. */
static void do_seek(struct rf_clip *c, int64_t target)
{
	if (target < 0)
		target = 0;
	int64_t ts = target * 1000 + c->start_us;
	av_seek_frame(c->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
	avcodec_flush_buffers(c->vctx);
	if (c->actx)
		avcodec_flush_buffers(c->actx);
	c->ended = false;

	AVFrame *last = av_frame_alloc();
	bool shown = false;
	bool eof = false;

	while (!shown && !eof) {
		int r = av_read_frame(c->fmt, c->pkt);
		if (r < 0) {
			eof = true;
			avcodec_send_packet(c->vctx, NULL);
		} else if (c->pkt->stream_index == c->vidx) {
			avcodec_send_packet(c->vctx, c->pkt);
			av_packet_unref(c->pkt);
		} else {
			av_packet_unref(c->pkt); /* audio before the target is dropped */
			continue;
		}

		while (!shown && avcodec_receive_frame(c->vctx, c->frame) == 0) {
			int64_t t = frame_ms(c, c->frame, c->vidx);
			/* half a frame of tolerance */
			AVRational fr = c->fmt->streams[c->vidx]->avg_frame_rate;
			int64_t half = (fr.num > 0 && fr.den > 0) ? (int64_t)(500.0 * fr.den / fr.num) : 8;
			if (t + half < target) {
				av_frame_unref(last);
				av_frame_move_ref(last, c->frame);
				continue;
			}
			uint64_t now = os_gettime_ns();
			output_video(c, c->frame, now);
			pthread_mutex_lock(&c->mutex);
			c->cur_ms = t;
			c->anchor_sys = now;
			c->anchor_media = t;
			c->reanchor = c->paused;
			pthread_mutex_unlock(&c->mutex);
			av_frame_unref(c->frame);
			shown = true;
		}
	}

	if (!shown && last->buf[0]) {
		/* Target is past the last frame: show the last one. */
		uint64_t now = os_gettime_ns();
		int64_t t = frame_ms(c, last, c->vidx);
		output_video(c, last, now);
		pthread_mutex_lock(&c->mutex);
		c->cur_ms = t;
		c->anchor_sys = now;
		c->anchor_media = t;
		pthread_mutex_unlock(&c->mutex);
		shown = true;
	}
	av_frame_free(&last);

	if (eof)
		set_ended(c);
	if (shown)
		c->ready = true;
	else if (!c->ready)
		c->failed = true;
}

/* Decode one packet's worth. Returns false when playback should stop
 * stepping (seek requested, end reached). */
static bool decode_step(struct rf_clip *c)
{
	int r = av_read_frame(c->fmt, c->pkt);
	bool eof = r < 0;
	AVCodecContext *ctx = NULL;
	int idx = -1;

	if (eof) {
		/* drain both decoders */
		avcodec_send_packet(c->vctx, NULL);
		if (c->actx)
			avcodec_send_packet(c->actx, NULL);
	} else {
		idx = c->pkt->stream_index;
		ctx = idx == c->vidx ? c->vctx : (idx == c->aidx ? c->actx : NULL);
		if (ctx)
			avcodec_send_packet(ctx, c->pkt);
		av_packet_unref(c->pkt);
		if (!ctx)
			return true;
	}

	if (eof || ctx == c->actx) {
		while (c->actx && avcodec_receive_frame(c->actx, c->frame) == 0) {
			output_audio(c, c->frame);
			av_frame_unref(c->frame);
		}
	}
	if (eof || ctx == c->vctx) {
		while (avcodec_receive_frame(c->vctx, c->frame) == 0) {
			int64_t t = frame_ms(c, c->frame, c->vidx);
			/* Inside a cut piece: jump to where it ends (or stop, if
			 * the cut runs to the Out point). */
			pthread_mutex_lock(&c->mutex);
			int64_t skip_to = cut_end_at(&c->edit, t);
			bool past_out = skip_to >= 0 && ((c->edit.out_ms > 0 && skip_to >= c->edit.out_ms) ||
							 (c->duration_ms > 0 && skip_to >= c->duration_ms));
			if (skip_to >= 0 && !past_out && c->seek_req < 0)
				c->seek_req = skip_to;
			pthread_mutex_unlock(&c->mutex);
			if (skip_to >= 0) {
				av_frame_unref(c->frame);
				if (past_out)
					set_ended(c);
				return false;
			}

			uint64_t ts = 0;
			enum wait_result w = wait_until_due(c, t, &ts);
			if (w != WAIT_SHOW) {
				av_frame_unref(c->frame);
				if (w == WAIT_END)
					set_ended(c);
				return false;
			}
			output_video(c, c->frame, ts);
			c->cur_ms = t;
			av_frame_unref(c->frame);
		}
	}

	if (eof) {
		set_ended(c);
		return false;
	}
	return true;
}

static void *clip_thread(void *data)
{
	struct rf_clip *c = data;
	os_set_thread_name("reelflow-clip");

	if (!open_file(c)) {
		c->failed = true;
		close_file(c);
		return NULL;
	}

	pthread_mutex_lock(&c->mutex);
	int64_t start = start_ms(&c->edit);
	pthread_mutex_unlock(&c->mutex);
	do_seek(c, start);

	for (;;) {
		pthread_mutex_lock(&c->mutex);
		bool stop = c->stop;
		int64_t seek = c->seek_req;
		c->seek_req = -1;
		bool paused = c->paused;
		pthread_mutex_unlock(&c->mutex);

		if (stop)
			break;
		if (seek >= 0) {
			do_seek(c, seek);
			continue;
		}
		if (paused || c->ended || c->failed) {
			os_event_timedwait(c->wake, 20);
			continue;
		}
		decode_step(c);
	}

	close_file(c);
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* Zoom (ReelFlow's own filter)                                              */

/* A private filter on each clip that shows part of the picture scaled up to
 * the full frame. Unlike a crop, the clip keeps its size and the view moves
 * by fractions of a pixel, so zooms glide instead of stepping. */
struct rf_zoom {
	obs_source_t *source;
	gs_texrender_t *tex;
	/* set by the clip's video_tick, read when rendering (graphics thread) */
	double z, fx, fy;
};

static const char *zoom_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "ReelFlow Zoom";
}

static void *zoom_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct rf_zoom *zf = bzalloc(sizeof(*zf));
	zf->source = source;
	zf->z = 1.0;
	zf->fx = zf->fy = 0.5;
	return zf;
}

static void zoom_destroy(void *data)
{
	struct rf_zoom *zf = data;
	obs_enter_graphics();
	gs_texrender_destroy(zf->tex);
	obs_leave_graphics();
	bfree(zf);
}

static void zoom_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct rf_zoom *zf = data;
	obs_source_t *target = obs_filter_get_target(zf->source);
	uint32_t w = target ? obs_source_get_base_width(target) : 0;
	uint32_t h = target ? obs_source_get_base_height(target) : 0;
	double z = zf->z;
	if (!w || !h || z <= 1.0005) {
		obs_source_skip_video_filter(zf->source);
		return;
	}

	/* The part of the frame on show, kept inside the picture. */
	double vw = (double)w / z, vh = (double)h / z;
	double left = clampd(zf->fx * w - vw / 2.0, 0.0, w - vw);
	double top = clampd(zf->fy * h - vh / 2.0, 0.0, h - vh);

	if (!zf->tex)
		zf->tex = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	gs_texrender_reset(zf->tex);
	if (!gs_texrender_begin(zf->tex, w, h)) {
		obs_source_skip_video_filter(zf->source);
		return;
	}

	struct vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	/* Look at only that part: drawing the whole frame then fills the
	 * texture with it, scaled up with filtering. */
	gs_ortho((float)left, (float)(left + vw), (float)top, (float)(top + vh), -100.0f, 100.0f);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
	if (obs_source_process_filter_begin(zf->source, GS_RGBA, OBS_ALLOW_DIRECT_RENDERING))
		obs_source_process_filter_end(zf->source, obs_get_base_effect(OBS_EFFECT_DEFAULT), w, h);
	gs_blend_state_pop();
	gs_texrender_end(zf->tex);

	gs_texture_t *tex = gs_texrender_get_texture(zf->tex);
	gs_effect_t *def = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(def, "image");
	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_effect_set_texture_srgb(image, tex);
	while (gs_effect_loop(def, "Draw"))
		gs_draw_sprite(tex, 0, w, h);
	gs_enable_framebuffer_srgb(prev_srgb);
}

struct obs_source_info reelflow_zoom_info = {
	.id = "reelflow_zoom_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CAP_DISABLED,
	.get_name = zoom_get_name,
	.create = zoom_create,
	.destroy = zoom_destroy,
	.video_render = zoom_render,
};

/* Media time on screen right now, between decoded frames: from the
 * playback clock, so zooms move every rendered frame, even in slow motion. */
static double smooth_time(struct rf_clip *c)
{
	double cur = (double)c->cur_ms;
	if (c->paused || c->reanchor || !c->ready || c->ended)
		return cur;
	uint64_t now = os_gettime_ns();
	if (now <= c->anchor_sys)
		return cur;
	double t = media_after(&c->edit, (double)c->anchor_media, (double)(now - c->anchor_sys) / 1000000.0);
	/* never ahead of the picture by more than a frame or two */
	return clampd(t, cur, cur + 80.0);
}

static void update_zoom(struct rf_clip *c)
{
	struct rf_zoom *zf = c->zoom ? obs_obj_get_data(c->zoom) : NULL;
	if (!zf)
		return;
	pthread_mutex_lock(&c->mutex);
	double fx = 0.5, fy = 0.5;
	double z = zoom_at(&c->edit, smooth_time(c), &fx, &fy);
	pthread_mutex_unlock(&c->mutex);
	zf->z = z;
	zf->fx = fx;
	zf->fy = fy;
}

/* ------------------------------------------------------------------------- */
/* Source callbacks                                                          */

static const char *clip_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "ReelFlow Clip";
}

static void *clip_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct rf_clip *c = bzalloc(sizeof(*c));
	c->source = source;
	c->seek_req = -1;
	c->vidx = c->aidx = -1;
	rf_edit_init(&c->edit);
	pthread_mutex_init(&c->mutex, NULL);
	os_event_init(&c->wake, OS_EVENT_TYPE_AUTO);
	return c;
}

static void clip_destroy(void *data)
{
	struct rf_clip *c = data;
	if (c->thread_ok) {
		pthread_mutex_lock(&c->mutex);
		c->stop = true;
		pthread_mutex_unlock(&c->mutex);
		wake_thread(c);
		pthread_join(c->thread, NULL);
	}
	if (c->zoom) {
		obs_source_filter_remove(c->source, c->zoom);
		obs_source_release(c->zoom);
	}
	os_event_destroy(c->wake);
	pthread_mutex_destroy(&c->mutex);
	bfree(c->path);
	bfree(c);
}

static void clip_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	update_zoom(data);
}

static void clip_play_pause(void *data, bool pause)
{
	struct rf_clip *c = data;
	pthread_mutex_lock(&c->mutex);
	c->paused = pause;
	if (!pause) {
		c->reanchor = true;
		if (c->ended && c->seek_req < 0)
			c->seek_req = start_ms(&c->edit); /* play again from the start */
	}
	pthread_mutex_unlock(&c->mutex);
	wake_thread(c);
}

static void clip_restart(void *data)
{
	struct rf_clip *c = data;
	pthread_mutex_lock(&c->mutex);
	c->seek_req = start_ms(&c->edit);
	c->paused = false;
	c->reanchor = true;
	pthread_mutex_unlock(&c->mutex);
	wake_thread(c);
}

static void clip_stop(void *data)
{
	struct rf_clip *c = data;
	pthread_mutex_lock(&c->mutex);
	c->paused = true;
	c->seek_req = start_ms(&c->edit);
	pthread_mutex_unlock(&c->mutex);
	wake_thread(c);
}

static void clip_set_time(void *data, int64_t ms)
{
	struct rf_clip *c = data;
	pthread_mutex_lock(&c->mutex);
	c->seek_req = ms < 0 ? 0 : ms;
	pthread_mutex_unlock(&c->mutex);
	wake_thread(c);
}

static int64_t clip_get_time(void *data)
{
	struct rf_clip *c = data;
	return c->cur_ms;
}

static int64_t clip_get_duration(void *data)
{
	struct rf_clip *c = data;
	return c->duration_ms;
}

static enum obs_media_state clip_get_state(void *data)
{
	struct rf_clip *c = data;
	if (c->failed)
		return OBS_MEDIA_STATE_ERROR;
	if (!c->ready)
		return OBS_MEDIA_STATE_OPENING;
	if (c->ended)
		return OBS_MEDIA_STATE_ENDED;
	pthread_mutex_lock(&c->mutex);
	bool paused = c->paused;
	pthread_mutex_unlock(&c->mutex);
	return paused ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING;
}

struct obs_source_info reelflow_clip_info = {
	.id = "reelflow_clip",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA |
			OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CAP_DISABLED,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.get_name = clip_get_name,
	.create = clip_create,
	.destroy = clip_destroy,
	.video_tick = clip_video_tick,
	.media_play_pause = clip_play_pause,
	.media_restart = clip_restart,
	.media_stop = clip_stop,
	.media_set_time = clip_set_time,
	.media_get_time = clip_get_time,
	.media_get_duration = clip_get_duration,
	.media_get_state = clip_get_state,
};

/* ------------------------------------------------------------------------- */
/* Public API                                                                */

static struct rf_clip *clip_data(obs_source_t *clip)
{
	if (!clip || strcmp(obs_source_get_id(clip), reelflow_clip_info.id) != 0)
		return NULL;
	return obs_obj_get_data(clip);
}

obs_source_t *rf_clip_create(const char *path, const struct rf_edit *edit, bool start_paused)
{
	obs_source_t *src = obs_source_create_private(reelflow_clip_info.id, "reelflow-clip", NULL);
	struct rf_clip *c = clip_data(src);
	if (!c) {
		obs_source_release(src);
		return NULL;
	}

	/* We pace frames ourselves; show each one as soon as it arrives. */
	obs_source_set_async_unbuffered(src, true);

	c->path = bstrdup(path);
	if (edit)
		c->edit = *edit;
	c->paused = start_paused;
	c->reanchor = true;

	c->zoom = obs_source_create_private(reelflow_zoom_info.id, "reelflow-zoom", NULL);
	if (c->zoom)
		obs_source_filter_add(src, c->zoom);

	c->thread_ok = pthread_create(&c->thread, NULL, clip_thread, c) == 0;
	if (!c->thread_ok)
		c->failed = true;
	return src;
}

void rf_clip_set_edit(obs_source_t *clip, const struct rf_edit *edit)
{
	struct rf_clip *c = clip_data(clip);
	if (!c || !edit)
		return;
	pthread_mutex_lock(&c->mutex);
	c->edit = *edit;
	c->reanchor = true; /* speed map may have changed */
	pthread_mutex_unlock(&c->mutex);
	wake_thread(c);
}

bool rf_clip_ready(obs_source_t *clip)
{
	struct rf_clip *c = clip_data(clip);
	return c && c->ready;
}

bool rf_clip_failed(obs_source_t *clip)
{
	struct rf_clip *c = clip_data(clip);
	return !c || c->failed;
}

void rf_clip_play(obs_source_t *clip, bool play)
{
	struct rf_clip *c = clip_data(clip);
	if (c)
		clip_play_pause(c, !play);
}

void rf_clip_seek(obs_source_t *clip, int64_t ms)
{
	struct rf_clip *c = clip_data(clip);
	if (c)
		clip_set_time(c, ms);
}
