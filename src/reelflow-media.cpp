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

#include "reelflow-media.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <QCoreApplication>
#include <QHash>
#include <QImage>
#include <QPainter>
#include <QPointer>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

const int THUMB_H = 90;     /* thumbnail height in pixels */
const int WORKERS = 2;      /* files read at the same time */
const int WAVE_RATE = 8000; /* audio is resampled to this for peaks */

struct Cache {
	/* main thread */
	QHash<QString, RfMediaInfo> infos;
	std::vector<std::pair<QPointer<QObject>, std::function<void(const QString &)>>> listeners;

	/* shared with workers */
	std::mutex mutex;
	std::condition_variable cv;
	std::deque<QString> queue;
	std::vector<std::thread> threads;
	std::atomic<bool> quit{false};
};

Cache *cache = nullptr;
bool cacheShutDown = false;

/* ---- posting results to the main thread ---- */

void notify(const QString &path)
{
	if (!cache)
		return;
	auto &ls = cache->listeners;
	ls.erase(std::remove_if(ls.begin(), ls.end(), [](const auto &l) { return l.first.isNull(); }), ls.end());
	auto copy = ls;
	for (auto &l : copy)
		if (l.first)
			l.second(path);
}

void post(const QString &path, std::function<void(RfMediaInfo &)> apply)
{
	QMetaObject::invokeMethod(
		qApp,
		[path, apply]() {
			if (!cache)
				return; /* shut down meanwhile */
			apply(cache->infos[path]);
			notify(path);
		},
		Qt::QueuedConnection);
}

/* ---- FFmpeg helpers (worker threads) ---- */

int interruptCb(void *opaque)
{
	return static_cast<std::atomic<bool> *>(opaque)->load() ? 1 : 0;
}

AVFormatContext *openFile(const QString &path, std::atomic<bool> &quit)
{
	AVFormatContext *fmt = avformat_alloc_context();
	if (!fmt)
		return nullptr;
	fmt->interrupt_callback.callback = interruptCb;
	fmt->interrupt_callback.opaque = &quit;
	QByteArray p = path.toUtf8();
	if (avformat_open_input(&fmt, p.constData(), nullptr, nullptr) < 0)
		return nullptr; /* fmt is freed on failure */
	if (avformat_find_stream_info(fmt, nullptr) < 0) {
		avformat_close_input(&fmt);
		return nullptr;
	}
	return fmt;
}

AVCodecContext *openDecoder(AVStream *st)
{
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec)
		return nullptr;
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return nullptr;
	if (avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, codec, nullptr) < 0) {
		avcodec_free_context(&ctx);
		return nullptr;
	}
	return ctx;
}

QImage frameToImage(AVFrame *f, int tw, int th, SwsContext *&sws)
{
	sws = sws_getCachedContext(sws, f->width, f->height, (AVPixelFormat)f->format, tw, th, AV_PIX_FMT_BGRA,
				   SWS_BILINEAR, nullptr, nullptr, nullptr);
	if (!sws)
		return QImage();
	QImage img(tw, th, QImage::Format_ARGB32);
	uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
	int lines[4] = {(int)img.bytesPerLine(), 0, 0, 0};
	sws_scale(sws, f->data, f->linesize, 0, f->height, dst, lines);
	return img;
}

/* One frame at or just after each of `count` evenly spaced times. */
QVector<QImage> readThumbs(const QString &path, int64_t durMs, double aspect, std::atomic<bool> &quit)
{
	QVector<QImage> out;
	AVFormatContext *fmt = openFile(path, quit);
	if (!fmt)
		return out;
	int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	AVCodecContext *ctx = vidx >= 0 ? openDecoder(fmt->streams[vidx]) : nullptr;
	if (!ctx) {
		avformat_close_input(&fmt);
		return out;
	}
	for (unsigned i = 0; i < fmt->nb_streams; i++)
		fmt->streams[i]->discard = (int)i == vidx ? AVDISCARD_DEFAULT : AVDISCARD_ALL;

	AVStream *st = fmt->streams[vidx];
	int th = THUMB_H;
	int tw = std::max(8, (int)std::lround(th * aspect));
	int count = (int)std::clamp<int64_t>(durMs / 1500, 4, 40);
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	SwsContext *sws = nullptr;

	for (int i = 0; i < count && !quit; i++) {
		int64_t tms = (int64_t)((i + 0.5) * (double)durMs / count);
		int64_t ts = av_rescale_q(tms, AVRational{1, 1000}, st->time_base);
		if (st->start_time != AV_NOPTS_VALUE)
			ts += st->start_time;
		av_seek_frame(fmt, vidx, ts, AVSEEK_FLAG_BACKWARD);
		avcodec_flush_buffers(ctx);

		QImage img;
		int decoded = 0;
		bool eof = false;
		while (img.isNull() && !quit) {
			if (!eof) {
				int r = av_read_frame(fmt, pkt);
				if (r < 0) {
					eof = true;
					avcodec_send_packet(ctx, nullptr);
				} else {
					if (pkt->stream_index == vidx)
						avcodec_send_packet(ctx, pkt);
					av_packet_unref(pkt);
				}
			}
			bool gotAny = false;
			while (avcodec_receive_frame(ctx, frame) == 0) {
				gotAny = true;
				int64_t pts = frame->best_effort_timestamp;
				if (pts == AV_NOPTS_VALUE || pts >= ts || ++decoded > 300 || eof)
					img = frameToImage(frame, tw, th, sws);
				av_frame_unref(frame);
				if (!img.isNull())
					break;
			}
			if (eof && !gotAny)
				break;
		}
		if (img.isNull() && !out.isEmpty())
			img = out.last(); /* past the last frame: repeat */
		if (!img.isNull())
			out.push_back(img);
	}

	sws_freeContext(sws);
	av_frame_free(&frame);
	av_packet_free(&pkt);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);
	return out;
}

/* Peak level per 1/PEAKS_PER_SEC s of the first audio track. */
QVector<float> readPeaks(const QString &path, std::atomic<bool> &quit)
{
	QVector<float> peaks;
	AVFormatContext *fmt = openFile(path, quit);
	if (!fmt)
		return peaks;
	int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	AVCodecContext *ctx = aidx >= 0 ? openDecoder(fmt->streams[aidx]) : nullptr;
	if (!ctx) {
		avformat_close_input(&fmt);
		return peaks;
	}
	for (unsigned i = 0; i < fmt->nb_streams; i++)
		fmt->streams[i]->discard = (int)i == aidx ? AVDISCARD_DEFAULT : AVDISCARD_ALL;

	AVChannelLayout inLayout = {}, mono = {};
	if (ctx->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || ctx->ch_layout.nb_channels <= 0)
		av_channel_layout_default(&inLayout, std::max(1, ctx->ch_layout.nb_channels));
	else
		av_channel_layout_copy(&inLayout, &ctx->ch_layout);
	av_channel_layout_default(&mono, 1);

	SwrContext *swr = nullptr;
	if (swr_alloc_set_opts2(&swr, &mono, AV_SAMPLE_FMT_FLT, WAVE_RATE, &inLayout, ctx->sample_fmt, ctx->sample_rate,
				0, nullptr) < 0 ||
	    swr_init(swr) < 0) {
		swr_free(&swr);
		av_channel_layout_uninit(&inLayout);
		avcodec_free_context(&ctx);
		avformat_close_input(&fmt);
		return peaks;
	}

	const int bucket = WAVE_RATE / RfMediaInfo::PEAKS_PER_SEC;
	float curPeak = 0.0f;
	int inBucket = 0;
	std::vector<float> buf;
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();

	auto consume = [&](AVFrame *f) {
		int n = swr_get_out_samples(swr, f ? f->nb_samples : 0);
		if (n <= 0)
			return;
		buf.resize(n);
		uint8_t *outp = reinterpret_cast<uint8_t *>(buf.data());
		int got = swr_convert(swr, &outp, n, f ? (const uint8_t **)f->extended_data : nullptr,
				      f ? f->nb_samples : 0);
		for (int i = 0; i < got; i++) {
			curPeak = std::max(curPeak, std::fabs(buf[i]));
			if (++inBucket >= bucket) {
				peaks.push_back(std::min(curPeak, 1.0f));
				curPeak = 0.0f;
				inBucket = 0;
			}
		}
	};

	bool eof = false;
	while (!quit) {
		if (!eof) {
			if (av_read_frame(fmt, pkt) < 0) {
				eof = true;
				avcodec_send_packet(ctx, nullptr);
			} else {
				if (pkt->stream_index == aidx)
					avcodec_send_packet(ctx, pkt);
				av_packet_unref(pkt);
			}
		}
		int r;
		while ((r = avcodec_receive_frame(ctx, frame)) == 0) {
			consume(frame);
			av_frame_unref(frame);
		}
		if (eof && r == AVERROR_EOF)
			break;
		if (eof && r != 0 && r != AVERROR(EAGAIN))
			break;
	}
	consume(nullptr); /* flush the resampler */
	if (inBucket > 0)
		peaks.push_back(std::min(curPeak, 1.0f));

	av_frame_free(&frame);
	av_packet_free(&pkt);
	swr_free(&swr);
	av_channel_layout_uninit(&inLayout);
	avcodec_free_context(&ctx);
	avformat_close_input(&fmt);
	if (quit)
		peaks.clear();
	return peaks;
}

void processFile(const QString &path, std::atomic<bool> &quit)
{
	/* 1. length and picture shape */
	int64_t durMs = 0;
	double aspect = 16.0 / 9.0;
	{
		AVFormatContext *fmt = openFile(path, quit);
		if (!fmt) {
			if (!quit)
				post(path, [](RfMediaInfo &m) {
					m.known = true;
					m.failed = true;
				});
			return;
		}
		if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
			durMs = fmt->duration / (AV_TIME_BASE / 1000);
		int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
		if (vidx >= 0) {
			AVCodecParameters *par = fmt->streams[vidx]->codecpar;
			if (par->width > 0 && par->height > 0) {
				AVRational sar = av_guess_sample_aspect_ratio(fmt, fmt->streams[vidx], nullptr);
				double s = (sar.num > 0 && sar.den > 0) ? av_q2d(sar) : 1.0;
				aspect = std::clamp(par->width * s / par->height, 0.3, 4.0);
			}
		}
		avformat_close_input(&fmt);
	}
	post(path, [durMs, aspect](RfMediaInfo &m) {
		m.known = true;
		m.durationMs = durMs;
		m.aspect = aspect;
	});
	if (quit || durMs <= 0)
		return;

	/* 2. thumbnails */
	QVector<QImage> imgs = readThumbs(path, durMs, aspect, quit);
	if (quit)
		return;
	post(path, [imgs](RfMediaInfo &m) {
		m.thumbs.clear();
		for (const QImage &img : imgs)
			m.thumbs.push_back(QPixmap::fromImage(img));
	});

	/* 3. waveform */
	QVector<float> peaks = readPeaks(path, quit);
	if (quit || peaks.isEmpty())
		return;
	float mx = *std::max_element(peaks.begin(), peaks.end());
	post(path, [peaks, mx](RfMediaInfo &m) {
		m.peaks = peaks;
		m.peakMax = mx;
	});
}

void workerLoop(Cache *c)
{
	for (;;) {
		QString path;
		{
			std::unique_lock<std::mutex> lock(c->mutex);
			c->cv.wait(lock, [c]() { return c->quit.load() || !c->queue.empty(); });
			if (c->quit)
				return;
			path = c->queue.front();
			c->queue.pop_front();
		}
		processFile(path, c->quit);
	}
}

} // namespace

/* ------------------------------------------------------------------------- */

RfMediaInfo RfMediaCache::info(const QString &path)
{
	if (path.isEmpty() || cacheShutDown)
		return RfMediaInfo();
	if (!cache)
		cache = new Cache();
	auto it = cache->infos.find(path);
	if (it != cache->infos.end())
		return it.value();

	cache->infos.insert(path, RfMediaInfo());
	{
		std::lock_guard<std::mutex> lock(cache->mutex);
		cache->queue.push_back(path);
		if ((int)cache->threads.size() < WORKERS)
			cache->threads.emplace_back(workerLoop, cache);
	}
	cache->cv.notify_one();
	return RfMediaInfo();
}

void RfMediaCache::subscribe(QObject *ctx, std::function<void(const QString &)> fn)
{
	if (cacheShutDown)
		return;
	if (!cache)
		cache = new Cache();
	cache->listeners.emplace_back(QPointer<QObject>(ctx), std::move(fn));
}

void RfMediaCache::shutdown()
{
	cacheShutDown = true;
	if (!cache)
		return;
	{
		std::lock_guard<std::mutex> lock(cache->mutex);
		cache->quit = true;
		cache->queue.clear();
	}
	cache->cv.notify_all();
	for (std::thread &t : cache->threads)
		if (t.joinable())
			t.join();
	delete cache;
	cache = nullptr;
}

/* ------------------------------------------------------------------------- */
/* Painting                                                                  */

QPixmap rfThumbAt(const RfMediaInfo &m, int64_t ms)
{
	int n = m.thumbs.size();
	if (n == 0 || m.durationMs <= 0)
		return QPixmap();
	int i = (int)std::clamp<int64_t>(ms * n / m.durationMs, 0, n - 1);
	return m.thumbs[i];
}

void rfPaintFilmstrip(QPainter &p, const QRectF &r, const RfMediaInfo &m, int64_t fromMs, int64_t toMs)
{
	p.save();
	p.setClipRect(r, Qt::IntersectClip);
	p.fillRect(r, QColor(20, 22, 26));
	if (!m.thumbs.isEmpty() && m.durationMs > 0 && toMs > fromMs && r.width() > 0) {
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		double tileW = std::max(8.0, r.height() * m.aspect);
		for (double x = r.left(); x < r.right(); x += tileW) {
			double mid = std::min(x + tileW / 2, r.right());
			int64_t t = fromMs + (int64_t)((mid - r.left()) / r.width() * (double)(toMs - fromMs));
			QPixmap px = rfThumbAt(m, t);
			p.drawPixmap(QRectF(x, r.top(), tileW, r.height()), px, QRectF(px.rect()));
			p.fillRect(QRectF(x, r.top(), 1, r.height()), QColor(0, 0, 0, 90)); /* frame edges */
		}
	}
	p.restore();
}

void rfPaintWaveform(QPainter &p, const QRectF &r, const RfMediaInfo &m, int64_t fromMs, int64_t toMs,
		     const QColor &color)
{
	int cols = (int)r.width();
	int n = m.peaks.size();
	if (n == 0 || cols <= 0 || toMs <= fromMs)
		return;
	float norm = m.peakMax > 0.01f ? 1.0f / m.peakMax : 1.0f;
	double perMs = RfMediaInfo::PEAKS_PER_SEC / 1000.0;
	double span = (double)(toMs - fromMs);
	double h = r.height() - 2;

	QVector<QLineF> lines;
	lines.reserve(cols);
	for (int c = 0; c < cols; c++) {
		double t0 = fromMs + span * c / cols;
		double t1 = fromMs + span * (c + 1) / cols;
		int i0 = std::clamp((int)(t0 * perMs), 0, n - 1);
		int i1 = std::clamp((int)(t1 * perMs), i0 + 1, n);
		float pk = 0.0f;
		for (int i = i0; i < i1; i++)
			pk = std::max(pk, m.peaks[i]);
		double v = std::sqrt(std::min(1.0f, pk * norm)) * h; /* sqrt: quiet parts stay visible */
		if (v < 0.5)
			continue;
		double x = r.left() + c + 0.5;
		lines.push_back(QLineF(x, r.bottom() - 1, x, r.bottom() - 1 - v));
	}
	p.save();
	p.setPen(QPen(color, 1));
	p.drawLines(lines);
	p.restore();
}
