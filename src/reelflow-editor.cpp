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
 *         {"type": "slow", "start": ms, "end": ms, "speed": 0.5, "mute": false},
 *         {"type": "cut", "start": ms, "end": ms}   (removed piece: skipped)
 *       ],
 *       "splits": [{"at": ms}, ...]  (cut points made with Split; editor only)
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

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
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

/* A piece of the clip removed with Delete: playback jumps over it. */
struct Cut {
	int64_t start = 0;
	int64_t end = 0;
};

const int64_t MIN_PIECE_MS = 100;
const int64_t FRAME_MS = 33; /* arrow-key step */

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
	int selected = -1;           /* selected marker */
	std::vector<int64_t> splits; /* cut points made with Split */
	std::vector<Cut> cuts;       /* pieces removed from playback */
	int selectedPiece = -1;      /* selected piece of the clip bar */

	/* A piece of the clip between IN, cut points and OUT. */
	struct Piece {
		int64_t start;
		int64_t end;
		bool cut;
	};

	bool isCut(int64_t t) const
	{
		for (const Cut &c : cuts)
			if (t >= c.start && t < c.end)
				return true;
		return false;
	}

	std::vector<Piece> pieces() const
	{
		std::vector<Piece> out;
		int64_t a = inMs, last = effectiveOut();
		if (duration <= 0 || last <= a)
			return out;
		std::vector<int64_t> b{a};
		for (int64_t t : splits)
			if (t > a && t < last)
				b.push_back(t);
		std::sort(b.begin(), b.end());
		b.erase(std::unique(b.begin(), b.end()), b.end());
		b.push_back(last);
		for (size_t i = 0; i + 1 < b.size(); i++)
			out.push_back({b[i], b[i + 1], isCut((b[i] + b[i + 1]) / 2)});
		return out;
	}

	int pieceAt(int64_t t) const
	{
		std::vector<Piece> ps = pieces();
		for (int i = 0; i < (int)ps.size(); i++)
			if (t >= ps[i].start && t < ps[i].end)
				return i;
		return -1;
	}

	/* ---- undo ---- */

	struct Snap {
		int64_t in, out;
		std::vector<Marker> markers;
		std::vector<int64_t> splits;
		std::vector<Cut> cuts;
	};

	Snap snap() const { return {inMs, outMs, markers, splits, cuts}; }

	/* Call before changing the edit, so Undo can bring it back. */
	void remember()
	{
		undoStack.push_back(snap());
		if (undoStack.size() > 200)
			undoStack.erase(undoStack.begin());
		redoStack.clear();
	}

	void clearHistory()
	{
		undoStack.clear();
		redoStack.clear();
	}

	void undo() { stepHistory(undoStack, redoStack); }
	void redo() { stepHistory(redoStack, undoStack); }

	/* ---- editing ---- */

	/* Make a cut point at the playhead (Shotcut/OpenCut: "split"). */
	void splitAtCursor()
	{
		int64_t t = cursor;
		if (duration <= 0 || t <= inMs + MIN_PIECE_MS || t >= effectiveOut() - MIN_PIECE_MS) {
			QApplication::beep();
			return;
		}
		for (int64_t sp : splits)
			if (std::abs(sp - t) < MIN_PIECE_MS)
				return;
		remember();
		splits.push_back(t);
		std::sort(splits.begin(), splits.end());
		selectPiece(pieceAt(t));
		changedNow();
	}

	/* Delete: the selected marker, or cut out (or bring back) the selected piece. */
	void deleteSelection()
	{
		if (selected >= 0) {
			removeSelected();
			return;
		}
		std::vector<Piece> ps = pieces();
		if (selectedPiece < 0 || selectedPiece >= (int)ps.size())
			return;
		const Piece &pc = ps[selectedPiece];
		if (pc.cut) {
			remember();
			uncut(pc.start, pc.end);
		} else {
			int kept = 0;
			for (const Piece &x : ps)
				kept += x.cut ? 0 : 1;
			if (kept <= 1) {
				QApplication::beep(); /* something has to play */
				return;
			}
			remember();
			cuts.push_back({pc.start, pc.end});
			normalizeCuts();
		}
		changedNow();
	}

	/* Remove the cut point nearest t (joins two pieces). */
	void joinAt(int64_t t)
	{
		int best = -1;
		for (int i = 0; i < (int)splits.size(); i++)
			if (std::abs(msToX(splits[i]) - msToX(t)) <= 5)
				best = i;
		if (best < 0)
			return;
		remember();
		int64_t at = splits[best];
		splits.erase(splits.begin() + best);
		/* if only one side was cut out, the joined piece plays */
		int i = pieceAt(at);
		std::vector<Piece> ps = pieces();
		if (i >= 0 && isCut(at - 1) != isCut(at))
			uncut(ps[i].start, ps[i].end);
		selectPiece(i);
		changedNow();
	}

	void seekTo(int64_t t)
	{
		if (duration <= 0)
			return;
		cursor = std::clamp<int64_t>(t, 0, duration);
		if (onSeek)
			onSeek(cursor);
		update();
	}

	/* IN, OUT, cut points and cut edges: where Up/Down jump. */
	std::vector<int64_t> boundaries() const
	{
		std::vector<int64_t> b{inMs, effectiveOut()};
		for (int64_t t : splits)
			b.push_back(t);
		for (const Cut &c : cuts) {
			b.push_back(c.start);
			b.push_back(c.end);
		}
		std::sort(b.begin(), b.end());
		b.erase(std::unique(b.begin(), b.end()), b.end());
		return b;
	}

	explicit TimelineWidget(QWidget *parent) : QWidget(parent)
	{
		setMinimumHeight(totalHeight());
		setMinimumWidth(300);
		setMouseTracking(true);
		setFocusPolicy(Qt::StrongFocus);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	}

	int64_t effectiveOut() const { return outMs > 0 ? outMs : duration; }

	void addMarker(Marker::Type type, int64_t at)
	{
		if (duration < MIN_MARKER_MS)
			return;
		remember();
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
		remember();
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

		/* Cut-out pieces: dark and hatched; playback jumps over them */
		for (const Piece &pc : pieces()) {
			if (!pc.cut)
				continue;
			QRectF r(msToX(pc.start), TRACK_Y, msToX(pc.end) - msToX(pc.start), TRACK_H);
			p.setPen(Qt::NoPen);
			p.setBrush(QColor(0, 0, 0, 185));
			p.drawRect(r);
			p.setBrush(QBrush(QColor(255, 90, 90, 140), Qt::BDiagPattern));
			p.drawRect(r);
			if (r.width() > 26) {
				p.setPen(QColor(255, 150, 150));
				p.drawText(r, Qt::AlignCenter, "cut");
			}
		}

		/* Cut points */
		for (int64_t t : splits) {
			if (t <= inMs || t >= effectiveOut())
				continue;
			double x = msToX(t);
			p.setPen(QPen(Qt::white, 2));
			p.drawLine(QPointF(x, TRACK_Y), QPointF(x, TRACK_Y + TRACK_H));
			QPainterPath dia;
			dia.moveTo(x, TRACK_Y - 5);
			dia.lineTo(x + 4, TRACK_Y);
			dia.lineTo(x, TRACK_Y + 5);
			dia.lineTo(x - 4, TRACK_Y);
			dia.closeSubpath();
			p.fillPath(dia, Qt::white);
		}

		/* Selected piece */
		{
			std::vector<Piece> ps = pieces();
			if (selectedPiece >= 0 && selectedPiece < (int)ps.size()) {
				const Piece &pc = ps[selectedPiece];
				QRectF r(msToX(pc.start), TRACK_Y, msToX(pc.end) - msToX(pc.start), TRACK_H);
				p.setPen(QPen(QColor(255, 214, 10), 2));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 3, 3);
			}
		}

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
		pressSnap = snap();
		setFocus();

		if (y < TRACK_Y + TRACK_H + 4) {
			if (std::abs(x - msToX(inMs)) <= 6) {
				drag = Drag::In;
			} else if (std::abs(x - msToX(effectiveOut())) <= 6) {
				drag = Drag::Out;
			} else {
				drag = Drag::Scrub;
				if (selected >= 0) {
					selected = -1;
					if (onSelect)
						onSelect();
				}
				selectPiece(pieceAt(xToMs(x)));
				scrubTo(x);
			}
			return;
		}

		int lane = laneAt(y);
		if (lane < 0)
			return;
		selectPiece(-1);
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
		if (changed) {
			undoStack.push_back(pressSnap);
			redoStack.clear();
			if (onChanged)
				onChanged();
		}
		changed = false;
	}

	void mouseDoubleClickEvent(QMouseEvent *e) override
	{
		if (duration <= 0)
			return;
		/* double-click a cut point on the clip bar: join the pieces */
		if (e->position().y() < TRACK_Y + TRACK_H + 4) {
			joinAt(xToMs(e->position().x()));
			return;
		}
		int lane = laneAt((int)e->position().y());
		Drag d = Drag::None;
		if (lane >= 0 && markerAt(lane, e->position().x(), d) < 0)
			addMarker((Marker::Type)lane, xToMs(e->position().x()));
	}

	void keyPressEvent(QKeyEvent *e) override
	{
		bool ctrl = e->modifiers() & Qt::ControlModifier;
		bool shift = e->modifiers() & Qt::ShiftModifier;
		switch (e->key()) {
		case Qt::Key_Delete:
		case Qt::Key_Backspace:
			deleteSelection();
			break;
		case Qt::Key_S:
			splitAtCursor();
			break;
		case Qt::Key_Z:
			if (!ctrl)
				return QWidget::keyPressEvent(e);
			shift ? redo() : undo();
			break;
		case Qt::Key_Y:
			if (!ctrl)
				return QWidget::keyPressEvent(e);
			redo();
			break;
		case Qt::Key_Left:
			seekTo(cursor - (shift ? 1000 : FRAME_MS));
			break;
		case Qt::Key_Right:
			seekTo(cursor + (shift ? 1000 : FRAME_MS));
			break;
		case Qt::Key_Home:
			seekTo(inMs);
			break;
		case Qt::Key_End:
			seekTo(effectiveOut());
			break;
		case Qt::Key_Up:
		case Qt::Key_Down: {
			std::vector<int64_t> b = boundaries();
			int64_t t = cursor;
			if (e->key() == Qt::Key_Up) {
				for (auto it = b.rbegin(); it != b.rend(); ++it)
					if (*it < t - 5) {
						seekTo(*it);
						break;
					}
			} else {
				for (int64_t x : b)
					if (x > t + 5) {
						seekTo(x);
						break;
					}
			}
			break;
		}
		case Qt::Key_I:
			if (cursor < effectiveOut() - MIN_CLIP_MS) {
				remember();
				inMs = std::max<int64_t>(cursor, 0);
				changedNow();
			}
			break;
		case Qt::Key_O:
			if (cursor > inMs + MIN_CLIP_MS) {
				remember();
				outMs = cursor >= duration - 50 ? 0 : cursor;
				changedNow();
			}
			break;
		default:
			QWidget::keyPressEvent(e);
		}
	}

private:
	Drag drag = Drag::None;
	int64_t grabOffset = 0;
	bool changed = false;
	Snap pressSnap;
	std::vector<Snap> undoStack, redoStack;

	void changedNow()
	{
		update();
		if (onChanged)
			onChanged();
	}

	void selectPiece(int i)
	{
		if (i == selectedPiece)
			return;
		selectedPiece = i;
		update();
	}

	void normalizeCuts()
	{
		std::sort(cuts.begin(), cuts.end(), [](const Cut &a, const Cut &b) { return a.start < b.start; });
		std::vector<Cut> merged;
		for (const Cut &c : cuts) {
			if (c.end <= c.start)
				continue;
			if (!merged.empty() && c.start <= merged.back().end)
				merged.back().end = std::max(merged.back().end, c.end);
			else
				merged.push_back(c);
		}
		cuts = merged;
	}

	/* Bring back [a, b): take it out of every cut. */
	void uncut(int64_t a, int64_t b)
	{
		std::vector<Cut> out;
		for (const Cut &c : cuts) {
			if (c.end <= a || c.start >= b) {
				out.push_back(c);
				continue;
			}
			if (c.start < a)
				out.push_back({c.start, a});
			if (c.end > b)
				out.push_back({b, c.end});
		}
		cuts = out;
	}

	void stepHistory(std::vector<Snap> &from, std::vector<Snap> &to)
	{
		if (from.empty()) {
			QApplication::beep();
			return;
		}
		to.push_back(snap());
		Snap s = from.back();
		from.pop_back();
		inMs = s.in;
		outMs = s.out;
		markers = s.markers;
		splits = s.splits;
		cuts = s.cuts;
		selected = -1;
		selectedPiece = -1;
		if (onSelect)
			onSelect();
		changedNow();
	}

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
	std::function<void(int)> onDelete;        /* Delete pressed: remove this clip */
	QWidget *forwardKeys = nullptr;           /* other keys (S, arrows...) go here */

	std::vector<SeqClip> clips;
	int current = -1;   /* the clip loaded in the editor */
	int64_t cursor = 0; /* preview position, file time of the current clip */

	explicit SequenceWidget(QWidget *parent) : QWidget(parent)
	{
		setFixedHeight(TOTAL_H);
		setMinimumWidth(300);
		setMouseTracking(true);
		setFocusPolicy(Qt::ClickFocus); /* click it, then Delete removes the open clip */
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		setToolTip(QString());

		/* While dragging, wait for the mouse to settle on another clip
		 * before opening it, so sweeping past clips stays smooth. */
		switchTimer.setSingleShot(true);
		switchTimer.setInterval(120);
		QObject::connect(&switchTimer, &QTimer::timeout, this, [this]() {
			if (switchClip >= 0 && onPick)
				onPick(switchClip, switchTime);
			switchClip = -1;
		});
	}

	void setClips(std::vector<SeqClip> c, int cur)
	{
		clips = std::move(c);
		current = cur;
		relayout();
		update();
	}

	bool playsClip(int i) const { return i >= 0 && i < (int)clips.size() && plays(i); }

	/* Keep the playhead on screen while the preview plays. */
	void follow()
	{
		if (dragging)
			return; /* the mouse is in charge */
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
	bool dragging = false; /* the playhead is being dragged */
	double dragX = 0;      /* where (view x) while dragging */
	QTimer switchTimer;
	int switchClip = -1; /* clip to open when the mouse settles */
	int64_t switchTime = 0;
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

	/* The clip under view x, ignoring height: in a gap, the nearer one. */
	int clipAtX(double viewX) const
	{
		if (blocks.empty())
			return -1;
		double x = viewX + scrollX;
		for (int i = 0; i < (int)blocks.size(); i++) {
			if (x <= blocks[i].right() + GAP / 2.0)
				return i;
		}
		return (int)blocks.size() - 1;
	}

	/* Move the playhead to view x: scrub the open clip, or line up the clip
	 * under the mouse to open once it settles there. */
	void scrubTo(double viewX)
	{
		/* drag past either edge to scroll along */
		if (viewX < 0 || viewX > width()) {
			scrollX += viewX < 0 ? viewX : viewX - width();
			clampScroll();
		}
		double minX = blocks.empty() ? 0 : blocks.front().left() - scrollX;
		double maxX = blocks.empty() ? width() : blocks.back().right() - scrollX;
		dragX = std::clamp(viewX, std::max(0.0, minX), std::min((double)width(), maxX));

		int i = clipAtX(dragX);
		if (i < 0)
			return;
		int64_t t = fileTimeAt(i, dragX);
		if (i == current) {
			switchTimer.stop();
			switchClip = -1;
			if (onPick)
				onPick(i, t);
		} else {
			switchClip = i;
			switchTime = t;
			switchTimer.start();
		}
		update();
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
				/* yellow while the playlist timeline has the keyboard:
				 * Delete removes this clip */
				p.setPen(QPen(hasFocus() ? QColor(255, 214, 10) : QColor(Qt::white), 2));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 5, 5);
			} else if (i == hover) {
				p.setPen(QPen(QColor(255, 255, 255, 110), 1));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), 5, 5);
			}
		}

		/* Playhead */
		double px = dragging ? dragX + scrollX : playheadX();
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
		if (e->button() != Qt::LeftButton || clips.empty())
			return;
		dragging = true;
		setCursor(Qt::SizeHorCursor);
		scrubTo(e->position().x());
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
		/* drag the playhead anywhere along the playlist */
		if (dragging && (e->buttons() & Qt::LeftButton))
			scrubTo(e->position().x());
	}

	void mouseReleaseEvent(QMouseEvent *e) override
	{
		if (e->button() != Qt::LeftButton || !dragging)
			return;
		/* let go over another clip: open it there now */
		if (switchTimer.isActive()) {
			switchTimer.stop();
			if (switchClip >= 0 && onPick)
				onPick(switchClip, switchTime);
			switchClip = -1;
		}
		dragging = false;
		unsetCursor();
		update();
	}

	void leaveEvent(QEvent *) override
	{
		hover = -1;
		update();
	}

	void keyPressEvent(QKeyEvent *e) override
	{
		if ((e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) && current >= 0 && onDelete)
			onDelete(current);
		else if (forwardKeys)
			QApplication::sendEvent(forwardKeys, e);
		else
			QWidget::keyPressEvent(e);
	}

	void focusInEvent(QFocusEvent *) override { update(); }
	void focusOutEvent(QFocusEvent *) override { update(); }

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

/* Panels side by side when there is room for them, stacked when not. */
class ReflowRow : public QWidget {
public:
	explicit ReflowRow(QWidget *parent) : QWidget(parent), box(new QBoxLayout(QBoxLayout::LeftToRight, this))
	{
		box->setContentsMargins(0, 0, 0, 0);
	}

	void addPanel(QWidget *w) { box->addWidget(w, 1, Qt::AlignTop); }

protected:
	void resizeEvent(QResizeEvent *e) override
	{
		QWidget::resizeEvent(e);
		int need = 0;
		for (int i = 0; i < box->count(); i++)
			if (QWidget *w = box->itemAt(i)->widget())
				need += w->sizeHint().width() + box->spacing();
		auto dir = e->size().width() >= need ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom;
		if (box->direction() != dir)
			box->setDirection(dir);
	}

private:
	QBoxLayout *box;
};

/* Space plays and pauses anywhere in the editor window, whatever has the
 * keyboard (a spin box or the clip list would otherwise take it). */
class SpaceKey : public QObject {
public:
	SpaceKey(QWidget *window, std::function<void()> fn) : QObject(window), win(window), fn(std::move(fn)) {}

protected:
	bool eventFilter(QObject *obj, QEvent *e) override
	{
		if (e->type() != QEvent::KeyPress)
			return false;
		auto *ke = static_cast<QKeyEvent *>(e);
		if (ke->key() != Qt::Key_Space || ke->modifiers() != Qt::NoModifier)
			return false;
		auto *w = qobject_cast<QWidget *>(obj);
		if (!w || w->window() != win || !win->isActiveWindow())
			return false;
		if (!ke->isAutoRepeat())
			fn();
		return true;
	}

private:
	QWidget *win;
	std::function<void()> fn;
};

/* How long a clip plays: its trimmed length, stretched by slow motion. */
int64_t playLength(const struct rf_edit &e, int64_t in, int64_t out)
{
	return (int64_t)rf_edit_play_ms(&e, in, out);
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
	bool playThrough = false; /* Play pressed: carry on into the next clips */
	bool playOnLoad = false;  /* start playing once the clip being opened is ready */
	QSplitter *split = nullptr;
	QWidget *panel = nullptr;
	bool sized = false;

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

	/* Delete on the playlist timeline: take the clip out of the playlist. Its
	 * edits stay saved, so adding it again brings them back. A clip that
	 * comes from a folder can't be taken out on its own: it gets unticked. */
	void removeClip(int index)
	{
		auto src = source();
		if (!src || index < 0 || index >= files.size())
			return;
		const QString f = files[index];
		flushSave();

		OBSDataAutoRelease s = obs_source_get_settings(src);
		OBSDataArrayAutoRelease arr = obs_data_get_array(s, "playlist");
		OBSDataArrayAutoRelease kept = obs_data_array_create();
		bool removed = false;
		for (size_t i = 0; i < obs_data_array_count(arr); i++) {
			OBSDataAutoRelease item = obs_data_array_item(arr, i);
			if (!removed && QString::fromUtf8(obs_data_get_string(item, "value")) == f) {
				removed = true;
				continue;
			}
			obs_data_array_push_back(kept, item);
		}
		if (removed && files.size() <= 1) {
			QApplication::beep(); /* keep at least one clip */
			return;
		}

		OBSDataAutoRelease upd = obs_data_create();
		if (removed) {
			obs_data_set_array(upd, "playlist", kept);
		} else {
			QByteArray key = f.toUtf8();
			OBSDataAutoRelease edits = obs_data_get_obj(s, "clip_edits");
			OBSDataAutoRelease newEdits = obs_data_create();
			if (edits)
				obs_data_apply(newEdits, edits);
			OBSDataAutoRelease entry = obs_data_get_obj(newEdits, key.constData());
			OBSDataAutoRelease newEntry = obs_data_create();
			if (entry)
				obs_data_apply(newEntry, entry);
			obs_data_set_bool(newEntry, "enabled", false);
			obs_data_set_obj(newEdits, key.constData(), newEntry);
			obs_data_set_obj(upd, "clip_edits", newEdits);
		}

		QString target = path;
		if (removed && f == path)
			target = files[index + 1 < files.size() ? index + 1 : index - 1];
		obs_source_update(src, upd);

		refreshClipList();
		if (target != path)
			loadClip(target);
		if (!removed)
			info->setText(QFileInfo(f).fileName() +
				      " comes from a folder, so it was unticked (skipped) instead of removed.");
	}

	/* A click on the sequence: open that clip there, or seek in this one. */
	void pick(int index, int64_t ms)
	{
		if (index < 0 || index >= files.size())
			return;
		if (files[index] == path) {
			if (pendingSeek >= 0) {
				pendingSeek = ms; /* still opening: go there once it's open */
				return;
			}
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
		playOnLoad = playThrough; /* playing: the next clip plays on */
		q->setWindowTitle("ReelFlow Editor - " + QFileInfo(path).fileName());

		timeline->path = path;
		timeline->duration = 0;
		timeline->inMs = 0;
		timeline->outMs = 0;
		timeline->cursor = 0;
		timeline->markers.clear();
		timeline->selected = -1;
		timeline->splits.clear();
		timeline->cuts.clear();
		timeline->selectedPiece = -1;
		timeline->clearHistory();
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
					if (strcmp(obs_data_get_string(mo, "type"), "cut") == 0) {
						Cut c{obs_data_get_int(mo, "start"), obs_data_get_int(mo, "end")};
						if (c.end > c.start)
							timeline->cuts.push_back(c);
						continue;
					}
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
				OBSDataArrayAutoRelease sp = obs_data_get_array(obj, "splits");
				for (size_t i = 0; i < obs_data_array_count(sp); i++) {
					OBSDataAutoRelease so = obs_data_array_item(sp, i);
					timeline->splits.push_back(obs_data_get_int(so, "at"));
				}
				std::sort(timeline->splits.begin(), timeline->splits.end());
			}
		}
		fadeSpin->setEnabled(!defaultFade->isChecked());

		timeline->cursor = timeline->inMs;
		if (!sequence->hasFocus())
			timeline->setFocus(); /* keys (S, Delete, arrows, Ctrl+Z) go to the timeline */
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
		for (const Cut &c : timeline->cuts) {
			OBSDataAutoRelease mo = obs_data_create();
			obs_data_set_string(mo, "type", "cut");
			obs_data_set_int(mo, "start", c.start);
			obs_data_set_int(mo, "end", c.end);
			obs_data_array_push_back(arr, mo);
		}
		obs_data_set_array(obj, "markers", arr);

		OBSDataArrayAutoRelease sp = obs_data_array_create();
		for (int64_t t : timeline->splits) {
			OBSDataAutoRelease so = obs_data_create();
			obs_data_set_int(so, "at", t);
			obs_data_array_push_back(sp, so);
		}
		obs_data_set_array(obj, "splits", sp);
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
		if (playing() || playOnLoad) {
			playThrough = false;
			playOnLoad = false;
			rf_clip_play(player, false);
			return;
		}
		playThrough = true;
		if (timeline->duration <= 0) {
			playOnLoad = true; /* still opening: play once it's ready */
			return;
		}
		playFromCursor();
	}

	/* Play from the playhead (from IN if the playhead is outside the trim). */
	void playFromCursor()
	{
		int64_t t = pendingSeek >= 0 ? pendingSeek : timeline->cursor;
		pendingSeek = -1;
		if (t < timeline->inMs || t >= timeline->effectiveOut() - 100)
			t = timeline->inMs;
		timeline->cursor = t;
		rf_clip_seek(player, t);
		rf_clip_play(player, true);
	}

	/* The open clip played to its OUT: open the next ticked clip and play on. */
	void playNextClip()
	{
		int i = files.indexOf(path) + 1;
		while (i < files.size() && !sequence->playsClip(i))
			i++;
		if (i >= files.size()) {
			playThrough = false; /* end of the playlist */
			return;
		}
		loadClip(files[i]); /* plays from its IN once open */
	}

	/* Wait for the player to open the file to learn the clip's length. */
	void probeTick()
	{
		int64_t dur = player ? obs_source_media_get_duration(player) : 0;
		if (dur > 0) {
			probeTimer.stop();
			timeline->duration = dur;
			clampToDuration();
			if (pendingSeek >= 0)
				pendingSeek = std::clamp<int64_t>(pendingSeek, 0, dur);
			if (playOnLoad) {
				playOnLoad = false;
				if (pendingSeek < 0)
					timeline->cursor = timeline->inMs;
				playFromCursor();
			} else if (pendingSeek >= 0) {
				int64_t t = pendingSeek;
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
		else if (playThrough && !playOnLoad && player &&
			 obs_source_media_get_state(player) == OBS_MEDIA_STATE_ENDED)
			playNextClip();
		playBtn->setText(isPlaying || playOnLoad ? "Pause" : "Play");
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
		struct rf_edit e;
		currentEdit(&e);
		int64_t len = playLength(e, timeline->inMs, timeline->effectiveOut());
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
		timeline->remember();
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
	setMinimumSize(360, 360);
	QRect avail = screen()->availableGeometry();
	resize(std::min(1100, avail.width() * 9 / 10), std::min(980, avail.height() * 9 / 10));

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

	/* Preview on top; everything else below, scrolling if the window is
	 * short. Drag the bar between them to give either more room. */
	d->split = new QSplitter(Qt::Vertical, this);
	d->split->setChildrenCollapsible(false);
	root->addWidget(d->split, 1);

	auto *viewPane = new QWidget(d->split);
	auto *viewL = new QVBoxLayout(viewPane);
	viewL->setContentsMargins(0, 0, 0, 4);
	d->preview = new PreviewWidget(viewPane);
	d->preview->setMinimumHeight(120);
	viewL->addWidget(d->preview, 1);

	auto *playRow = new QHBoxLayout();
	d->playBtn = new QPushButton("Play", viewPane);
	d->playBtn->setToolTip("Play from the playhead and on through the playlist (Space). Nothing plays in OBS.");
	d->timeLabel = new QLabel("0:00.0 / 0:00.0", viewPane);
	auto *undoBtn = new QPushButton("Undo", viewPane);
	auto *redoBtn = new QPushButton("Redo", viewPane);
	undoBtn->setToolTip("Undo the last change to this clip (Ctrl+Z)");
	redoBtn->setToolTip("Redo (Ctrl+Y)");
	playRow->addWidget(d->playBtn);
	playRow->addWidget(d->timeLabel);
	playRow->addStretch(1);
	playRow->addWidget(undoBtn);
	playRow->addWidget(redoBtn);
	viewL->addLayout(playRow);
	d->split->addWidget(viewPane);

	auto *scroll = new QScrollArea(d->split);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	d->panel = new QWidget(scroll);
	auto *pl = new QVBoxLayout(d->panel);
	pl->setContentsMargins(0, 0, 4, 0);
	scroll->setWidget(d->panel);
	d->split->addWidget(scroll);
	d->split->setStretchFactor(0, 1);
	d->split->setStretchFactor(1, 0);

	auto sectionLabel = [this](const QString &text) {
		auto *l = new QLabel(text, this);
		l->setWordWrap(true);
		l->setStyleSheet("color: #8b919a; font-weight: 600; padding-top: 4px;");
		return l;
	};

	/* Sequence: the whole playlist */
	pl->addWidget(sectionLabel("PLAYLIST TIMELINE   ·   click or drag to move between clips, Delete removes the "
				   "open clip from the playlist, scroll to move, Ctrl + scroll to zoom"));
	d->sequence = new SequenceWidget(d->panel);
	pl->addWidget(d->sequence);

	/* Timeline of the open clip */
	pl->addWidget(sectionLabel("THIS CLIP"));
	d->timeline = new TimelineWidget(d->panel);
	pl->addWidget(d->timeline);

	auto *hint =
		new QLabel("S splits at the playhead  ·  click a piece, Delete cuts it out (Delete again brings it "
			   "back, double-click a cut point to join)  ·  I / O set IN / OUT  ·  arrows step, Shift 1 s  "
			   "·  Up / Down jump between cuts  ·  Space plays  ·  double-click the Zoom or Slow-mo row "
			   "to add a marker",
			   this);
	hint->setWordWrap(true);
	hint->setStyleSheet("color: gray;");
	pl->addWidget(hint);

	/* Controls: two panels side by side when there's room, stacked when not */
	auto *controls = new ReflowRow(d->panel);

	auto *editBox = new QGroupBox("Trim and blend", controls);
	auto *eg = new QGridLayout(editBox);
	auto *setIn = new QPushButton("Set IN (I)", editBox);
	auto *setOut = new QPushButton("Set OUT (O)", editBox);
	auto *resetTrim = new QPushButton("Reset trim", editBox);
	setIn->setToolTip("Start the clip at the playhead");
	setOut->setToolTip("End the clip at the playhead");
	eg->addWidget(setIn, 0, 0);
	eg->addWidget(setOut, 0, 1);
	eg->addWidget(resetTrim, 0, 2);
	d->defaultFade = new QCheckBox("Blend: playlist default", editBox);
	d->fadeSpin = new QSpinBox(editBox);
	d->fadeSpin->setRange(0, 10000);
	d->fadeSpin->setSingleStep(100);
	d->fadeSpin->setSuffix(" ms");
	d->fadeSpin->setToolTip("How long this clip blends into the next. 0 = hard cut");
	eg->addWidget(d->defaultFade, 1, 0, 1, 2);
	eg->addWidget(d->fadeSpin, 1, 2);
	controls->addPanel(editBox);

	auto *fxBox = new QGroupBox("Zoom and slow motion", controls);
	auto *fl = new QVBoxLayout(fxBox);
	auto *fxBtns = new QGridLayout();
	auto *addZoom = new QPushButton("Add zoom", fxBox);
	auto *addSlow = new QPushButton("Add slow-mo", fxBox);
	auto *delMarker = new QPushButton("Delete marker", fxBox);
	addZoom->setToolTip("Add a zoom marker at the playhead");
	addSlow->setToolTip("Add a slow-motion marker at the playhead");
	fxBtns->addWidget(addZoom, 0, 0);
	fxBtns->addWidget(addSlow, 0, 1);
	fxBtns->addWidget(delMarker, 0, 2);
	fl->addLayout(fxBtns);

	d->markerGroup = new QGroupBox(fxBox);
	d->markerGroup->setFlat(true);
	auto *mg = new QVBoxLayout(d->markerGroup);
	mg->setContentsMargins(0, 4, 0, 0);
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
	auto *zf = new QGridLayout(d->zoomFields);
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
	zf->addWidget(new QLabel("Zoom", this), 0, 0);
	zf->addWidget(d->zoomPct, 0, 1);
	zf->addWidget(new QLabel("Focus across", this), 1, 0);
	zf->addWidget(d->zoomX, 1, 1);
	zf->addWidget(new QLabel("down", this), 1, 2);
	zf->addWidget(d->zoomY, 1, 3);
	zf->setColumnStretch(4, 1);
	mg->addWidget(d->zoomFields);

	d->slowFields = new QWidget(this);
	auto *sf = new QGridLayout(d->slowFields);
	sf->setContentsMargins(0, 0, 0, 0);
	d->speedPct = new QSpinBox(this);
	d->speedPct->setRange(10, 100);
	d->speedPct->setSingleStep(5);
	d->speedPct->setSuffix(" % speed");
	d->muteCheck = new QCheckBox("Mute sound while slowed", this);
	d->muteCheck->setToolTip("Otherwise the sound is slowed down too (lower pitch)");
	sf->addWidget(new QLabel("Play at", this), 0, 0);
	sf->addWidget(d->speedPct, 0, 1);
	sf->addWidget(d->muteCheck, 1, 0, 1, 2);
	sf->setColumnStretch(2, 1);
	mg->addWidget(d->slowFields);
	fl->addWidget(d->markerGroup);
	controls->addPanel(fxBox);

	pl->addWidget(controls);
	pl->addStretch(1);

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
	d->sequence->forwardKeys = d->timeline;
	d->sequence->onDelete = [this](int index) {
		d->removeClip(index);
	};
	qApp->installEventFilter(new SpaceKey(this, [this]() { d->togglePlay(); }));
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
	connect(undoBtn, &QPushButton::clicked, this, [this]() { d->timeline->undo(); });
	connect(redoBtn, &QPushButton::clicked, this, [this]() { d->timeline->redo(); });
	/* buttons don't keep the keyboard: keys stay with the timeline */
	for (QPushButton *b : findChildren<QPushButton *>())
		b->setFocusPolicy(Qt::NoFocus);
	connect(setIn, &QPushButton::clicked, this, [this]() {
		TimelineWidget *t = d->timeline;
		int64_t at = d->currentTime();
		if (t->duration > 0 && at < t->effectiveOut() - MIN_CLIP_MS) {
			t->remember();
			t->inMs = std::max<int64_t>(at, 0);
			t->update();
			d->markDirty();
		}
	});
	connect(setOut, &QPushButton::clicked, this, [this]() {
		TimelineWidget *t = d->timeline;
		int64_t at = d->currentTime();
		if (t->duration > 0 && at > t->inMs + MIN_CLIP_MS) {
			t->remember();
			t->outMs = at >= t->duration - 50 ? 0 : at;
			t->update();
			d->markDirty();
		}
	});
	connect(resetTrim, &QPushButton::clicked, this, [this]() {
		d->timeline->remember();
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
	d->playThrough = false;
	d->loadClip(path);
	if (!d->poll.isActive())
		d->poll.start(100);
	show();
	raise();
	activateWindow();
	if (!d->sized) {
		d->sized = true;
		/* the controls get what they need (up to 60 %), the preview the rest */
		QTimer::singleShot(0, this, [this]() {
			int h = d->split->height();
			int low = std::min(d->panel->sizeHint().height() + 6, h * 6 / 10);
			d->split->setSizes({h - low, low});
		});
	}
}
