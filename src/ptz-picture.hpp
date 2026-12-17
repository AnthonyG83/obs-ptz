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
#include <optional>
#include <obs.hpp>

class PTZDevice;
class QFormLayout;
class QLabel;
class QWidget;

/* Unit of a control's numeric metadata (Phase 3, camera suggestions). Same
 * meaning as ptzcolor::ControlUnit in src/color/camera-advisor.hpp */
enum class PTZPictureUnit {
	None,
	Kelvin,         /* color_temp */
	FNumber,        /* iris; "Closed" has no number */
	ShutterSeconds, /* shutter: 1/60 -> 0.016667 */
	Decibel,        /* gain */
	Percent,        /* saturation */
	Hertz           /* flicker: 50 / 60; "Off" has no number */
};

/* Role names of mode options (PTZPictureControl::roles). Same spelling as
 * ptzcolor::kRole* so the advisor finds "manual" without knowing codes */
namespace PTZPictureRole {
inline constexpr const char *Auto = "auto";
inline constexpr const char *Manual = "manual";
inline constexpr const char *ShutterPriority = "shutter_priority";
inline constexpr const char *IrisPriority = "iris_priority";
inline constexpr const char *Bright = "bright";
inline constexpr const char *ColourTemp = "colortemp";
inline constexpr const char *OnePush = "onepush";
inline constexpr const char *Indoor = "indoor";
inline constexpr const char *Outdoor = "outdoor";
} // namespace PTZPictureRole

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

	/* Numeric metadata (Phase 3), so the advisor never parses labels.
	 * numbers: raw code -> number in `unit`, for option values AND range
	 * codes (e.g. gain code -> dB). Codes without a number (iris "Closed",
	 * flicker "Off") are simply absent. Filled by the driver (VISCA:
	 * ptz-visca-picture.cpp); empty for drivers that have none */
	PTZPictureUnit unit = PTZPictureUnit::None;
	QMap<int, double> numbers;
	/* Mode options: raw code -> PTZPictureRole name ("auto", "manual", ...) */
	QMap<int, QString> roles;

	QString valueText(int value) const;
	/* value is declared: one of options, or min <= value <= max on the step */
	bool allows(int value) const;
	std::optional<double> number(int value) const;
	QString role(int value) const; /* "" when none */
	/* The option with that role, or nullopt */
	std::optional<int> valueForRole(const QString &role) const;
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
