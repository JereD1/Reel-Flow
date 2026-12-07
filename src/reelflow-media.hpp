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
 * Media cache: for each clip file, its length, a row of thumbnail frames and
 * an audio waveform, read with FFmpeg on background threads. Used by the
 * dock's playlist and the editor's timelines.
 */

#pragma once

#include <QColor>
#include <QObject>
#include <QPixmap>
#include <QRectF>
#include <QString>
#include <QVector>

#include <cstdint>
#include <functional>

class QPainter;

/* Theme shared by the dock and the editor. */
namespace rf_theme {
inline const QColor accent(46, 196, 204);
inline const QColor accentDark(15, 93, 101);
inline const QColor waveBg(11, 78, 85);
inline const QColor wave(63, 216, 222);
inline const QColor bg(23, 25, 29);
inline const QColor panel(31, 34, 40);
inline const QColor border(45, 49, 57);
inline const QColor text(236, 238, 241);
inline const QColor muted(139, 145, 154);
} // namespace rf_theme

struct RfMediaInfo {
	bool known = false;  /* the file has been opened */
	bool failed = false; /* it couldn't be opened */
	int64_t durationMs = 0;
	double aspect = 16.0 / 9.0;
	QVector<QPixmap> thumbs; /* evenly spaced over the file */
	QVector<float> peaks;    /* audio peak per 1/PEAKS_PER_SEC s, 0..1 */
	float peakMax = 0.0f;
	static constexpr int PEAKS_PER_SEC = 50;
};

namespace RfMediaCache {

/* What is known about a file so far (starts loading it if needed). Main
 * thread only. Cheap: the data is implicitly shared. */
RfMediaInfo info(const QString &path);

/* Call fn (on the main thread) whenever more is known about a file. The
 * subscription ends when ctx is destroyed. */
void subscribe(QObject *ctx, std::function<void(const QString &path)> fn);

/* Stop the worker threads (OBS is exiting or the module is unloading). */
void shutdown();

} // namespace RfMediaCache

/* Draw the thumbnails for the file's [fromMs, toMs] across r. */
void rfPaintFilmstrip(QPainter &p, const QRectF &r, const RfMediaInfo &m, int64_t fromMs, int64_t toMs);

/* Draw the waveform for the file's [fromMs, toMs] across r, from the bottom. */
void rfPaintWaveform(QPainter &p, const QRectF &r, const RfMediaInfo &m, int64_t fromMs, int64_t toMs,
		     const QColor &color);

/* The thumbnail nearest a time in the file (null pixmap if none yet). */
QPixmap rfThumbAt(const RfMediaInfo &m, int64_t ms);
