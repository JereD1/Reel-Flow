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
 * Clip editor.
 *
 * Saved format, in the ReelFlow source's settings:
 *   "clip_edits": {
 *     "<clip path>": {
 *       "in": ms, "out": ms (0 = end of file), "fade": ms (absent = playlist default),
 *       "markers": [
 *         {"type": "zoom", "start": ms, "end": ms, "zoom": 1.5, "x": 0.5, "y": 0.5},
 *         {"type": "slow", "start": ms, "end": ms, "speed": 0.5, "mute": false}
 *       ],
 *       "enabled": bool (set by the dock's tick boxes; kept as is here)
 *     }
 *   }
 *
 * The editor has its own preview: a private ReelFlow clip player drawn into
 * a native window with obs_display. It never touches the live ReelFlow
 * source, so editing doesn't play anything on OBS's preview or program.
 * Its sound goes to the monitoring device only (never to stream/recording).
 */

#include "reelflow-editor.hpp"
#include "reelflow-clip.h"
#include "reelflow-media.hpp"

#include <obs-module.h>
#include <obs.hpp>
#if !defined(_WIN32) && !defined(__APPLE__)
#include <obs-nix-platform.h> /* obs_get_nix_platform() for the preview */
#endif

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

namespace {

const char *SOURCE_ID = "reelflow_source";
const int64_t MIN_MARKER_MS = 200;
const int64_t MIN_CLIP_MS = 500;
const int64_t NEW_MARKER_MS = 2000;

QString formatMs(int64_t ms, bool tenths = false)
{
	if (ms < 0)
		ms = 0;
	int64_t s = ms / 1000;
	QString out = QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
	if (tenths)
		out += QString(".%1").arg((ms % 1000) / 100);
	return out;
}

struct Marker {
	enum Type { Zoom = 0, Slow = 1 };
	Type type = Zoom;
	int64_t start = 0;
	int64_t end = 0;
	double zoom = 1.5; /* 1.0 = no zoom */
	double x = 0.5;    /* zoom focus, 0..1 of the frame */
	double y = 0.5;
	double speed = 0.5; /* 0.1 .. 1.0 of normal speed */
	bool mute = false;  /* slow-mo: silence instead of low-pitched sound */
};

/* ------------------------------------------------------------------------- */
/* Preview                                                                   */

class PreviewWidget : public QWidget {
public:
	explicit PreviewWidget(QWidget *parent) : QWidget(parent)
	{
		setAttribute(Qt::WA_PaintOnScreen);
		setAttribute(Qt::WA_StaticContents);
		setAttribute(Qt::WA_NoSystemBackground);
		setAttribute(Qt::WA_OpaquePaintEvent);
		setAttribute(Qt::WA_DontCreateNativeAncestors);
		setAttribute(Qt::WA_NativeWindow);
		setMinimumSize(320, 180);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	}

	~PreviewWidget() override
	{
		destroyDisplay();
		setClip(nullptr);
	}

	/* Takes its own reference. */
	void setClip(obs_source_t *clip)
	{
		obs_source_t *old;
		{
			std::lock_guard<std::mutex> lock(mutex);
			old = this->clip;
			this->clip = obs_source_get_ref(clip);
		}
		if (clip)
			obs_source_inc_showing(clip);
		if (old) {
			obs_source_dec_showing(old);
			obs_source_release(old);
		}
	}

	void destroyDisplay()
	{
		if (display) {
			obs_display_remove_draw_callback(display, draw, this);
			obs_display_destroy(display);
			display = nullptr;
		}
	}

	/* Rebuild the video surface. Windows can leave the preview blank (white)
	 * after the editor loses focus and gets it back; a fresh display
	 * draws again. */
	void recreateDisplay()
	{
		destroyDisplay();
		createDisplay();
		if (display) {
			QSize sz = pixelSize();
			obs_display_resize(display, sz.width(), sz.height());
		}
	}

	QPaintEngine *paintEngine() const override { return nullptr; }

protected:
	void paintEvent(QPaintEvent *) override { createDisplay(); }

	bool event(QEvent *e) override
	{
		/* the native window was replaced: the old display points at
		 * a window that no longer exists */
		if (e->type() == QEvent::WinIdChange)
			destroyDisplay();
		return QWidget::event(e);
	}

	void resizeEvent(QResizeEvent *e) override
	{
		QWidget::resizeEvent(e);
		createDisplay();
		if (display) {
			QSize sz = pixelSize();
			obs_display_resize(display, sz.width(), sz.height());
		}
	}

	void showEvent(QShowEvent *e) override
	{
		QWidget::showEvent(e);
		createDisplay();
	}

private:
	obs_display_t *display = nullptr;
	std::mutex mutex;
	obs_source_t *clip = nullptr;

	QSize pixelSize() const { return size() * devicePixelRatioF(); }

	void createDisplay()
	{
		if (display || !windowHandle() || !windowHandle()->isExposed())
			return;
		QSize sz = pixelSize();
		gs_init_data info = {};
		info.cx = sz.width();
		info.cy = sz.height();
		info.format = GS_BGRA;
		info.zsformat = GS_ZS_NONE;
#ifdef _WIN32
		info.window.hwnd = (void *)windowHandle()->winId();
#elif defined(__APPLE__)
		info.window.view = (id)windowHandle()->winId();
#else
		if (obs_get_nix_platform() != OBS_NIX_PLATFORM_X11_EGL)
			return; /* no preview on Wayland yet */
		info.window.id = windowHandle()->winId();
		info.window.display = obs_get_nix_platform_display();
#endif
		display = obs_display_create(&info, 0xFF101010);
		if (display)
			obs_display_add_draw_callback(display, draw, this);
	}

	/* Graphics thread: draw the clip scaled to fit, centred. */
	static void draw(void *param, uint32_t cx, uint32_t cy)
	{
		auto *self = static_cast<PreviewWidget *>(param);
		obs_source_t *src;
		{
			std::lock_guard<std::mutex> lock(self->mutex);
			src = obs_source_get_ref(self->clip);
		}
		if (!src)
			return;

		uint32_t sw = obs_source_get_width(src);
		uint32_t sh = obs_source_get_height(src);
		if (sw && sh && cx && cy) {
			double scale = std::min((double)cx / sw, (double)cy / sh);
			int w = (int)(sw * scale), h = (int)(sh * scale);
			int x = ((int)cx - w) / 2, y = ((int)cy - h) / 2;

			gs_viewport_push();
			gs_projection_push();
			gs_ortho(0.0f, (float)sw, 0.0f, (float)sh, -100.0f, 100.0f);
			gs_set_viewport(x, y, w, h);
			obs_source_video_render(src);
			gs_projection_pop();
			gs_viewport_pop();
		}
		obs_source_release(src);
	}
};

/* ------------------------------------------------------------------------- */
/* Timeline                                                                  */

class TimelineWidget : public QWidget {
public:
	std::function<void()> onChanged;     /* user changed trims or markers */
	std::function<void(int64_t)> onSeek; /* user clicked or scrubbed a time */
	std::function<void()> onSelect;      /* selected marker changed */

	QString path; /* for thumbnails and waveform */
	int64_t duration = 0;
	int64_t inMs = 0;
	int64_t outMs = 0;  /* 0 = end of file */
	int64_t cursor = 0; /* preview position */
	std::vector<Marker> markers;
	int selected = -1;

	explicit TimelineWidget(QWidget *parent) : QWidget(parent)
	{
		setMinimumHeight(totalHeight());
		setMinimumWidth(420);
		setMouseTracking(true);
		setFocusPolicy(Qt::StrongFocus);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	}

	int64_t effectiveOut() const { return outMs > 0 ? outMs : duration; }

	void addMarker(Marker::Type type, int64_t at)
	{
		if (duration < MIN_MARKER_MS)
			return;
		Marker m;
		m.type = type;
		m.start = std::clamp<int64_t>(at, 0, duration - MIN_MARKER_MS);
		m.end = std::min(m.start + NEW_MARKER_MS, duration);
		markers.push_back(m);
		selected = (int)markers.size() - 1;
		update();
		if (onSelect)
			onSelect();
		if (onChanged)
			onChanged();
	}

	void removeSelected()
	{
		if (selected < 0 || selected >= (int)markers.size())
			return;
		markers.erase(markers.begin() + selected);
		selected = -1;
		update();
		if (onSelect)
			onSelect();
		if (onChanged)
			onChanged();
	}

	QSize sizeHint() const override { return QSize(720, totalHeight()); }

protected:
	enum class Drag { None, In, Out, Move, Start, End, Scrub };

	static constexpr int LABEL_W = 66;
	static constexpr int MARGIN = 12;
	static constexpr int RULER_H = 20;
	static constexpr int TRACK_Y = 24;
	static constexpr int TRACK_H = 64;
	static constexpr int WAVE_H = 18;
	static constexpr int LANE_H = 24;
	static constexpr int ZOOM_Y = TRACK_Y + TRACK_H + 10;
	static constexpr int SLOW_Y = ZOOM_Y + LANE_H + 6;

	static int totalHeight() { return SLOW_Y + LANE_H + 10; }

	int x0() const { return LABEL_W; }
	int x1() const { return width() - MARGIN; }

	double msToX(int64_t ms) const
	{
		if (duration <= 0)
			return x0();
		return x0() + (double)ms / (double)duration * (x1() - x0());
	}

	int64_t xToMs(double x) const
	{
		if (duration <= 0 || x1() <= x0())
			return 0;
		double t = (x - x0()) / (double)(x1() - x0());
		return std::clamp<int64_t>((int64_t)(t * duration), 0, duration);
	}

	static int laneY(Marker::Type t) { return t == Marker::Zoom ? ZOOM_Y : SLOW_Y; }

	int laneAt(int y) const
	{
		if (y >= ZOOM_Y && y < ZOOM_Y + LANE_H)
			return Marker::Zoom;
		if (y >= SLOW_Y && y < SLOW_Y + LANE_H)
			return Marker::Slow;
		return -1;
	}

	/* Marker under the point in a lane; sets `edge` to Start/End/Move. */
	int markerAt(int lane, double x, Drag &edge) const
	{
		for (int i = (int)markers.size() - 1; i >= 0; i--) {
			const Marker &m = markers[i];
			if (m.type != lane)
				continue;
			double a = msToX(m.start), b = msToX(m.end);
			if (x < a - 5 || x > b + 5)
				continue;
			if (std::abs(x - a) <= 5)
				edge = Drag::Start;
			else if (std::abs(x - b) <= 5)
				edge = Drag::End;
			else
				edge = Drag::Move;
			return i;
		}
		return -1;
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		p.fillRect(rect(), rf_theme::bg);

		QFont small = font();
		small.setPointSizeF(small.pointSizeF() * 0.85);
		p.setFont(small);

		p.setPen(QColor(150, 155, 165));
		p.drawText(QRect(6, TRACK_Y, LABEL_W - 10, TRACK_H), Qt::AlignVCenter | Qt::AlignLeft, "Clip");
		p.drawText(QRect(6, ZOOM_Y, LABEL_W - 10, LANE_H), Qt::AlignVCenter | Qt::AlignLeft, "Zoom");
		p.drawText(QRect(6, SLOW_Y, LABEL_W - 10, LANE_H), Qt::AlignVCenter | Qt::AlignLeft, "Slow-mo");

		QRectF track(x0(), TRACK_Y, x1() - x0(), TRACK_H);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(58, 63, 75));
		p.drawRoundedRect(track, 4, 4);
		for (int lane : {ZOOM_Y, SLOW_Y}) {
			p.setBrush(QColor(40, 43, 52));
			p.drawRoundedRect(QRectF(x0(), lane, x1() - x0(), LANE_H), 4, 4);
		}

		if (duration <= 0) {
			p.setPen(QColor(200, 200, 200));
			p.drawText(track, Qt::AlignCenter, "Reading clip...");
			return;
		}

		/* Ruler: pick a step that leaves room for labels. */
		static const int64_t steps[] = {500,   1000,  2000,   5000,   10000, 15000,
						30000, 60000, 120000, 300000, 600000};
		int64_t step = steps[sizeof(steps) / sizeof(steps[0]) - 1];
		for (int64_t s : steps) {
			if (msToX(s) - msToX(0) >= 70) {
				step = s;
				break;
			}
		}
		p.setPen(QColor(110, 115, 125));
		for (int64_t t = 0; t <= duration; t += step) {
			double x = msToX(t);
			p.drawLine(QPointF(x, RULER_H - 6), QPointF(x, RULER_H));
			p.drawText(QRectF(x + 3, 0, 80, RULER_H - 4), Qt::AlignLeft | Qt::AlignVCenter,
				   formatMs(t, step < 1000));
		}

		/* The clip's frames and sound */
		{
			RfMediaInfo media = RfMediaCache::info(path);
			QPainterPath shape;
			shape.addRoundedRect(track, 4, 4);
			p.save();
			p.setClipPath(shape);
			QRectF film(track.left(), track.top(), track.width(), TRACK_H - WAVE_H);
			QRectF wave(track.left(), film.bottom(), track.width(), WAVE_H);
			rfPaintFilmstrip(p, film, media, 0, duration);
			p.fillRect(wave, rf_theme::waveBg);
			rfPaintWaveform(p, wave, media, 0, duration, rf_theme::wave);
			p.restore();
		}

		/* Trimmed-away parts */
		double inX = msToX(inMs), outX = msToX(effectiveOut());
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 150));
		if (inX > x0())
			p.drawRect(QRectF(x0(), TRACK_Y, inX - x0(), TRACK_H));
		if (outX < x1())
			p.drawRect(QRectF(outX, TRACK_Y, x1() - outX, TRACK_H));
		p.setPen(QPen(QColor(120, 170, 255, 160), 1));
		p.setBrush(Qt::NoBrush);
		p.drawRect(QRectF(inX, TRACK_Y + 0.5, outX - inX, TRACK_H - 1));

		/* In/Out handles */
		auto handle = [&](double x, QColor c, const char *label, bool left) {
			p.setPen(Qt::NoPen);
			p.setBrush(c);
			p.drawRect(QRectF(x - 2, TRACK_Y - 2, 4, TRACK_H + 4));
			QPainterPath flag;
			double dir = left ? 1 : -1;
			flag.moveTo(x, TRACK_Y - 2);
			flag.lineTo(x + dir * 10, TRACK_Y - 2);
			flag.lineTo(x, TRACK_Y + 8);
			flag.closeSubpath();
			p.drawPath(flag);
			p.setPen(c);
			QRectF r = left ? QRectF(x + 4, TRACK_Y + TRACK_H - 16, 30, 14)
					: QRectF(x - 34, TRACK_Y + TRACK_H - 16, 30, 14);
			p.drawText(r, (left ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter, label);
		};
		handle(inX, QColor(76, 175, 80), "IN", true);
		handle(outX, QColor(244, 67, 54), "OUT", false);

		/* Markers */
		for (int i = 0; i < (int)markers.size(); i++) {
			const Marker &m = markers[i];
			QRectF r(msToX(m.start), laneY(m.type) + 2, std::max(2.0, msToX(m.end) - msToX(m.start)),
				 LANE_H - 4);
			QColor c = m.type == Marker::Zoom ? QColor(61, 139, 253) : QColor(245, 166, 35);
			if (i != selected)
				c.setAlpha(190);
			p.setBrush(c);
			p.setPen(i == selected ? QPen(Qt::white, 2) : Qt::NoPen);
			p.drawRoundedRect(r, 3, 3);
			QString text = m.type == Marker::Zoom ? QString("%1x").arg(m.zoom, 0, 'f', 1)
							      : QString("%1%").arg(qRound(m.speed * 100));
			if (r.width() > 30) {
				p.setPen(Qt::white);
				p.drawText(r, Qt::AlignCenter, text);
			}
		}

		/* Playhead: where the preview is */
		int bottom = SLOW_Y + LANE_H;
		double x = msToX(cursor);
		p.setPen(QPen(QColor(255, 77, 77), 2));
		p.drawLine(QPointF(x, 4), QPointF(x, bottom));
		QPainterPath tri;
		tri.moveTo(x - 5, 0);
		tri.lineTo(x + 5, 0);
		tri.lineTo(x, 7);
		tri.closeSubpath();
		p.fillPath(tri, QColor(255, 77, 77));
	}

	void mousePressEvent(QMouseEvent *e) override
	{
		if (duration <= 0 || e->button() != Qt::LeftButton)
			return;
		double x = e->position().x();
		int y = (int)e->position().y();
		changed = false;

		if (y < TRACK_Y + TRACK_H + 4) {
			if (std::abs(x - msToX(inMs)) <= 6) {
				drag = Drag::In;
			} else if (std::abs(x - msToX(effectiveOut())) <= 6) {
				drag = Drag::Out;
			} else {
				drag = Drag::Scrub;
				scrubTo(x);
			}
			return;
		}

		int lane = laneAt(y);
		if (lane < 0)
			return;
		Drag edge = Drag::None;
		int hit = markerAt(lane, x, edge);
		if (hit != selected) {
			selected = hit;
			if (onSelect)
				onSelect();
		}
		if (hit >= 0) {
			drag = edge;
			grabOffset = xToMs(x) - markers[hit].start;
		}
		update();
	}

	void mouseMoveEvent(QMouseEvent *e) override
	{
		double x = e->position().x();
		int64_t t = xToMs(x);

		if (drag == Drag::None) {
			/* hover cursor */
			int y = (int)e->position().y();
			bool edge = false;
			if (duration > 0 && y < TRACK_Y + TRACK_H + 4)
				edge = std::abs(x - msToX(inMs)) <= 6 || std::abs(x - msToX(effectiveOut())) <= 6;
			int lane = laneAt(y);
			Drag d = Drag::None;
			if (duration > 0 && lane >= 0 && markerAt(lane, x, d) >= 0)
				edge = d == Drag::Start || d == Drag::End;
			setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
			return;
		}

		switch (drag) {
		case Drag::In:
			inMs = std::clamp<int64_t>(t, 0, effectiveOut() - MIN_CLIP_MS);
			changed = true;
			break;
		case Drag::Out: {
			int64_t o = std::clamp<int64_t>(t, inMs + MIN_CLIP_MS, duration);
			outMs = o >= duration - 50 ? 0 : o;
			changed = true;
			break;
		}
		case Drag::Scrub:
			scrubTo(x);
			break;
		case Drag::Move:
		case Drag::Start:
		case Drag::End: {
			if (selected < 0)
				break;
			Marker &m = markers[selected];
			if (drag == Drag::Move) {
				int64_t len = m.end - m.start;
				m.start = std::clamp<int64_t>(t - grabOffset, 0, duration - len);
				m.end = m.start + len;
			} else if (drag == Drag::Start) {
				m.start = std::clamp<int64_t>(t, 0, m.end - MIN_MARKER_MS);
			} else {
				m.end = std::clamp<int64_t>(t, m.start + MIN_MARKER_MS, duration);
			}
			changed = true;
			if (onSelect)
				onSelect();
			break;
		}
		default:
			break;
		}
		update();
	}

	void mouseReleaseEvent(QMouseEvent *) override
	{
		drag = Drag::None;
		if (changed && onChanged)
			onChanged();
		changed = false;
	}

	void mouseDoubleClickEvent(QMouseEvent *e) override
	{
		if (duration <= 0)
			return;
		int lane = laneAt((int)e->position().y());
		Drag d = Drag::None;
		if (lane >= 0 && markerAt(lane, e->position().x(), d) < 0)
			addMarker((Marker::Type)lane, xToMs(e->position().x()));
	}

	void keyPressEvent(QKeyEvent *e) override
	{
		if (e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace)
			removeSelected();
		else
			QWidget::keyPressEvent(e);
	}

private:
	Drag drag = Drag::None;
	int64_t grabOffset = 0;
	bool changed = false;

	void scrubTo(double x)
	{
		cursor = xToMs(x);
		if (onSeek)
			onSeek(cursor);
		update();
	}
};

/* ------------------------------------------------------------------------- */
/* Sequence: every clip of the playlist side by side, in play order          */

struct SeqClip {
	QString path;
	bool enabled = true;
	int64_t in = 0;  /* file time where the clip starts */
	int64_t out = 0; /* file time where it ends (0 = not known yet) */
	int64_t len = 0; /* how long it plays, slow motion included */
};

class SequenceWidget : public QWidget {
public:
	std::function<void(int, int64_t)> onPick; /* clip index, file time */

	std::vector<SeqClip> clips;
	int current = -1;   /* the clip loaded in the editor */
	int64_t cursor = 0; /* preview position, file time of the current clip */

	explicit SequenceWidget(QWidget *parent) : QWidget(parent)
	{
		setFixedHeight(TOTAL_H);
		setMinimumWidth(420);
		setMouseTracking(true);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		setToolTip(QString());
	}

	void setClips(std::vector<SeqClip> c, int cur)
	{
		clips = std::move(c);
		current = cur;
		relayout();
		update();
	}

	/* Keep the playhead on screen while the preview plays. */
	void follow()
	{
		double x = playheadX();
		if (x < 0)
			return;
		if (x - scrollX < 40 || x - scrollX > width() - 40) {
			scrollX = x - width() / 3.0;
			clampScroll();
		}
	}

protected:
	static constexpr int PAD = 12;
	static constexpr int RULER_H = 24;
	static constexpr int BLOCK_Y = 30;
	static constexpr int HEAD_H = 18;
	static constexpr int THUMB_H = 46;
	static constexpr int WAVE_H = 20;
	static constexpr int BLOCK_H = HEAD_H + THUMB_H + WAVE_H;
	static constexpr int TOTAL_H = BLOCK_Y + BLOCK_H + 12;
	static constexpr int GAP = 3;
	static constexpr int SKIPPED_W = 56; /* unticked clips don't play: fixed width */

	double zoom = 1.0;
	double scrollX = 0;
	int hover = -1;
	int pressed = -1;
	std::vector<QRectF> blocks;   /* content coordinates (before scrolling) */
	std::vector<int64_t> seqTime; /* play time where each clip starts */
	int64_t totalMs = 0;
	double contentW = 0;

	bool plays(int i) const { return clips[i].enabled && clips[i].len > 0; }

	double pxPerMs() const
	{
		int fixed = 0;
		for (int i = 0; i < (int)clips.size(); i++)
			fixed += (plays(i) ? 0 : SKIPPED_W) + GAP;
		double avail = std::max(100.0, (double)width() - 2 * PAD - fixed);
		return totalMs > 0 ? zoom * avail / (double)totalMs : 0.0;
	}

	void relayout()
	{
		totalMs = 0;
		for (int i = 0; i < (int)clips.size(); i++)
			if (plays(i))
				totalMs += clips[i].len;
		double pps = pxPerMs();
		blocks.clear();
		seqTime.clear();
		double x = PAD;
		int64_t t = 0;
		for (int i = 0; i < (int)clips.size(); i++) {
			double w = plays(i) ? std::max(6.0, clips[i].len * pps) : SKIPPED_W;
			blocks.push_back(QRectF(x, BLOCK_Y, w, BLOCK_H));
			seqTime.push_back(t);
			if (plays(i))
				t += clips[i].len;
			x += w + GAP;
		}
		contentW = x - GAP + PAD;
		clampScroll();
	}

	void clampScroll() { scrollX = std::clamp(scrollX, 0.0, std::max(0.0, contentW - width())); }

	/* Content x of a play time. */
	double timeToX(int64_t t) const
	{
		for (int i = 0; i < (int)clips.size(); i++) {
			if (!plays(i))
				continue;
			if (t <= seqTime[i] + clips[i].len) {
				double f = (double)(t - seqTime[i]) / (double)clips[i].len;
				return blocks[i].left() + std::clamp(f, 0.0, 1.0) * blocks[i].width();
			}
		}
		return blocks.empty() ? PAD : blocks.back().right();
	}

	double playheadX() const
	{
		if (current < 0 || current >= (int)clips.size())
			return -1;
		const SeqClip &c = clips[current];
		const QRectF &b = blocks[current];
		if (c.out <= c.in)
			return b.left();
		double f = (double)(cursor - c.in) / (double)(c.out - c.in);
		return b.left() + std::clamp(f, 0.0, 1.0) * b.width();
	}

	int blockAt(QPointF pos) const
	{
		double x = pos.x() + scrollX;
		for (int i = 0; i < (int)blocks.size(); i++)
			if (x >= blocks[i].left() && x <= blocks[i].right() && pos.y() >= RULER_H)
				return i;
		return -1;
	}

	int64_t fileTimeAt(int i, double viewX) const
	{
		const SeqClip &c = clips[i];
		const QRectF &b = blocks[i];
		double f = std::clamp((viewX + scrollX - b.left()) / std::max(1.0, b.width()), 0.0, 1.0);
		return c.in + (int64_t)(f * (double)std::max<int64_t>(0, c.out - c.in));
	}

	static QString rulerLabel(int64_t ms)
	{
		int64_t s = ms / 1000;
		return QString("%1:%2").arg(s / 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'));
	}

	void resizeEvent(QResizeEvent *e) override
	{
		QWidget::resizeEvent(e);
		relayout();
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		p.fillRect(rect(), rf_theme::bg);

		QFont small = font();
		small.setPointSizeF(small.pointSizeF() * 0.82);
		p.setFont(small);

		if (clips.empty()) {
			p.setPen(rf_theme::muted);
			p.drawText(rect(), Qt::AlignCenter, "No clips in the playlist yet");
			return;
		}

		/* Ruler: major ticks with labels, four minor ticks between. */
		double pps = pxPerMs();
		if (totalMs > 0 && pps > 0) {
			static const int64_t steps[] = {1000,  2000,   5000,   10000,  15000,  30000,
							60000, 120000, 300000, 600000, 1800000};
			int64_t step = steps[sizeof(steps) / sizeof(steps[0]) - 1];
			for (int64_t s : steps) {
				if (s * pps >= 90) {
					step = s;
					break;
				}
			}
			int64_t minor = step / 5;
			for (int64_t t = 0; t <= totalMs; t += minor) {
				double x = timeToX(t) - scrollX;
				if (x < -60 || x > width() + 2)
					continue;
				bool major = t % step == 0;
				p.setPen(QColor(85, 90, 100));
				p.drawLine(QPointF(x, RULER_H - (major ? 9 : 4)), QPointF(x, RULER_H));
				if (major) {
					p.setPen(rf_theme::muted);
					p.drawText(QRectF(x + 4, 2, 70, RULER_H - 10), Qt::AlignLeft | Qt::AlignVCenter,
						   rulerLabel(t));
				}
			}
		}

		/* Clips */
		for (int i = 0; i < (int)clips.size(); i++) {
			QRectF r = blocks[i].translated(-scrollX, 0);
			if (r.right() < 0 || r.left() > width())
				continue;
			const SeqClip &c = clips[i];
			RfMediaInfo media = RfMediaCache::info(c.path);

			QPainterPath shape;
			shape.addRoundedRect(r, 5, 5);
			p.save();
			p.setClipPath(shape);

			QRectF head(r.left(), r.top(), r.width(), HEAD_H);
			QRectF film(r.left(), head.bottom(), r.width(), THUMB_H);
			QRectF wave(r.left(), film.bottom(), r.width(), WAVE_H);

			p.fillRect(head, c.enabled ? rf_theme::accentDark : QColor(58, 61, 68));
			int64_t to = c.out > c.in ? c.out : media.durationMs;
			rfPaintFilmstrip(p, film, media, c.in, to);
			p.fillRect(wave, c.enabled ? rf_theme::waveBg : QColor(40, 43, 50));
			rfPaintWaveform(p, wave, media, c.in, to, c.enabled ? rf_theme::wave : QColor(120, 125, 135));

			if (r.width() > 24) {
				p.setPen(Qt::white);
				QFont bold = small;
				bold.setBold(true);
				p.setFont(bold);
				QRectF tr = head.adjusted(6, 0, -4, 0);
				p.drawText(tr, Qt::AlignVCenter | Qt::AlignLeft,
					   p.fontMetrics().elidedText(QFileInfo(c.path).completeBaseName(),
								      Qt::ElideRight, (int)tr.width()));
				p.setFont(small);
			}
			if (!c.enabled) {
				p.fillRect(film.united(wave), QColor(0, 0, 0, 150));
				p.setPen(QColor(200, 200, 200));
				p.drawText(film, Qt::AlignCenter, "off");
			} else if (media.failed) {
				p.setPen(QColor(255, 120, 120));
				p.drawText(film, Qt::AlignCenter, "missing");
			}
			p.restore();

			if (i == current) {
				p.setPen(QPen(Qt::white, 2));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 5, 5);
			} else if (i == hover) {
				p.setPen(QPen(QColor(255, 255, 255, 110), 1));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), 5, 5);
			}
		}

		/* Playhead */
		double px = playheadX();
		if (px >= 0) {
			double x = px - scrollX;
			p.setPen(QPen(Qt::white, 2));
			p.drawLine(QPointF(x, 10), QPointF(x, height() - 4));
			QPainterPath pin;
			pin.addRoundedRect(QRectF(x - 6, 1, 12, 11), 3, 3);
			pin.moveTo(x - 4, 11);
			pin.lineTo(x, 16);
			pin.lineTo(x + 4, 11);
			pin.closeSubpath();
			p.setPen(Qt::NoPen);
			p.fillPath(pin, Qt::white);
		}
	}

	void mousePressEvent(QMouseEvent *e) override
	{
		if (e->button() != Qt::LeftButton)
			return;
		pressed = blockAt(e->position());
		if (pressed >= 0 && onPick)
			onPick(pressed, fileTimeAt(pressed, e->position().x()));
	}

	void mouseMoveEvent(QMouseEvent *e) override
	{
		int h = blockAt(e->position());
		if (h != hover) {
			hover = h;
			if (h >= 0) {
				const SeqClip &c = clips[h];
				int64_t s = c.len / 1000;
				setToolTip(QString("%1\n%2:%3%4")
						   .arg(QFileInfo(c.path).fileName())
						   .arg(s / 60)
						   .arg(s % 60, 2, 10, QChar('0'))
						   .arg(c.enabled ? "" : "  (unticked: skipped)"));
			} else {
				setToolTip(QString());
			}
			update();
		}
		/* drag to scrub inside the clip you pressed */
		if ((e->buttons() & Qt::LeftButton) && pressed >= 0 && pressed == current && onPick)
			onPick(pressed, fileTimeAt(pressed, e->position().x()));
	}

	void mouseReleaseEvent(QMouseEvent *) override { pressed = -1; }

	void leaveEvent(QEvent *) override
	{
		hover = -1;
		update();
	}

	void wheelEvent(QWheelEvent *e) override
	{
		double delta = e->angleDelta().y() != 0 ? e->angleDelta().y() : e->angleDelta().x();
		if (e->modifiers() & Qt::ControlModifier) {
			/* zoom around the mouse */
			double mx = e->position().x();
			double anchor = mx + scrollX - PAD;
			double before = std::max(1.0, contentW - 2 * PAD);
			zoom = std::clamp(zoom * std::pow(1.2, delta / 120.0), 1.0, 200.0);
			relayout();
			double after = std::max(1.0, contentW - 2 * PAD);
			scrollX = PAD + anchor * after / before - mx;
			clampScroll();
		} else {
			scrollX -= delta;
			clampScroll();
		}
		update();
		e->accept();
	}
};

/* How long a clip plays: its trimmed length, stretched by slow motion. */
int64_t playLength(const struct rf_edit &e, int64_t in, int64_t out)
{
	double len = (double)(out - in);
	for (size_t i = 0; i < e.num_markers; i++) {
		const struct rf_marker &m = e.markers[i];
		if (m.type != RF_MARKER_SLOW || m.speed <= 0.0)
			continue;
		int64_t a = std::max(m.start_ms, in), b = std::min(m.end_ms, out);
		if (b > a)
			len += (double)(b - a) * (1.0 / m.speed - 1.0);
	}
	return (int64_t)len;
}

} // namespace

/* ------------------------------------------------------------------------- */
/* Editor window                                                             */

class ReelFlowEditorPrivate {
public:
	ReelFlowEditor *q;
	QString sourceName;
	QString path;
	QStringList files;
	bool loading = false;

	QComboBox *clipCombo;
	QLabel *info;
	PreviewWidget *preview;
	SequenceWidget *sequence;
	TimelineWidget *timeline;
	int64_t pendingSeek = -1; /* jump here once the newly picked clip is open */
	int seqTick = 0;
	QPushButton *playBtn;
	QLabel *timeLabel;
	QCheckBox *muteCheck;
	QCheckBox *defaultFade;
	QSpinBox *fadeSpin;
	QGroupBox *markerGroup;
	QDoubleSpinBox *mStart;
	QDoubleSpinBox *mEnd;
	QWidget *zoomFields;
	QSpinBox *zoomPct;
	QSpinBox *zoomX;
	QSpinBox *zoomY;
	QWidget *slowFields;
	QSpinBox *speedPct;

	QTimer poll;
	QTimer saveTimer;
	QTimer probeTimer;
	obs_source_t *player = nullptr; /* the editor's own preview player */
	int probeTries = 0;

	explicit ReelFlowEditorPrivate(ReelFlowEditor *editor) : q(editor) {}

	OBSSourceAutoRelease source()
	{
		if (sourceName.isEmpty())
			return nullptr;
		OBSSourceAutoRelease src = obs_get_source_by_name(sourceName.toUtf8().constData());
		const char *id = src ? obs_source_get_unversioned_id(src) : nullptr;
		if (!id || strcmp(id, SOURCE_ID) != 0)
			return nullptr;
		return src;
	}

	/* Playlist (folders expanded) and the index being shown. */
	int status(QStringList &out)
	{
		auto src = source();
		if (!src)
			return -1;
		calldata_t cd;
		calldata_init(&cd);
		proc_handler_call(obs_source_get_proc_handler(src), "get_status", &cd);
		int index = (int)calldata_int(&cd, "index");
		const char *f = calldata_string(&cd, "files");
		out = (f && *f) ? QString::fromUtf8(f).split('\n') : QStringList();
		calldata_free(&cd);
		return index;
	}

	void refreshClipList()
	{
		QStringList list;
		status(list);
		files = list;
		clipCombo->blockSignals(true);
		clipCombo->clear();
		for (int i = 0; i < files.size(); i++)
			clipCombo->addItem(QString("%1. %2").arg(i + 1).arg(QFileInfo(files[i]).fileName()));
		clipCombo->setCurrentIndex(files.indexOf(path));
		clipCombo->blockSignals(false);
		updateSequence();
	}

	/* Rebuild the sequence from the saved edits of every clip (the open
	 * clip uses the editor's unsaved state, so changes show at once). */
	void updateSequence()
	{
		std::vector<SeqClip> out;
		auto src = source();
		OBSDataAutoRelease settings = src ? obs_source_get_settings(src) : nullptr;
		OBSDataAutoRelease edits = settings ? obs_data_get_obj(settings, "clip_edits") : nullptr;
		for (const QString &f : files) {
			QByteArray key = f.toUtf8();
			OBSDataAutoRelease obj = edits ? obs_data_get_obj(edits, key.constData()) : nullptr;
			struct rf_edit e;
			bool open = f == path;
			if (open)
				currentEdit(&e);
			else
				rf_edit_from_data(&e, obj);

			SeqClip c;
			c.path = f;
			c.enabled = !obj || !obs_data_has_user_value(obj, "enabled") ||
				    obs_data_get_bool(obj, "enabled");
			int64_t dur = open && timeline->duration > 0 ? timeline->duration
								     : RfMediaCache::info(f).durationMs;
			c.in = e.in_ms;
			c.out = e.out_ms > 0 ? e.out_ms : dur;
			if (dur > 0)
				c.out = std::min(c.out, dur);
			c.len = c.out > c.in ? playLength(e, c.in, c.out) : 0;
			out.push_back(c);
		}
		sequence->cursor = timeline->cursor;
		sequence->setClips(std::move(out), files.indexOf(path));
	}

	/* A click on the sequence: open that clip there, or seek in this one. */
	void pick(int index, int64_t ms)
	{
		if (index < 0 || index >= files.size())
			return;
		if (files[index] == path) {
			timeline->cursor = ms;
			if (player)
				rf_clip_seek(player, ms);
			sequence->cursor = ms;
			timeline->update();
			sequence->update();
			return;
		}
		loadClip(files[index]);
		pendingSeek = ms;
	}

	/* ---- load / save ---- */

	void loadClip(const QString &newPath)
	{
		flushSave();
		stopPlayer();
		loading = true;
		path = newPath;
		pendingSeek = -1;
		q->setWindowTitle("ReelFlow Editor - " + QFileInfo(path).fileName());

		timeline->path = path;
		timeline->duration = 0;
		timeline->inMs = 0;
		timeline->outMs = 0;
		timeline->cursor = 0;
		timeline->markers.clear();
		timeline->selected = -1;
		defaultFade->setChecked(true);

		if (auto src = source()) {
			OBSDataAutoRelease settings = obs_source_get_settings(src);
			OBSDataAutoRelease edits = obs_data_get_obj(settings, "clip_edits");
			OBSDataAutoRelease obj = edits ? obs_data_get_obj(edits, path.toUtf8().constData()) : nullptr;
			fadeSpin->setValue((int)obs_data_get_int(settings, "fade_ms"));
			if (obj) {
				timeline->inMs = obs_data_get_int(obj, "in");
				timeline->outMs = obs_data_get_int(obj, "out");
				if (obs_data_has_user_value(obj, "fade")) {
					defaultFade->setChecked(false);
					fadeSpin->setValue((int)obs_data_get_int(obj, "fade"));
				}
				OBSDataArrayAutoRelease arr = obs_data_get_array(obj, "markers");
				for (size_t i = 0; i < obs_data_array_count(arr); i++) {
					OBSDataAutoRelease mo = obs_data_array_item(arr, i);
					Marker m;
					m.type = strcmp(obs_data_get_string(mo, "type"), "slow") == 0 ? Marker::Slow
												      : Marker::Zoom;
					m.start = obs_data_get_int(mo, "start");
					m.end = obs_data_get_int(mo, "end");
					if (obs_data_has_user_value(mo, "zoom"))
						m.zoom = obs_data_get_double(mo, "zoom");
					if (obs_data_has_user_value(mo, "x"))
						m.x = obs_data_get_double(mo, "x");
					if (obs_data_has_user_value(mo, "y"))
						m.y = obs_data_get_double(mo, "y");
					if (obs_data_has_user_value(mo, "speed"))
						m.speed = obs_data_get_double(mo, "speed");
					m.mute = obs_data_get_bool(mo, "mute");
					if (m.end > m.start)
						timeline->markers.push_back(m);
				}
			}
		}
		fadeSpin->setEnabled(!defaultFade->isChecked());

		timeline->cursor = timeline->inMs;
		refreshClipList();
		startPlayer();
		syncMarkerFields();
		updateInfo();
		timeline->update();
		loading = false;
	}

	void markDirty()
	{
		if (loading)
			return;
		updateInfo();
		pushEditToPlayer(); /* the preview shows changes at once */
		updateSequence();
		saveTimer.start(250);
	}

	void flushSave()
	{
		if (saveTimer.isActive()) {
			saveTimer.stop();
			save();
		}
	}

	/* This clip's edits as saved in clip_edits (without "enabled"). */
	obs_data_t *buildObj()
	{
		obs_data_t *obj = obs_data_create();
		obs_data_set_int(obj, "in", timeline->inMs);
		obs_data_set_int(obj, "out", timeline->outMs);
		if (!defaultFade->isChecked())
			obs_data_set_int(obj, "fade", fadeSpin->value());

		OBSDataArrayAutoRelease arr = obs_data_array_create();
		for (const Marker &m : timeline->markers) {
			OBSDataAutoRelease mo = obs_data_create();
			obs_data_set_string(mo, "type", m.type == Marker::Slow ? "slow" : "zoom");
			obs_data_set_int(mo, "start", m.start);
			obs_data_set_int(mo, "end", m.end);
			if (m.type == Marker::Zoom) {
				obs_data_set_double(mo, "zoom", m.zoom);
				obs_data_set_double(mo, "x", m.x);
				obs_data_set_double(mo, "y", m.y);
			} else {
				obs_data_set_double(mo, "speed", m.speed);
				obs_data_set_bool(mo, "mute", m.mute);
			}
			obs_data_array_push_back(arr, mo);
		}
		obs_data_set_array(obj, "markers", arr);
		return obj;
	}

	void save()
	{
		auto src = source();
		if (!src || path.isEmpty())
			return;

		QByteArray key = path.toUtf8();
		OBSDataAutoRelease obj = buildObj();

		/* Copy clip_edits, replace this clip's entry (keeping its tick
		 * state from the dock), write it back. */
		OBSDataAutoRelease settings = obs_source_get_settings(src);
		OBSDataAutoRelease old = obs_data_get_obj(settings, "clip_edits");
		OBSDataAutoRelease edits = old ? obs_data_create_from_json(obs_data_get_json(old)) : obs_data_create();
		OBSDataAutoRelease oldEntry = obs_data_get_obj(edits, key.constData());
		if (oldEntry && obs_data_has_user_value(oldEntry, "enabled"))
			obs_data_set_bool(obj, "enabled", obs_data_get_bool(oldEntry, "enabled"));
		obs_data_set_obj(edits, key.constData(), obj);

		OBSDataAutoRelease update = obs_data_create();
		obs_data_set_obj(update, "clip_edits", edits);
		obs_source_update(src, update);
	}

	void currentEdit(struct rf_edit *edit)
	{
		OBSDataAutoRelease obj = buildObj();
		rf_edit_from_data(edit, obj);
	}

	void pushEditToPlayer()
	{
		if (!player)
			return;
		struct rf_edit edit;
		currentEdit(&edit);
		rf_clip_set_edit(player, &edit);
	}

	/* ---- preview player ---- */

	void startPlayer()
	{
		struct rf_edit edit;
		currentEdit(&edit);
		player = rf_clip_create(path.toUtf8().constData(), &edit, true);
		if (player)
			obs_source_set_monitoring_type(player, OBS_MONITORING_TYPE_MONITOR_ONLY);
		preview->setClip(player);
		probeTries = 0;
		probeTimer.start(100);
	}

	void stopPlayer()
	{
		probeTimer.stop();
		preview->setClip(nullptr);
		if (player) {
			obs_source_release(player);
			player = nullptr;
		}
	}

	bool playing() const { return player && obs_source_media_get_state(player) == OBS_MEDIA_STATE_PLAYING; }

	void togglePlay()
	{
		if (!player)
			return;
		if (playing()) {
			rf_clip_play(player, false);
			return;
		}
		/* Play the edited part: from the cursor, or from IN if the cursor
		 * is outside the trim. */
		int64_t t = timeline->cursor;
		if (t < timeline->inMs || t >= timeline->effectiveOut() - 100) {
			rf_clip_seek(player, timeline->inMs);
			timeline->cursor = timeline->inMs;
		}
		rf_clip_play(player, true);
	}

	/* Wait for the player to open the file to learn the clip's length. */
	void probeTick()
	{
		int64_t dur = player ? obs_source_media_get_duration(player) : 0;
		if (dur > 0) {
			probeTimer.stop();
			timeline->duration = dur;
			clampToDuration();
			if (pendingSeek >= 0) {
				int64_t t = std::clamp<int64_t>(pendingSeek, 0, dur);
				pendingSeek = -1;
				timeline->cursor = t;
				rf_clip_seek(player, t);
			}
			syncMarkerFields();
			updateInfo();
			updateSequence();
			timeline->update();
		} else if (!player || rf_clip_failed(player) || ++probeTries > 100) {
			probeTimer.stop();
			info->setText("Couldn't open this clip. Is the file missing?");
		}
	}

	void clampToDuration()
	{
		int64_t d = timeline->duration;
		if (d <= 0)
			return;
		if (timeline->outMs >= d)
			timeline->outMs = 0;
		if (timeline->inMs >= timeline->effectiveOut())
			timeline->inMs = 0;
		mStart->setMaximum(d / 1000.0);
		mEnd->setMaximum(d / 1000.0);
	}

	/* ---- live state ---- */

	void pollTick()
	{
		if (!q->isVisible())
			return;
		if (!source()) {
			info->setText("The ReelFlow source was removed.");
			return;
		}

		QStringList list;
		status(list);
		if (list != files)
			refreshClipList();

		bool isPlaying = playing();
		if (isPlaying)
			timeline->cursor = obs_source_media_get_time(player);
		playBtn->setText(isPlaying ? "Pause" : "Play");
		timeLabel->setText(formatMs(timeline->cursor, true) + " / " + formatMs(timeline->duration, true));
		timeline->update();

		/* every half second, pick up tick boxes changed in the dock */
		if (++seqTick % 5 == 0)
			updateSequence();
		sequence->cursor = timeline->cursor;
		if (isPlaying)
			sequence->follow();
		sequence->update();
	}

	int64_t currentTime() const { return timeline->cursor; }

	void updateInfo()
	{
		if (timeline->duration <= 0) {
			info->setText("Reading clip...");
			return;
		}
		int64_t len = timeline->effectiveOut() - timeline->inMs;
		info->setText(QString("Length %1   |   plays %2 to %3 (%4)")
				      .arg(formatMs(timeline->duration, true))
				      .arg(formatMs(timeline->inMs, true))
				      .arg(formatMs(timeline->effectiveOut(), true))
				      .arg(formatMs(len, true)));
	}

	/* ---- marker fields ---- */

	void syncMarkerFields()
	{
		int sel = timeline->selected;
		bool has = sel >= 0 && sel < (int)timeline->markers.size();
		markerGroup->setEnabled(has);
		bool was = loading;
		loading = true;
		if (has) {
			const Marker &m = timeline->markers[sel];
			markerGroup->setTitle(m.type == Marker::Zoom ? "Selected zoom" : "Selected slow-mo");
			mStart->setValue(m.start / 1000.0);
			mEnd->setValue(m.end / 1000.0);
			zoomFields->setVisible(m.type == Marker::Zoom);
			slowFields->setVisible(m.type == Marker::Slow);
			zoomPct->setValue(qRound(m.zoom * 100));
			zoomX->setValue(qRound(m.x * 100));
			zoomY->setValue(qRound(m.y * 100));
			speedPct->setValue(qRound(m.speed * 100));
			muteCheck->setChecked(m.mute);
		} else {
			markerGroup->setTitle("Selected marker (click one on the timeline)");
			zoomFields->setVisible(false);
			slowFields->setVisible(false);
		}
		loading = was;
	}

	void markerFieldsChanged()
	{
		if (loading)
			return;
		int sel = timeline->selected;
		if (sel < 0 || sel >= (int)timeline->markers.size())
			return;
		Marker &m = timeline->markers[sel];
		int64_t d = timeline->duration;
		int64_t start = (int64_t)(mStart->value() * 1000.0);
		int64_t end = (int64_t)(mEnd->value() * 1000.0);
		if (d > 0) {
			start = std::clamp<int64_t>(start, 0, d - MIN_MARKER_MS);
			end = std::clamp<int64_t>(end, start + MIN_MARKER_MS, d);
		}
		m.start = start;
		m.end = end;
		m.zoom = zoomPct->value() / 100.0;
		m.x = zoomX->value() / 100.0;
		m.y = zoomY->value() / 100.0;
		m.speed = speedPct->value() / 100.0;
		m.mute = muteCheck->isChecked();
		timeline->update();
		markDirty();
	}
};

ReelFlowEditor::ReelFlowEditor(QWidget *parent) : QDialog(parent), d(new ReelFlowEditorPrivate(this))
{
	setWindowTitle("ReelFlow Editor");
	setModal(false);
	resize(1000, 940);

	auto *root = new QVBoxLayout(this);

	/* Clip picker */
	auto *top = new QHBoxLayout();
	/* arrow buttons: OBS's theme pads push buttons so much that a "<"
	 * label in a narrow button disappears */
	auto *prevClip = new QToolButton(this);
	auto *nextClip = new QToolButton(this);
	prevClip->setArrowType(Qt::LeftArrow);
	nextClip->setArrowType(Qt::RightArrow);
	prevClip->setFixedSize(32, 32);
	nextClip->setFixedSize(32, 32);
	prevClip->setToolTip("Previous clip");
	nextClip->setToolTip("Next clip");
	d->clipCombo = new QComboBox(this);
	top->addWidget(new QLabel("Clip:", this));
	top->addWidget(prevClip);
	top->addWidget(d->clipCombo, 1);
	top->addWidget(nextClip);
	root->addLayout(top);

	d->info = new QLabel(this);
	root->addWidget(d->info);

	/* Preview (the editor's own player; never the live source) */
	d->preview = new PreviewWidget(this);
	d->preview->setMinimumHeight(260);
	root->addWidget(d->preview, 1);

	auto *playRow = new QHBoxLayout();
	d->playBtn = new QPushButton("Play", this);
	d->playBtn->setToolTip("Preview the edited clip here (Space). Nothing plays in OBS.");
	d->playBtn->setShortcut(QKeySequence(Qt::Key_Space));
	d->timeLabel = new QLabel("0:00.0 / 0:00.0", this);
	playRow->addWidget(d->playBtn);
	playRow->addWidget(d->timeLabel);
	playRow->addStretch(1);
	root->addLayout(playRow);

	/* Sequence: the whole playlist */
	auto sectionLabel = [this](const QString &text) {
		auto *l = new QLabel(text, this);
		l->setStyleSheet("color: #8b919a; font-weight: 600; padding-top: 4px;");
		return l;
	};
	root->addWidget(sectionLabel("PLAYLIST TIMELINE   ·   click a clip to jump there, "
				     "scroll to move, Ctrl + scroll to zoom"));
	d->sequence = new SequenceWidget(this);
	root->addWidget(d->sequence);

	/* Timeline of the open clip */
	root->addWidget(sectionLabel("THIS CLIP"));
	d->timeline = new TimelineWidget(this);
	root->addWidget(d->timeline);

	auto *hint = new QLabel(
		"Drag the green IN and red OUT handles to trim. Click or drag on the clip bar to "
		"scrub the preview. Double-click the Zoom or Slow-mo row to add a marker; drag it to move, drag "
		"its edges to resize, press Delete to remove it.",
		this);
	hint->setWordWrap(true);
	hint->setStyleSheet("color: gray;");
	root->addWidget(hint);

	/* Trim */
	auto *trimRow = new QHBoxLayout();
	auto *setIn = new QPushButton("Set IN here", this);
	auto *setOut = new QPushButton("Set OUT here", this);
	auto *resetTrim = new QPushButton("Reset trim", this);
	setIn->setToolTip("Start the clip at the playhead");
	setOut->setToolTip("End the clip at the playhead");
	trimRow->addWidget(setIn);
	trimRow->addWidget(setOut);
	trimRow->addWidget(resetTrim);
	trimRow->addStretch(1);
	root->addLayout(trimRow);

	/* Blend */
	auto *fadeRow = new QHBoxLayout();
	fadeRow->addWidget(new QLabel("Blend into next clip:", this));
	d->defaultFade = new QCheckBox("Playlist default", this);
	d->fadeSpin = new QSpinBox(this);
	d->fadeSpin->setRange(0, 10000);
	d->fadeSpin->setSingleStep(100);
	d->fadeSpin->setSuffix(" ms");
	d->fadeSpin->setToolTip("0 = hard cut");
	fadeRow->addWidget(d->defaultFade);
	fadeRow->addWidget(d->fadeSpin);
	fadeRow->addStretch(1);
	root->addLayout(fadeRow);

	/* Markers */
	auto *markerRow = new QHBoxLayout();
	auto *addZoom = new QPushButton("Add zoom", this);
	auto *addSlow = new QPushButton("Add slow-mo", this);
	auto *delMarker = new QPushButton("Delete marker", this);
	addZoom->setToolTip("Add a zoom marker at the playhead");
	addSlow->setToolTip("Add a slow-motion marker at the playhead");
	markerRow->addWidget(addZoom);
	markerRow->addWidget(addSlow);
	markerRow->addWidget(delMarker);
	markerRow->addStretch(1);
	root->addLayout(markerRow);

	d->markerGroup = new QGroupBox(this);
	auto *mg = new QVBoxLayout(d->markerGroup);
	auto *times = new QHBoxLayout();
	d->mStart = new QDoubleSpinBox(this);
	d->mEnd = new QDoubleSpinBox(this);
	for (QDoubleSpinBox *s : {d->mStart, d->mEnd}) {
		s->setDecimals(1);
		s->setSingleStep(0.1);
		s->setSuffix(" s");
		s->setRange(0, 86400);
	}
	times->addWidget(new QLabel("From", this));
	times->addWidget(d->mStart);
	times->addWidget(new QLabel("to", this));
	times->addWidget(d->mEnd);
	times->addStretch(1);
	mg->addLayout(times);

	d->zoomFields = new QWidget(this);
	auto *zf = new QHBoxLayout(d->zoomFields);
	zf->setContentsMargins(0, 0, 0, 0);
	d->zoomPct = new QSpinBox(this);
	d->zoomPct->setRange(100, 400);
	d->zoomPct->setSingleStep(10);
	d->zoomPct->setSuffix(" %");
	d->zoomX = new QSpinBox(this);
	d->zoomY = new QSpinBox(this);
	for (QSpinBox *s : {d->zoomX, d->zoomY}) {
		s->setRange(0, 100);
		s->setSuffix(" %");
	}
	zf->addWidget(new QLabel("Zoom", this));
	zf->addWidget(d->zoomPct);
	zf->addSpacing(12);
	zf->addWidget(new QLabel("Focus across", this));
	zf->addWidget(d->zoomX);
	zf->addWidget(new QLabel("down", this));
	zf->addWidget(d->zoomY);
	zf->addStretch(1);
	mg->addWidget(d->zoomFields);

	d->slowFields = new QWidget(this);
	auto *sf = new QHBoxLayout(d->slowFields);
	sf->setContentsMargins(0, 0, 0, 0);
	d->speedPct = new QSpinBox(this);
	d->speedPct->setRange(10, 100);
	d->speedPct->setSingleStep(5);
	d->speedPct->setSuffix(" % speed");
	sf->addWidget(new QLabel("Play at", this));
	sf->addWidget(d->speedPct);
	d->muteCheck = new QCheckBox("Mute sound while slowed", this);
	d->muteCheck->setToolTip("Otherwise the sound is slowed down too (lower pitch)");
	sf->addSpacing(12);
	sf->addWidget(d->muteCheck);
	sf->addStretch(1);
	mg->addWidget(d->slowFields);
	root->addWidget(d->markerGroup);

	/* --- wiring --- */
	d->timeline->onChanged = [this]() {
		d->markDirty();
	};
	d->timeline->onSelect = [this]() {
		d->syncMarkerFields();
	};
	d->timeline->onSeek = [this](int64_t t) {
		if (d->player)
			rf_clip_seek(d->player, t);
	};
	d->sequence->onPick = [this](int index, int64_t ms) {
		d->pick(index, ms);
	};
	/* repaint when thumbnails, waveforms or lengths arrive */
	RfMediaCache::subscribe(this, [this](const QString &p) {
		if (p == d->path)
			d->timeline->update();
		if (d->files.contains(p))
			d->updateSequence();
	});

	connect(d->clipCombo, &QComboBox::currentIndexChanged, this, [this](int i) {
		if (i >= 0 && i < d->files.size() && d->files[i] != d->path)
			d->loadClip(d->files[i]);
	});
	auto step = [this](int delta) {
		int i = d->files.indexOf(d->path) + delta;
		if (i >= 0 && i < d->files.size())
			d->loadClip(d->files[i]);
	};
	connect(prevClip, &QToolButton::clicked, this, [step]() { step(-1); });
	connect(nextClip, &QToolButton::clicked, this, [step]() { step(1); });

	connect(d->playBtn, &QPushButton::clicked, this, [this]() { d->togglePlay(); });
	connect(setIn, &QPushButton::clicked, this, [this]() {
		TimelineWidget *t = d->timeline;
		int64_t at = d->currentTime();
		if (t->duration > 0 && at < t->effectiveOut() - MIN_CLIP_MS) {
			t->inMs = std::max<int64_t>(at, 0);
			t->update();
			d->markDirty();
		}
	});
	connect(setOut, &QPushButton::clicked, this, [this]() {
		TimelineWidget *t = d->timeline;
		int64_t at = d->currentTime();
		if (t->duration > 0 && at > t->inMs + MIN_CLIP_MS) {
			t->outMs = at >= t->duration - 50 ? 0 : at;
			t->update();
			d->markDirty();
		}
	});
	connect(resetTrim, &QPushButton::clicked, this, [this]() {
		d->timeline->inMs = 0;
		d->timeline->outMs = 0;
		d->timeline->update();
		d->markDirty();
	});

	connect(d->defaultFade, &QCheckBox::toggled, this, [this](bool on) {
		d->fadeSpin->setEnabled(!on);
		d->markDirty();
	});
	connect(d->fadeSpin, &QSpinBox::valueChanged, this, [this](int) { d->markDirty(); });

	connect(addZoom, &QPushButton::clicked, this,
		[this]() { d->timeline->addMarker(Marker::Zoom, d->currentTime()); });
	connect(addSlow, &QPushButton::clicked, this,
		[this]() { d->timeline->addMarker(Marker::Slow, d->currentTime()); });
	connect(delMarker, &QPushButton::clicked, this, [this]() { d->timeline->removeSelected(); });

	for (QDoubleSpinBox *s : {d->mStart, d->mEnd})
		connect(s, &QDoubleSpinBox::valueChanged, this, [this](double) { d->markerFieldsChanged(); });
	for (QSpinBox *s : {d->zoomPct, d->zoomX, d->zoomY, d->speedPct})
		connect(s, &QSpinBox::valueChanged, this, [this](int) { d->markerFieldsChanged(); });
	connect(d->muteCheck, &QCheckBox::toggled, this, [this](bool) { d->markerFieldsChanged(); });

	d->saveTimer.setSingleShot(true);
	connect(&d->saveTimer, &QTimer::timeout, this, [this]() { d->save(); });
	connect(&d->probeTimer, &QTimer::timeout, this, [this]() { d->probeTick(); });
	connect(&d->poll, &QTimer::timeout, this, [this]() { d->pollTick(); });
	connect(this, &QDialog::finished, this, [this](int) {
		d->flushSave();
		d->stopPlayer();
	});

	d->syncMarkerFields();
	d->poll.start(100);
}

ReelFlowEditor::~ReelFlowEditor()
{
	shutdown();
	delete d;
}

void ReelFlowEditor::shutdown()
{
	d->poll.stop();
	d->saveTimer.stop();
	d->stopPlayer();
	d->preview->destroyDisplay();
}

void ReelFlowEditor::changeEvent(QEvent *e)
{
	QDialog::changeEvent(e);
	/* focus came back, or the window was restored: redraw the preview
	 * once Windows has finished re-showing the window */
	if ((e->type() == QEvent::ActivationChange && isActiveWindow()) || e->type() == QEvent::WindowStateChange) {
		QTimer::singleShot(50, this, [this]() {
			if (d->poll.isActive() && isVisible() && !isMinimized())
				d->preview->recreateDisplay();
		});
	}
}

void ReelFlowEditor::editClip(const QString &sourceName, const QString &path)
{
	if (d->sourceName != sourceName)
		d->flushSave();
	d->sourceName = sourceName;
	d->loadClip(path);
	if (!d->poll.isActive())
		d->poll.start(100);
	show();
	raise();
	activateWindow();
}
