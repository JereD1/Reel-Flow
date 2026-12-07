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

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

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

private:
	QComboBox *sourceCombo;
	QLabel *nowPlaying;
	QSlider *seek;
	QLabel *timeLabel;
	QPushButton *playBtn;
	QPushButton *pauseBtn;
	QListWidget *list;
	QPushButton *removeBtn;
	QPushButton *upBtn;
	QPushButton *downBtn;
	QSpinBox *fadeSpin;
	QCheckBox *loopCheck;
	QPushButton *editBtn;
	ReelFlowEditor *editor = nullptr;
	QTimer timer;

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
};

ReelFlowDock::ReelFlowDock(QWidget *parent) : QWidget(parent)
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);

	/* Which ReelFlow source to control */
	sourceCombo = new QComboBox(this);
	sourceCombo->setPlaceholderText("Add a \"ReelFlow (Playlist)\" source first");
	root->addWidget(sourceCombo);

	/* Now playing + progress */
	nowPlaying = new QLabel("Nothing playing", this);
	nowPlaying->setWordWrap(true);
	QFont bold = nowPlaying->font();
	bold.setBold(true);
	nowPlaying->setFont(bold);
	root->addWidget(nowPlaying);

	auto *seekRow = new QHBoxLayout();
	seek = new QSlider(Qt::Horizontal, this);
	timeLabel = new QLabel("0:00 / 0:00", this);
	seekRow->addWidget(seek, 1);
	seekRow->addWidget(timeLabel);
	root->addLayout(seekRow);

	/* Transport */
	auto *transport = new QHBoxLayout();
	playBtn = new QPushButton("Play", this);
	playBtn->setToolTip("Play from the selected clip (or resume)");
	pauseBtn = new QPushButton("Pause", this);
	auto *stopBtn = new QPushButton("Stop", this);
	for (QPushButton *b : {playBtn, pauseBtn, stopBtn})
		transport->addWidget(b);
	root->addLayout(transport);

	/* Playlist */
	list = new QListWidget(this);
	list->setToolTip("Tick the clips to play; unticked clips are skipped.\nDouble-click a clip to edit it.");
	root->addWidget(list, 1);

	auto *editRow = new QHBoxLayout();
	auto *addFilesBtn = new QPushButton("Add clips", this);
	auto *addFolderBtn = new QPushButton("Add folder", this);
	removeBtn = new QPushButton("Remove", this);
	upBtn = new QPushButton("Up", this);
	downBtn = new QPushButton("Down", this);
	for (QPushButton *b : {addFilesBtn, addFolderBtn, removeBtn, upBtn, downBtn})
		editRow->addWidget(b);
	root->addLayout(editRow);

	editBtn = new QPushButton("Edit clip...", this);
	editBtn->setToolTip("Open the timeline editor for the selected clip (or the one playing)");
	root->addWidget(editBtn);

	/* Blend + loop */
	auto *fadeRow = new QHBoxLayout();
	fadeRow->addWidget(new QLabel("Blend into next:", this));
	fadeSpin = new QSpinBox(this);
	fadeSpin->setRange(0, 10000);
	fadeSpin->setSingleStep(100);
	fadeSpin->setSuffix(" ms");
	fadeSpin->setToolTip("0 = hard cut");
	fadeRow->addWidget(fadeSpin, 1);
	loopCheck = new QCheckBox("Loop", this);
	fadeRow->addWidget(loopCheck);
	root->addLayout(fadeRow);

	/* --- Wiring --- */
	connect(sourceCombo, &QComboBox::currentIndexChanged, this, [this](int) {
		files.clear();
		curIndex = -1;
		list->clear();
		loadSettings();
		poll();
	});

	connect(stopBtn, &QPushButton::clicked, this, [this]() {
		if (auto src = currentSource())
			obs_source_media_stop(src);
	});
	connect(playBtn, &QPushButton::clicked, this, [this]() { play(); });
	connect(pauseBtn, &QPushButton::clicked, this, [this]() {
		if (auto src = currentSource())
			obs_source_media_play_pause(src, true);
	});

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

	connect(addFilesBtn, &QPushButton::clicked, this, [this]() {
		QString filter = "Media Files (" + media_name_filters.join(' ') + ");;All Files (*.*)";
		QStringList paths = QFileDialog::getOpenFileNames(this, "Add clips", QString(), filter);
		addFiles(paths);
	});
	connect(addFolderBtn, &QPushButton::clicked, this, [this]() {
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
		openEditor(row >= 0 && row < files.size() ? row : curIndex);
	});
	connect(removeBtn, &QPushButton::clicked, this, [this]() { removeSelected(); });
	connect(upBtn, &QPushButton::clicked, this, [this]() { moveSelected(-1); });
	connect(downBtn, &QPushButton::clicked, this, [this]() { moveSelected(1); });

	connect(fadeSpin, &QSpinBox::valueChanged, this, [this](int v) {
		if (!loadingSettings)
			writeSetting("fade_ms", v, false);
	});
	connect(loopCheck, &QCheckBox::toggled, this, [this](bool on) {
		if (!loadingSettings)
			writeSetting("loop", on, true);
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
		nowPlaying->setText("Nothing playing");
		timeLabel->setText("0:00 / 0:00");
		seek->setRange(0, 0);
		pauseBtn->setEnabled(false);
		playBtn->setEnabled(false);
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
	}

	if (curIndex >= 0 && curIndex < files.size())
		nowPlaying->setText(QFileInfo(files[curIndex]).fileName());
	else
		nowPlaying->setText(files.isEmpty() ? "Playlist is empty: add clips below" : "Stopped");

	/* Time and transport state */
	int64_t duration = obs_source_media_get_duration(src);
	int64_t time = obs_source_media_get_time(src);
	timeLabel->setText(format_ms(time) + " / " + format_ms(duration));
	if (!seeking) {
		seek->blockSignals(true);
		seek->setRange(0, (int)qMax<int64_t>(duration, 0));
		seek->setValue((int)time);
		seek->blockSignals(false);
	}

	enum obs_media_state state = obs_source_media_get_state(src);
	pauseBtn->setEnabled(state == OBS_MEDIA_STATE_PLAYING);
	playBtn->setEnabled(!files.isEmpty());

	/* Pick up changes made in the source's Properties window */
	if (tickCount % 5 == 0 && !fadeSpin->hasFocus())
		loadSettings();
}

void ReelFlowDock::rebuildList()
{
	int keepRow = list->currentRow();
	list->blockSignals(true);
	list->clear();
	for (int i = 0; i < files.size(); i++) {
		QString name = QFileInfo(files[i]).fileName();
		auto *item = new QListWidgetItem((i == curIndex ? "▶  " : "     ") + name, list);
		item->setToolTip(files[i]);
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(i >= enabled.size() || enabled[i] ? Qt::Checked : Qt::Unchecked);
		if (i < enabled.size() && !enabled[i])
			item->setForeground(palette().color(QPalette::Disabled, QPalette::Text));
		if (i == curIndex) {
			QFont font = item->font();
			font.setBold(true);
			item->setFont(font);
		}
	}
	if (keepRow >= 0 && keepRow < list->count())
		list->setCurrentRow(keepRow);
	list->blockSignals(false);
	updateButtons();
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
	if (row >= 0 && !editable)
		removeBtn->setToolTip("This clip comes from a folder. Remove the folder in the source's Properties.");
	else
		removeBtn->setToolTip(QString());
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
		calldata_t cd;
		calldata_init(&cd);
		calldata_set_int(&cd, "index", row);
		proc_handler_call(obs_source_get_proc_handler(src), "select_index", &cd);
		calldata_free(&cd);
		if (state == OBS_MEDIA_STATE_PAUSED)
			obs_source_media_play_pause(src, false);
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
	dock_widget = nullptr; /* owned and deleted by the OBS main window */
}
