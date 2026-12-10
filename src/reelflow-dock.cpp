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
 * ReelFlow dock: a panel inside OBS to control ReelFlow sources.
 *
 * It talks to the source only through public OBS APIs:
 *   - media controls (play, pause, stop, seek)
 *   - the source's settings (playlist, fade length, loop, and which clips
 *     are ticked: clip_edits[path].enabled)
 *   - the source's proc handlers "get_status" and "select_index"
 * A timer polls the selected source a few times a second.
 */

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs.hpp>

#include "reelflow-editor.hpp"
#include "reelflow-media.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollBar>
#include <QShortcut>
#include <QSlider>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cstring>

static const char *SOURCE_ID = "reelflow_source";
static const char *DOCK_ID = "reelflow_dock";

static const QStringList media_name_filters = {"*.mp4", "*.mkv", "*.mov", "*.webm", "*.avi", "*.flv",
					       "*.ts",  "*.m4v", "*.mpg", "*.mpeg", "*.gif", "*.wmv"};

static bool is_reelflow(obs_source_t *src)
{
	const char *id = src ? obs_source_get_unversioned_id(src) : nullptr;
	return id && strcmp(id, SOURCE_ID) == 0;
}

static QString format_ms(int64_t ms)
{
	if (ms < 0)
		ms = 0;
	int64_t s = ms / 1000;
	return QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}

/* ------------------------------------------------------------------------- */
/* Icons, drawn in code so they're crisp at any scale and match the theme    */

enum class Icon { Play, Pause, Stop, Prev, Next, Up, Down, Remove, Plus, Folder, Edit };

static QIcon make_icon(Icon kind, QColor color)
{
	const int S = 64;
	QPixmap px(S, S);
	px.fill(Qt::transparent);
	QPainter p(&px);
	p.setRenderHint(QPainter::Antialiasing);
	QPen pen(color, 6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
	p.setPen(Qt::NoPen);
	p.setBrush(color);

	auto triangle = [&](double x0, double x1, double cy, double h) {
		QPainterPath t;
		t.moveTo(x0, cy - h / 2);
		t.lineTo(x1, cy);
		t.lineTo(x0, cy + h / 2);
		t.closeSubpath();
		p.drawPath(t);
	};

	switch (kind) {
	case Icon::Play:
		triangle(20, 50, 32, 36);
		break;
	case Icon::Pause:
		p.drawRoundedRect(QRectF(17, 14, 11, 36), 3, 3);
		p.drawRoundedRect(QRectF(36, 14, 11, 36), 3, 3);
		break;
	case Icon::Stop:
		p.drawRoundedRect(QRectF(17, 17, 30, 30), 5, 5);
		break;
	case Icon::Prev:
		p.drawRoundedRect(QRectF(14, 16, 7, 32), 2, 2);
		triangle(48, 22, 32, 32);
		break;
	case Icon::Next:
		p.drawRoundedRect(QRectF(43, 16, 7, 32), 2, 2);
		triangle(16, 42, 32, 32);
		break;
	case Icon::Up:
	case Icon::Down: {
		p.setPen(pen);
		p.setBrush(Qt::NoBrush);
		double d = kind == Icon::Up ? -1 : 1;
		p.drawLine(QPointF(18, 32 - d * 8), QPointF(32, 32 + d * 8));
		p.drawLine(QPointF(32, 32 + d * 8), QPointF(46, 32 - d * 8));
		break;
	}
	case Icon::Remove:
		p.setPen(pen);
		p.setBrush(Qt::NoBrush);
		p.drawLine(QPointF(14, 20), QPointF(50, 20));
		p.drawLine(QPointF(26, 13), QPointF(38, 13));
		p.drawRoundedRect(QRectF(19, 21, 26, 30), 4, 4);
		break;
	case Icon::Plus:
		p.setPen(pen);
		p.drawLine(QPointF(32, 16), QPointF(32, 48));
		p.drawLine(QPointF(16, 32), QPointF(48, 32));
		break;
	case Icon::Folder: {
		p.setPen(QPen(color, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
		p.setBrush(Qt::NoBrush);
		QPainterPath f;
		f.moveTo(12, 48);
		f.lineTo(12, 18);
		f.lineTo(26, 18);
		f.lineTo(31, 24);
		f.lineTo(52, 24);
		f.lineTo(52, 48);
		f.closeSubpath();
		p.drawPath(f);
		break;
	}
	case Icon::Edit: {
		/* three clip blocks on a track, with a playhead */
		p.drawRoundedRect(QRectF(8, 24, 14, 18), 3, 3);
		p.drawRoundedRect(QRectF(25, 24, 18, 18), 3, 3);
		p.drawRoundedRect(QRectF(46, 24, 10, 18), 3, 3);
		p.setPen(QPen(color, 4, Qt::SolidLine, Qt::RoundCap));
		p.drawLine(QPointF(34, 12), QPointF(34, 54));
		break;
	}
	}
	return QIcon(px);
}

/* ------------------------------------------------------------------------- */
/* Playlist row: tick, thumbnail, name and length                            */

enum Roles { PathRole = Qt::UserRole, CurrentRole, InRole, OutRole };

class ClipDelegate : public QStyledItemDelegate {
public:
	using QStyledItemDelegate::QStyledItemDelegate;

	static constexpr int ROW_H = 56;

	static QRect checkRect(const QRect &row) { return QRect(row.left() + 12, row.center().y() - 9, 18, 18); }

	QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override { return QSize(200, ROW_H); }

	void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &idx) const override
	{
		p->save();
		p->setRenderHint(QPainter::Antialiasing);
		QRectF r = QRectF(opt.rect).adjusted(4, 2, -4, -2);
		bool sel = opt.state & QStyle::State_Selected;
		bool hover = opt.state & QStyle::State_MouseOver;
		bool cur = idx.data(CurrentRole).toBool();
		bool on = idx.data(Qt::CheckStateRole).toInt() == Qt::Checked;
		QString path = idx.data(PathRole).toString();
		int64_t in = idx.data(InRole).toLongLong();
		int64_t out = idx.data(OutRole).toLongLong();

		/* row background */
		p->setPen(Qt::NoPen);
		if (sel)
			p->setBrush(QColor(46, 196, 204, 38));
		else if (hover)
			p->setBrush(QColor(255, 255, 255, 12));
		else
			p->setBrush(Qt::NoBrush);
		p->drawRoundedRect(r, 8, 8);
		if (cur) {
			p->setBrush(rf_theme::accent);
			p->drawRoundedRect(QRectF(r.left(), r.top() + 10, 3, r.height() - 20), 1.5, 1.5);
		}

		/* tick */
		QRectF cr = checkRect(opt.rect);
		if (on) {
			p->setBrush(rf_theme::accent);
			p->drawEllipse(cr);
			QPainterPath tick;
			tick.moveTo(cr.left() + 4.5, cr.center().y());
			tick.lineTo(cr.left() + 7.5, cr.center().y() + 3.5);
			tick.lineTo(cr.right() - 4, cr.top() + 5.5);
			p->setPen(QPen(rf_theme::bg, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
			p->setBrush(Qt::NoBrush);
			p->drawPath(tick);
		} else {
			p->setPen(QPen(QColor(110, 116, 126), 1.5));
			p->setBrush(Qt::NoBrush);
			p->drawEllipse(cr.adjusted(1, 1, -1, -1));
		}
		if (!on)
			p->setOpacity(0.45);

		/* thumbnail */
		RfMediaInfo media = RfMediaCache::info(path);
		double th = r.height() - 12;
		QRectF tr(cr.right() + 12, r.top() + 6, th * 16.0 / 9.0, th);
		QPainterPath shape;
		shape.addRoundedRect(tr, 5, 5);
		p->setClipPath(shape);
		QPixmap px = rfThumbAt(media, in);
		if (!px.isNull()) {
			p->setRenderHint(QPainter::SmoothPixmapTransform);
			/* cover: fill the box, cropping the long side */
			QRectF src(px.rect());
			double want = tr.width() / tr.height();
			if (src.width() / src.height() > want) {
				double w = src.height() * want;
				src = QRectF(src.center().x() - w / 2, src.top(), w, src.height());
			} else {
				double h = src.width() / want;
				src = QRectF(src.left(), src.center().y() - h / 2, src.width(), h);
			}
			p->drawPixmap(tr, px, src);
		} else {
			p->fillRect(tr, QColor(42, 46, 53));
		}
		if (cur) {
			p->fillRect(tr, QColor(0, 0, 0, 90));
			QPainterPath play;
			QPointF c = tr.center();
			play.moveTo(c.x() - 5, c.y() - 7);
			play.lineTo(c.x() + 7, c.y());
			play.lineTo(c.x() - 5, c.y() + 7);
			play.closeSubpath();
			p->fillPath(play, Qt::white);
		}
		p->setClipping(false);

		/* text */
		QRectF textR(tr.right() + 10, r.top() + 7, r.right() - tr.right() - 18, r.height() - 14);
		QFont nameFont = opt.font;
		nameFont.setBold(true);
		p->setFont(nameFont);
		p->setPen(cur ? rf_theme::accent : rf_theme::text);
		QString name = QFileInfo(path).completeBaseName();
		p->drawText(textR, Qt::AlignTop | Qt::AlignLeft,
			    p->fontMetrics().elidedText(name, Qt::ElideRight, (int)textR.width()));

		QFont subFont = opt.font;
		subFont.setPointSizeF(subFont.pointSizeF() * 0.88);
		p->setFont(subFont);
		QString sub;
		if (media.failed) {
			sub = "File not found";
		} else if (media.durationMs > 0) {
			int64_t end = out > 0 ? std::min(out, media.durationMs) : media.durationMs;
			sub = format_ms(end - in);
			if (in > 0 || out > 0)
				sub += "  ·  trimmed";
		} else {
			sub = "Reading...";
		}
		if (cur)
			sub = "Now playing  ·  " + sub;
		else if (!on)
			sub += "  ·  skipped";
		p->setPen(media.failed ? QColor(255, 120, 120) : rf_theme::muted);
		p->drawText(textR, Qt::AlignBottom | Qt::AlignLeft,
			    p->fontMetrics().elidedText(sub, Qt::ElideRight, (int)textR.width()));
		p->restore();
	}

	bool editorEvent(QEvent *e, QAbstractItemModel *model, const QStyleOptionViewItem &opt,
			 const QModelIndex &idx) override
	{
		auto toggle = [&]() {
			bool on = idx.data(Qt::CheckStateRole).toInt() == Qt::Checked;
			model->setData(idx, on ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
		};
		QRect hit = checkRect(opt.rect).adjusted(-6, -6, 6, 6);
		if (e->type() == QEvent::MouseButtonRelease || e->type() == QEvent::MouseButtonDblClick) {
			auto *me = static_cast<QMouseEvent *>(e);
			if (hit.contains(me->position().toPoint())) {
				if (e->type() == QEvent::MouseButtonRelease)
					toggle();
				return true; /* a double-click on the tick doesn't open the editor */
			}
		} else if (e->type() == QEvent::KeyPress) {
			auto *ke = static_cast<QKeyEvent *>(e);
			if (ke->key() == Qt::Key_Space) {
				toggle();
				return true;
			}
		}
		return false;
	}
};

/* Rounded thumbnail of the clip that's playing. */
class NowThumb : public QWidget {
public:
	QPixmap pixmap;
	bool playing = false;

	explicit NowThumb(QWidget *parent) : QWidget(parent) { setFixedSize(112, 63); }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		QPainterPath shape;
		shape.addRoundedRect(QRectF(rect()), 8, 8);
		p.setClipPath(shape);
		if (pixmap.isNull()) {
			p.fillRect(rect(), QColor(42, 46, 53));
			QPointF c = QRectF(rect()).center();
			p.setPen(QPen(rf_theme::muted, 2));
			p.drawEllipse(c, 14, 14);
			p.drawEllipse(c, 3, 3);
			return;
		}
		p.drawPixmap(QRectF(rect()), pixmap, QRectF(pixmap.rect()));
		if (playing) {
			/* little "live" bars in the corner */
			p.fillRect(QRectF(width() - 26, height() - 20, 20, 14), QColor(0, 0, 0, 140));
			p.setPen(Qt::NoPen);
			p.setBrush(rf_theme::accent);
			for (int i = 0; i < 3; i++) {
				double h = 4 + ((i * 5 + QTime::currentTime().msec() / 125) % 7);
				p.drawRect(QRectF(width() - 23 + i * 5, height() - 8 - h, 3, h));
			}
		}
	}
};

/* ------------------------------------------------------------------------- */

static const char *DOCK_STYLE = R"(
#rfDock QFrame#rfCard {
	background: #1f2228;
	border: 1px solid #2d3139;
	border-radius: 12px;
}
#rfDock QLabel#rfTitle { color: #eceef1; font-weight: 600; font-size: 13px; }
#rfDock QLabel#rfSection { color: #8b919a; font-weight: 600; font-size: 11px; }
#rfDock QLabel#rfTime { color: #aab0b8; font-size: 11px; }
#rfDock QLabel#rfEmpty { color: #8b919a; padding: 18px; }
#rfDock QSlider::groove:horizontal { height: 4px; background: #343944; border-radius: 2px; }
#rfDock QSlider::sub-page:horizontal { background: #2ec4cc; border-radius: 2px; }
#rfDock QSlider::handle:horizontal {
	background: #ffffff; width: 12px; height: 12px; margin: -4px 0; border-radius: 6px;
}
#rfDock QSlider::handle:horizontal:hover { background: #2ec4cc; }
#rfDock QToolButton#rfIcon {
	background: transparent; border: none; border-radius: 8px; padding: 5px; color: #c9ced5;
}
#rfDock QToolButton#rfIcon:hover { background: #2b2f37; }
#rfDock QToolButton#rfIcon:pressed { background: #353a44; }
#rfDock QToolButton#rfPlay { background: #2ec4cc; border: none; border-radius: 22px; }
#rfDock QToolButton#rfPlay:hover { background: #4fd6dd; }
#rfDock QToolButton#rfPlay:disabled { background: #2d3139; }
#rfDock QListWidget {
	background: #1a1c21; border: 1px solid #2d3139; border-radius: 12px; outline: 0; padding: 4px;
}
#rfDock QPushButton#rfAccent {
	background: #2ec4cc; color: #0d1416; border: none; border-radius: 8px;
	padding: 7px 14px; font-weight: 600;
}
#rfDock QPushButton#rfAccent:hover { background: #4fd6dd; }
#rfDock QPushButton#rfAccent:disabled { background: #2d3139; color: #6b7079; }
)";

class ReelFlowDock : public QWidget {
public:
	explicit ReelFlowDock(QWidget *parent);
	~ReelFlowDock() override;

	void shutdown()
	{
		timer.stop();
		if (editor)
			editor->shutdown();
	}

protected:
	void dragEnterEvent(QDragEnterEvent *e) override;
	void dropEvent(QDropEvent *e) override;

private:
	QComboBox *sourceCombo;
	NowThumb *nowThumb;
	QLabel *nowPlaying;
	QLabel *nowSub;
	QSlider *seek;
	QLabel *timeLabel;
	QLabel *totalLabel;
	QToolButton *prevBtn;
	QToolButton *playBtn;
	QToolButton *nextBtn;
	QToolButton *stopBtn;
	QLabel *countLabel;
	QListWidget *list;
	QLabel *emptyLabel;
	QToolButton *removeBtn;
	QToolButton *upBtn;
	QToolButton *downBtn;
	QSpinBox *fadeSpin;
	QCheckBox *loopCheck;
	QPushButton *editBtn;
	ReelFlowEditor *editor = nullptr;
	QTimer timer;

	QIcon playIcon, pauseIcon;
	bool showingPause = false;

	QStringList files;   /* clips of the selected source (folders expanded) */
	QList<bool> enabled; /* tick state of each clip */
	int curIndex = -1;
	QString selectAfterUpdate;
	bool seeking = false;
	bool loadingSettings = false;
	int tickCount = 0;

	OBSSourceAutoRelease currentSource();
	void refreshSources();
	void loadSettings();
	void poll();
	void rebuildList();
	void refreshTrims();
	void updateButtons();

	QStringList readEntries();
	void writeEntries(const QStringList &entries);
	void writeSetting(const char *key, long long value, bool isBool);
	void addFiles(const QStringList &paths);
	void removeSelected();
	void moveSelected(int delta);
	QList<bool> readEnabled(const QStringList &paths);
	void setEnabled(const QString &path, bool on);
	void openEditor(int row);
	void play();
	void selectIndex(int index);
	void step(int delta);
};

static QToolButton *icon_button(QWidget *parent, Icon icon, const QString &tip, int size = 30)
{
	auto *b = new QToolButton(parent);
	b->setObjectName("rfIcon");
	b->setIcon(make_icon(icon, QColor(201, 206, 213)));
	b->setIconSize(QSize(size - 12, size - 12));
	b->setFixedSize(size, size);
	b->setToolTip(tip);
	b->setCursor(Qt::PointingHandCursor);
	return b;
}

ReelFlowDock::ReelFlowDock(QWidget *parent) : QWidget(parent)
{
	setObjectName("rfDock");
	setStyleSheet(DOCK_STYLE);
	setAcceptDrops(true);

	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(8, 8, 8, 8);
	root->setSpacing(8);

	/* Which ReelFlow source to control */
	sourceCombo = new QComboBox(this);
	sourceCombo->setPlaceholderText("Add a \"ReelFlow (Playlist)\" source first");
	sourceCombo->setToolTip("The ReelFlow source this dock controls");
	root->addWidget(sourceCombo);

	/* ---- Now playing card ---- */
	auto *card = new QFrame(this);
	card->setObjectName("rfCard");
	auto *cardL = new QVBoxLayout(card);
	cardL->setContentsMargins(12, 12, 12, 10);
	cardL->setSpacing(8);

	auto *nowRow = new QHBoxLayout();
	nowRow->setSpacing(12);
	nowThumb = new NowThumb(card);
	nowRow->addWidget(nowThumb);
	auto *nowText = new QVBoxLayout();
	nowText->setSpacing(2);
	nowSub = new QLabel("STOPPED", card);
	nowSub->setObjectName("rfSection");
	nowPlaying = new QLabel("Nothing playing", card);
	nowPlaying->setObjectName("rfTitle");
	nowPlaying->setWordWrap(true);
	nowPlaying->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	nowText->addStretch(1);
	nowText->addWidget(nowSub);
	nowText->addWidget(nowPlaying);
	nowText->addStretch(1);
	nowRow->addLayout(nowText, 1);
	cardL->addLayout(nowRow);

	auto *seekRow = new QHBoxLayout();
	seekRow->setSpacing(8);
	timeLabel = new QLabel("0:00", card);
	timeLabel->setObjectName("rfTime");
	totalLabel = new QLabel("0:00", card);
	totalLabel->setObjectName("rfTime");
	seek = new QSlider(Qt::Horizontal, card);
	seek->setCursor(Qt::PointingHandCursor);
	seekRow->addWidget(timeLabel);
	seekRow->addWidget(seek, 1);
	seekRow->addWidget(totalLabel);
	cardL->addLayout(seekRow);

	playIcon = make_icon(Icon::Play, QColor(13, 20, 22));
	pauseIcon = make_icon(Icon::Pause, QColor(13, 20, 22));
	auto *transport = new QHBoxLayout();
	transport->setSpacing(10);
	stopBtn = icon_button(card, Icon::Stop, "Stop", 34);
	prevBtn = icon_button(card, Icon::Prev, "Blend into the previous ticked clip", 34);
	playBtn = new QToolButton(card);
	playBtn->setObjectName("rfPlay");
	playBtn->setIcon(playIcon);
	playBtn->setIconSize(QSize(22, 22));
	playBtn->setFixedSize(44, 44);
	playBtn->setCursor(Qt::PointingHandCursor);
	playBtn->setToolTip("Play from the selected clip, or pause");
	nextBtn = icon_button(card, Icon::Next, "Blend into the next ticked clip", 34);
	auto *spacer = new QWidget(card);
	spacer->setFixedSize(34, 34);
	transport->addStretch(1);
	transport->addWidget(stopBtn);
	transport->addWidget(prevBtn);
	transport->addWidget(playBtn);
	transport->addWidget(nextBtn);
	transport->addWidget(spacer); /* keeps the play button centred */
	transport->addStretch(1);
	cardL->addLayout(transport);
	root->addWidget(card);

	/* ---- Playlist ---- */
	auto *plHead = new QHBoxLayout();
	plHead->setSpacing(2);
	auto *plTitle = new QLabel("PLAYLIST", this);
	plTitle->setObjectName("rfSection");
	countLabel = new QLabel(this);
	countLabel->setObjectName("rfSection");
	auto *addFilesBtn = icon_button(this, Icon::Plus, "Add clips (or drop files on the dock)");
	auto *addFolderBtn = icon_button(this, Icon::Folder, "Add every clip in a folder");
	plHead->addWidget(plTitle);
	plHead->addSpacing(6);
	plHead->addWidget(countLabel);
	plHead->addStretch(1);
	plHead->addWidget(addFilesBtn);
	plHead->addWidget(addFolderBtn);
	root->addLayout(plHead);

	list = new QListWidget(this);
	list->setItemDelegate(new ClipDelegate(list));
	list->setMouseTracking(true);
	list->viewport()->setAttribute(Qt::WA_Hover);
	list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
	list->setToolTip("Tick the clips to play; unticked clips are skipped.\n"
			 "Double-click a clip to open it in the timeline editor.");
	root->addWidget(list, 1);
	auto *delKey = new QShortcut(QKeySequence::Delete, list, nullptr, nullptr, Qt::WidgetShortcut);
	connect(delKey, &QShortcut::activated, this, [this]() { removeSelected(); });

	emptyLabel = new QLabel("No clips yet.\nClick + or drop video files here.", this);
	emptyLabel->setObjectName("rfEmpty");
	emptyLabel->setAlignment(Qt::AlignCenter);
	root->addWidget(emptyLabel, 1);

	auto *editRow = new QHBoxLayout();
	editRow->setSpacing(2);
	upBtn = icon_button(this, Icon::Up, "Move up");
	downBtn = icon_button(this, Icon::Down, "Move down");
	removeBtn = icon_button(this, Icon::Remove, "Remove from the playlist");
	editBtn = new QPushButton("  Timeline editor", this);
	editBtn->setObjectName("rfAccent");
	editBtn->setIcon(make_icon(Icon::Edit, QColor(13, 20, 22)));
	editBtn->setCursor(Qt::PointingHandCursor);
	editBtn->setToolTip("Edit the clips on a timeline: trims, zoom and slow motion");
	editRow->addWidget(upBtn);
	editRow->addWidget(downBtn);
	editRow->addWidget(removeBtn);
	editRow->addStretch(1);
	editRow->addWidget(editBtn);
	root->addLayout(editRow);

	/* ---- Blend + loop ---- */
	auto *settingsCard = new QFrame(this);
	settingsCard->setObjectName("rfCard");
	auto *fadeRow = new QHBoxLayout(settingsCard);
	fadeRow->setContentsMargins(12, 8, 12, 8);
	auto *blendLabel = new QLabel("Blend", settingsCard);
	blendLabel->setObjectName("rfSection");
	fadeRow->addWidget(blendLabel);
	fadeSpin = new QSpinBox(settingsCard);
	fadeSpin->setRange(0, 10000);
	fadeSpin->setSingleStep(100);
	fadeSpin->setSuffix(" ms");
	fadeSpin->setToolTip("How long each clip blends into the next. 0 = hard cut");
	fadeRow->addWidget(fadeSpin, 1);
	fadeRow->addSpacing(8);
	loopCheck = new QCheckBox("Loop", settingsCard);
	loopCheck->setToolTip("Start over after the last clip");
	fadeRow->addWidget(loopCheck);
	root->addWidget(settingsCard);

	/* --- Wiring --- */
	connect(sourceCombo, &QComboBox::currentIndexChanged, this, [this](int) {
		files.clear();
		curIndex = -1;
		list->clear();
		loadSettings();
		poll();
	});

	connect(stopBtn, &QToolButton::clicked, this, [this]() {
		if (auto src = currentSource())
			obs_source_media_stop(src);
	});
	connect(playBtn, &QToolButton::clicked, this, [this]() {
		auto src = currentSource();
		if (src && obs_source_media_get_state(src) == OBS_MEDIA_STATE_PLAYING)
			obs_source_media_play_pause(src, true);
		else
			play();
	});
	connect(prevBtn, &QToolButton::clicked, this, [this]() { step(-1); });
	connect(nextBtn, &QToolButton::clicked, this, [this]() { step(1); });

	connect(seek, &QSlider::sliderPressed, this, [this]() { seeking = true; });
	connect(seek, &QSlider::sliderReleased, this, [this]() {
		seeking = false;
		if (auto src = currentSource())
			obs_source_media_set_time(src, seek->value());
	});

	connect(list, &QListWidget::itemDoubleClicked, this,
		[this](QListWidgetItem *item) { openEditor(list->row(item)); });
	connect(list, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
		int row = list->row(item);
		if (row < 0 || row >= files.size())
			return;
		bool on = item->checkState() == Qt::Checked;
		if (row < enabled.size())
			enabled[row] = on;
		setEnabled(files[row], on);
	});
	connect(list, &QListWidget::currentRowChanged, this, [this](int) { updateButtons(); });

	connect(addFilesBtn, &QToolButton::clicked, this, [this]() {
		QString filter = "Media Files (" + media_name_filters.join(' ') + ");;All Files (*.*)";
		QStringList paths = QFileDialog::getOpenFileNames(this, "Add clips", QString(), filter);
		addFiles(paths);
	});
	connect(addFolderBtn, &QToolButton::clicked, this, [this]() {
		QString dir = QFileDialog::getExistingDirectory(this, "Add every clip in a folder");
		if (dir.isEmpty())
			return;
		QDir d(dir);
		QStringList names = d.entryList(media_name_filters, QDir::Files, QDir::Name);
		QStringList paths;
		for (const QString &n : names)
			paths << d.absoluteFilePath(n);
		addFiles(paths);
	});
	connect(editBtn, &QPushButton::clicked, this, [this]() {
		int row = list->currentRow();
		openEditor(row >= 0 && row < files.size() ? row : (curIndex >= 0 ? curIndex : 0));
	});
	connect(removeBtn, &QToolButton::clicked, this, [this]() { removeSelected(); });
	connect(upBtn, &QToolButton::clicked, this, [this]() { moveSelected(-1); });
	connect(downBtn, &QToolButton::clicked, this, [this]() { moveSelected(1); });

	connect(fadeSpin, &QSpinBox::valueChanged, this, [this](int v) {
		if (!loadingSettings)
			writeSetting("fade_ms", v, false);
	});
	connect(loopCheck, &QCheckBox::toggled, this, [this](bool on) {
		if (!loadingSettings)
			writeSetting("loop", on, true);
	});

	/* thumbnails and lengths arrive in the background */
	RfMediaCache::subscribe(this, [this](const QString &path) {
		if (files.contains(path))
			list->viewport()->update();
	});

	connect(&timer, &QTimer::timeout, this, [this]() { poll(); });
	timer.start(200);

	refreshSources();
	updateButtons();
}

ReelFlowDock::~ReelFlowDock()
{
	timer.stop();
}

void ReelFlowDock::dragEnterEvent(QDragEnterEvent *e)
{
	if (e->mimeData()->hasUrls())
		e->acceptProposedAction();
}

void ReelFlowDock::dropEvent(QDropEvent *e)
{
	QStringList paths;
	for (const QUrl &url : e->mimeData()->urls()) {
		if (!url.isLocalFile())
			continue;
		QFileInfo fi(url.toLocalFile());
		if (fi.isDir()) {
			QDir d(fi.absoluteFilePath());
			for (const QString &n : d.entryList(media_name_filters, QDir::Files, QDir::Name))
				paths << d.absoluteFilePath(n);
		} else if (QDir::match(media_name_filters, fi.fileName())) {
			paths << fi.absoluteFilePath();
		}
	}
	addFiles(paths);
	e->acceptProposedAction();
}

OBSSourceAutoRelease ReelFlowDock::currentSource()
{
	QString name = sourceCombo->currentText();
	if (name.isEmpty())
		return nullptr;
	OBSSourceAutoRelease src = obs_get_source_by_name(name.toUtf8().constData());
	if (src && !is_reelflow(src))
		return nullptr;
	return src;
}

void ReelFlowDock::refreshSources()
{
	QStringList names;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			if (is_reelflow(src))
				static_cast<QStringList *>(param)->append(obs_source_get_name(src));
			return true;
		},
		&names);
	names.sort();

	QStringList existing;
	for (int i = 0; i < sourceCombo->count(); i++)
		existing << sourceCombo->itemText(i);
	if (names == existing)
		return;

	QString keep = sourceCombo->currentText();
	sourceCombo->blockSignals(true);
	sourceCombo->clear();
	sourceCombo->addItems(names);
	int idx = names.indexOf(keep);
	sourceCombo->setCurrentIndex(idx >= 0 ? idx : (names.isEmpty() ? -1 : 0));
	sourceCombo->blockSignals(false);
	sourceCombo->setVisible(names.size() != 1); /* only worth showing with a choice */

	if (sourceCombo->currentText() != keep) {
		files.clear();
		curIndex = -1;
		list->clear();
		loadSettings();
	}
}

void ReelFlowDock::loadSettings()
{
	loadingSettings = true;
	if (auto src = currentSource()) {
		OBSDataAutoRelease s = obs_source_get_settings(src);
		fadeSpin->setValue((int)obs_data_get_int(s, "fade_ms"));
		loopCheck->setChecked(obs_data_get_bool(s, "loop"));
		fadeSpin->setEnabled(true);
		loopCheck->setEnabled(true);
	} else {
		fadeSpin->setEnabled(false);
		loopCheck->setEnabled(false);
	}
	loadingSettings = false;
}

void ReelFlowDock::poll()
{
	if (!isVisible())
		return;

	if (++tickCount % 5 == 0)
		refreshSources();

	auto src = currentSource();
	if (!src) {
		nowPlaying->setText("Add a \"ReelFlow (Playlist)\" source to a scene");
		nowSub->setText("NO SOURCE");
		nowThumb->pixmap = QPixmap();
		nowThumb->update();
		timeLabel->setText("0:00");
		totalLabel->setText("0:00");
		seek->setRange(0, 0);
		for (QToolButton *b : {playBtn, prevBtn, nextBtn, stopBtn})
			b->setEnabled(false);
		if (!files.isEmpty()) {
			files.clear();
			curIndex = -1;
			list->clear();
		}
		updateButtons();
		return;
	}

	/* Playlist and current clip */
	calldata_t cd;
	calldata_init(&cd);
	proc_handler_call(obs_source_get_proc_handler(src), "get_status", &cd);
	int index = (int)calldata_int(&cd, "index");
	const char *f = calldata_string(&cd, "files");
	QStringList newFiles = (f && *f) ? QString::fromUtf8(f).split('\n') : QStringList();
	calldata_free(&cd);

	QList<bool> newEnabled = readEnabled(newFiles);

	if (newFiles != files || index != curIndex || newEnabled != enabled) {
		bool filesChanged = newFiles != files;
		files = newFiles;
		enabled = newEnabled;
		curIndex = index;
		rebuildList();
		if (filesChanged && !selectAfterUpdate.isEmpty()) {
			int row = files.indexOf(selectAfterUpdate);
			if (row >= 0)
				list->setCurrentRow(row);
			selectAfterUpdate.clear();
		}
	} else if (tickCount % 10 == 0) {
		refreshTrims(); /* trims made in the editor change the lengths shown */
	}

	/* Time and transport state */
	int64_t duration = obs_source_media_get_duration(src);
	int64_t time = obs_source_media_get_time(src);
	enum obs_media_state state = obs_source_media_get_state(src);
	bool isPlaying = state == OBS_MEDIA_STATE_PLAYING;
	bool hasClip = curIndex >= 0 && curIndex < files.size();

	if (hasClip) {
		nowPlaying->setText(QFileInfo(files[curIndex]).completeBaseName());
		QString what = isPlaying ? "PLAYING" : state == OBS_MEDIA_STATE_PAUSED ? "PAUSED" : "READY";
		nowSub->setText(QString("%1  ·  CLIP %2 OF %3").arg(what).arg(curIndex + 1).arg(files.size()));
		RfMediaInfo media = RfMediaCache::info(files[curIndex]);
		nowThumb->pixmap = rfThumbAt(media, time);
	} else {
		nowPlaying->setText(files.isEmpty() ? "Playlist is empty" : "Stopped");
		nowSub->setText(files.isEmpty() ? "ADD CLIPS BELOW" : QString("%1 CLIPS").arg(files.size()));
		nowThumb->pixmap = QPixmap();
	}
	nowSub->setStyleSheet(isPlaying ? "color: #2ec4cc;" : QString());
	nowThumb->playing = isPlaying;
	nowThumb->update();

	timeLabel->setText(format_ms(time));
	totalLabel->setText(format_ms(duration));
	if (!seeking) {
		seek->blockSignals(true);
		seek->setRange(0, (int)qMax<int64_t>(duration, 0));
		seek->setValue((int)time);
		seek->blockSignals(false);
	}

	if (isPlaying != showingPause) {
		playBtn->setIcon(isPlaying ? pauseIcon : playIcon);
		showingPause = isPlaying;
	}
	playBtn->setEnabled(!files.isEmpty());
	prevBtn->setEnabled(files.size() > 1);
	nextBtn->setEnabled(files.size() > 1);
	stopBtn->setEnabled(state == OBS_MEDIA_STATE_PLAYING || state == OBS_MEDIA_STATE_PAUSED);

	/* Pick up changes made in the source's Properties window */
	if (tickCount % 5 == 0 && !fadeSpin->hasFocus())
		loadSettings();
}

void ReelFlowDock::rebuildList()
{
	/* trims, to show each clip's played length */
	auto src = currentSource();
	OBSDataAutoRelease s = src ? obs_source_get_settings(src) : nullptr;
	OBSDataAutoRelease edits = s ? obs_data_get_obj(s, "clip_edits") : nullptr;

	int keepRow = list->currentRow();
	int keepScroll = list->verticalScrollBar() ? list->verticalScrollBar()->value() : 0;
	list->blockSignals(true);
	list->clear();
	for (int i = 0; i < files.size(); i++) {
		auto *item = new QListWidgetItem(QFileInfo(files[i]).fileName(), list);
		item->setToolTip(files[i]);
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(i >= enabled.size() || enabled[i] ? Qt::Checked : Qt::Unchecked);
		item->setData(PathRole, files[i]);
		item->setData(CurrentRole, i == curIndex);
		OBSDataAutoRelease e = edits ? obs_data_get_obj(edits, files[i].toUtf8().constData()) : nullptr;
		item->setData(InRole, (qlonglong)(e ? obs_data_get_int(e, "in") : 0));
		item->setData(OutRole, (qlonglong)(e ? obs_data_get_int(e, "out") : 0));
	}
	if (keepRow >= 0 && keepRow < list->count())
		list->setCurrentRow(keepRow);
	if (list->verticalScrollBar())
		list->verticalScrollBar()->setValue(keepScroll);
	list->blockSignals(false);

	int on = 0;
	for (int i = 0; i < files.size(); i++)
		on += (i >= enabled.size() || enabled[i]) ? 1 : 0;
	countLabel->setText(files.isEmpty()      ? QString()
			    : on == files.size() ? QString::number(files.size())
						 : QString("%1 / %2").arg(on).arg(files.size()));
	list->setVisible(!files.isEmpty());
	emptyLabel->setVisible(files.isEmpty());
	updateButtons();
}

void ReelFlowDock::refreshTrims()
{
	auto src = currentSource();
	OBSDataAutoRelease s = src ? obs_source_get_settings(src) : nullptr;
	OBSDataAutoRelease edits = s ? obs_data_get_obj(s, "clip_edits") : nullptr;
	list->blockSignals(true);
	for (int i = 0; i < list->count() && i < files.size(); i++) {
		OBSDataAutoRelease e = edits ? obs_data_get_obj(edits, files[i].toUtf8().constData()) : nullptr;
		QListWidgetItem *item = list->item(i);
		item->setData(InRole, (qlonglong)(e ? obs_data_get_int(e, "in") : 0));
		item->setData(OutRole, (qlonglong)(e ? obs_data_get_int(e, "out") : 0));
	}
	list->blockSignals(false);
}

void ReelFlowDock::updateButtons()
{
	int row = list->currentRow();
	bool editable = false;
	int entryIdx = -1;
	QStringList entries;
	if (row >= 0 && row < files.size()) {
		entries = readEntries();
		entryIdx = entries.indexOf(files[row]);
		editable = entryIdx >= 0;
	}
	removeBtn->setEnabled(editable);
	upBtn->setEnabled(editable && entryIdx > 0);
	downBtn->setEnabled(editable && entryIdx < entries.size() - 1);
	editBtn->setEnabled(!files.isEmpty());
	if (row >= 0 && !editable)
		removeBtn->setToolTip("This clip comes from a folder. Remove the folder in the source's Properties.");
	else
		removeBtn->setToolTip("Remove from the playlist");
	list->setVisible(!files.isEmpty());
	emptyLabel->setVisible(files.isEmpty());
}

/* Playlist entries as stored in the source settings (may include folders). */
QStringList ReelFlowDock::readEntries()
{
	QStringList entries;
	auto src = currentSource();
	if (!src)
		return entries;
	OBSDataAutoRelease s = obs_source_get_settings(src);
	OBSDataArrayAutoRelease arr = obs_data_get_array(s, "playlist");
	size_t n = obs_data_array_count(arr);
	for (size_t i = 0; i < n; i++) {
		OBSDataAutoRelease item = obs_data_array_item(arr, i);
		entries << QString::fromUtf8(obs_data_get_string(item, "value"));
	}
	return entries;
}

void ReelFlowDock::writeEntries(const QStringList &entries)
{
	auto src = currentSource();
	if (!src)
		return;
	OBSDataArrayAutoRelease arr = obs_data_array_create();
	for (const QString &e : entries) {
		OBSDataAutoRelease item = obs_data_create();
		obs_data_set_string(item, "value", e.toUtf8().constData());
		obs_data_set_bool(item, "selected", false);
		obs_data_set_bool(item, "hidden", false);
		obs_data_array_push_back(arr, item);
	}
	OBSDataAutoRelease s = obs_data_create();
	obs_data_set_array(s, "playlist", arr);
	obs_source_update(src, s);
}

void ReelFlowDock::writeSetting(const char *key, long long value, bool isBool)
{
	auto src = currentSource();
	if (!src)
		return;
	OBSDataAutoRelease s = obs_data_create();
	if (isBool)
		obs_data_set_bool(s, key, value != 0);
	else
		obs_data_set_int(s, key, value);
	obs_source_update(src, s);
}

void ReelFlowDock::addFiles(const QStringList &paths)
{
	if (paths.isEmpty())
		return;
	if (!currentSource()) {
		QMessageBox::information(this, "ReelFlow", "Add a \"ReelFlow (Playlist)\" source to a scene first.");
		return;
	}
	QStringList entries = readEntries();
	for (const QString &p : paths)
		entries << QDir::fromNativeSeparators(p);
	writeEntries(entries);
}

void ReelFlowDock::removeSelected()
{
	int row = list->currentRow();
	if (row < 0 || row >= files.size())
		return;
	QStringList entries = readEntries();
	int idx = entries.indexOf(files[row]);
	if (idx < 0)
		return;
	entries.removeAt(idx);
	writeEntries(entries);
}

void ReelFlowDock::moveSelected(int delta)
{
	int row = list->currentRow();
	if (row < 0 || row >= files.size())
		return;
	QStringList entries = readEntries();
	int idx = entries.indexOf(files[row]);
	int to = idx + delta;
	if (idx < 0 || to < 0 || to >= entries.size())
		return;
	entries.swapItemsAt(idx, to);
	selectAfterUpdate = files[row];
	writeEntries(entries);
}

/* Tick state of each clip: clip_edits[path].enabled (default: ticked). */
QList<bool> ReelFlowDock::readEnabled(const QStringList &paths)
{
	QList<bool> out;
	auto src = currentSource();
	OBSDataAutoRelease s = src ? obs_source_get_settings(src) : nullptr;
	OBSDataAutoRelease edits = s ? obs_data_get_obj(s, "clip_edits") : nullptr;
	for (const QString &p : paths) {
		OBSDataAutoRelease e = edits ? obs_data_get_obj(edits, p.toUtf8().constData()) : nullptr;
		out << (!e || !obs_data_has_user_value(e, "enabled") || obs_data_get_bool(e, "enabled"));
	}
	return out;
}

void ReelFlowDock::setEnabled(const QString &path, bool on)
{
	auto src = currentSource();
	if (!src)
		return;
	QByteArray key = path.toUtf8();
	OBSDataAutoRelease s = obs_source_get_settings(src);
	OBSDataAutoRelease old = obs_data_get_obj(s, "clip_edits");
	OBSDataAutoRelease edits = obs_data_create();
	if (old)
		obs_data_apply(edits, old);
	OBSDataAutoRelease oldEntry = old ? obs_data_get_obj(old, key.constData()) : nullptr;
	OBSDataAutoRelease entry = obs_data_create();
	if (oldEntry)
		obs_data_apply(entry, oldEntry);
	obs_data_set_bool(entry, "enabled", on);
	obs_data_set_obj(edits, key.constData(), entry);

	OBSDataAutoRelease upd = obs_data_create();
	obs_data_set_obj(upd, "clip_edits", edits);
	obs_source_update(src, upd);
}

void ReelFlowDock::openEditor(int row)
{
	if (row < 0 || row >= files.size()) {
		QMessageBox::information(this, "ReelFlow", "Add a clip to the playlist first.");
		return;
	}
	if (!editor)
		editor = new ReelFlowEditor(window());
	editor->editClip(sourceCombo->currentText(), files[row]);
}

void ReelFlowDock::selectIndex(int index)
{
	auto src = currentSource();
	if (!src)
		return;
	enum obs_media_state state = obs_source_media_get_state(src);
	calldata_t cd;
	calldata_init(&cd);
	calldata_set_int(&cd, "index", index);
	proc_handler_call(obs_source_get_proc_handler(src), "select_index", &cd);
	calldata_free(&cd);
	if (state == OBS_MEDIA_STATE_PAUSED)
		obs_source_media_play_pause(src, false);
}

/* Prev/Next: the nearest ticked clip before/after the one playing. */
void ReelFlowDock::step(int delta)
{
	int from = curIndex >= 0 ? curIndex : list->currentRow();
	if (from < 0)
		from = delta > 0 ? -1 : (int)files.size();
	for (int i = from + delta; i >= 0 && i < files.size(); i += delta) {
		if (i >= enabled.size() || enabled[i]) {
			selectIndex(i);
			list->setCurrentRow(i);
			return;
		}
	}
}

/* Play: resume if paused; otherwise start from the selected clip (if it is
 * ticked and not already the one playing), else from the first ticked one. */
void ReelFlowDock::play()
{
	auto src = currentSource();
	if (!src)
		return;
	enum obs_media_state state = obs_source_media_get_state(src);
	int row = list->currentRow();
	bool rowOk = row >= 0 && row < files.size() && (row >= enabled.size() || enabled[row]);

	if (rowOk && row != curIndex) {
		selectIndex(row);
		return;
	}
	if (state == OBS_MEDIA_STATE_ENDED)
		obs_source_media_restart(src);
	else
		obs_source_media_play_pause(src, false);
}

/* ------------------------------------------------------------------------- */

static ReelFlowDock *dock_widget = nullptr;

static void on_frontend_event(enum obs_frontend_event event, void *)
{
	/* Stop polling before OBS starts tearing sources down. */
	if (event == OBS_FRONTEND_EVENT_EXIT || event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN) {
		if (dock_widget)
			dock_widget->shutdown();
		RfMediaCache::shutdown();
	}
}

extern "C" void reelflow_dock_load(void)
{
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	dock_widget = new ReelFlowDock(main);
	if (!obs_frontend_add_dock_by_id(DOCK_ID, obs_module_text("ReelFlow.Dock"), dock_widget)) {
		delete dock_widget;
		dock_widget = nullptr;
		return;
	}
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
}

extern "C" void reelflow_dock_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend_event, nullptr);
	RfMediaCache::shutdown();
	dock_widget = nullptr; /* owned and deleted by the OBS main window */
}
