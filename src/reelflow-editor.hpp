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

#pragma once

#include <QDialog>
#include <QString>

class ReelFlowEditorPrivate;

/* The clip editor window: timeline with trim handles, zoom and slow-motion
 * markers, and a per-clip blend length. Edits are saved straight into the
 * ReelFlow source's settings under "clip_edits", keyed by clip path. */
class ReelFlowEditor : public QDialog {
public:
	explicit ReelFlowEditor(QWidget *parent);
	~ReelFlowEditor() override;

	/* Show the editor for one clip of a ReelFlow source. */
	void editClip(const QString &sourceName, const QString &path);

	/* Stop timers before OBS shuts down. */
	void shutdown();

protected:
	void changeEvent(QEvent *e) override;

private:
	ReelFlowEditorPrivate *d;
};
