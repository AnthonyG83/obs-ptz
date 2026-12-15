/* Pan Tilt Zoom Controls - camera picture settings (exposure, colour, image)
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */
#pragma once

#include <QDialog>
#include <QList>
#include <QMap>
#include <QPair>
#include <QPointer>
#include <QString>
#include <QVariantMap>
#include <obs.hpp>

class PTZDevice;
class QFormLayout;
class QLabel;
class QWidget;

/*
 * Description of one adjustable picture setting. Values are the camera's own
 * raw codes, so a saved profile can be sent back exactly as it was read.
 */
struct PTZPictureControl {
	QString key;
	QString label;
	QString group;
	int min = 0;
	int max = 0;
	int step = 1;
	/* When not empty the control is a choice list of (value, text) */
	QList<QPair<int, QString>> options;
	/* False when the camera can't report the value back (set only) */
	bool readable = true;
	/* The control only applies while another control (usually a mode)
	 * holds one of dependsValues; e.g. shutter speed only in manual
	 * exposure. Empty dependsOn means it always applies. */
	QString dependsOn;
	QList<int> dependsValues;

	QString valueText(int value) const;
};

/* True when control c applies under the mode values held in values */
bool ptz_picture_control_active(const QList<PTZPictureControl> &controls, const PTZPictureControl &c,
				const QVariantMap &values);
QString ptz_picture_to_json(const QVariantMap &picture);
QVariantMap ptz_picture_from_json(const QString &json);

/* Differences between what the camera reports and what it should be */
struct PTZPictureDrift {
	QString key;
	QString label;
	QString expected;
	QString actual;
};
QList<PTZPictureDrift> ptz_picture_compare(const QList<PTZPictureControl> &controls, const QVariantMap &expected,
					   const QVariantMap &actual);

/*
 * Dialog with the picture controls for one camera, plus buttons for the
 * hall profile and the drift check.
 */
class PTZPictureDialog : public QDialog {
	Q_OBJECT

	QPointer<PTZDevice> ptz;
	QMap<QString, QWidget *> editors;
	QMap<QString, QLabel *> labels;
	QLabel *statusLabel = nullptr;
	bool updating = false;

	void refreshEditors();
	void updateEnabled();

private slots:
	void onSettingsChanged(OBSData changed);
	void onEditorChanged(const QString &key, int value);
	void saveHallProfile();
	void restoreHallProfile();
	void checkDrift();
	void readFromCamera();

public:
	PTZPictureDialog(PTZDevice *ptz, QWidget *parent = nullptr);
	static void showForDevice(PTZDevice *ptz, QWidget *parent = nullptr);
};
