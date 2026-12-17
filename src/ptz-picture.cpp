/* Pan Tilt Zoom Controls - camera picture settings (exposure, colour, image)
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QTimer>
#include <QVBoxLayout>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <qt-wrappers.hpp>
#include "ptz-device.hpp"
#include "ptz-picture.hpp"

QString PTZPictureControl::valueText(int value) const
{
	for (const auto &o : options)
		if (o.first == value)
			return o.second;
	if (!options.isEmpty())
		return QString("0x%1").arg(value, 2, 16, QChar('0'));
	return QString::number(value);
}

bool PTZPictureControl::allows(int value) const
{
	if (!options.isEmpty()) {
		for (const auto &o : options)
			if (o.first == value)
				return true;
		return false;
	}
	if (value < min || value > max)
		return false;
	return (value - min) % std::max(step, 1) == 0;
}

std::optional<double> PTZPictureControl::number(int value) const
{
	auto it = numbers.constFind(value);
	if (it == numbers.cend())
		return std::nullopt;
	return *it;
}

QString PTZPictureControl::role(int value) const
{
	return roles.value(value);
}

std::optional<int> PTZPictureControl::valueForRole(const QString &r) const
{
	for (auto it = roles.cbegin(); it != roles.cend(); ++it)
		if (it.value() == r)
			return it.key();
	return std::nullopt;
}

bool ptz_picture_control_active(const QList<PTZPictureControl> &controls, const PTZPictureControl &c,
				const QVariantMap &values)
{
	if (c.dependsOn.isEmpty())
		return true;
	if (!values.contains(c.dependsOn))
		return true; /* Mode unknown: assume it applies */
	if (!c.dependsValues.contains(values[c.dependsOn].toInt()))
		return false;
	/* The mode control may itself depend on another one */
	for (const auto &parent : controls)
		if (parent.key == c.dependsOn)
			return ptz_picture_control_active(controls, parent, values);
	return true;
}

QString ptz_picture_to_json(const QVariantMap &picture)
{
	if (picture.isEmpty())
		return QString();
	return QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(picture)).toJson(QJsonDocument::Compact));
}

QVariantMap ptz_picture_from_json(const QString &json)
{
	if (json.isEmpty())
		return {};
	QVariantMap map = QJsonDocument::fromJson(json.toUtf8()).object().toVariantMap();
	/* JSON numbers come back as doubles; keep them as ints */
	for (auto it = map.begin(); it != map.end(); ++it)
		it.value() = it.value().toInt();
	return map;
}

QList<PTZPictureDrift> ptz_picture_compare(const QList<PTZPictureControl> &controls, const QVariantMap &expected,
					   const QVariantMap &actual)
{
	QList<PTZPictureDrift> drift;
	for (const auto &c : controls) {
		if (!c.readable || !expected.contains(c.key) || !actual.contains(c.key))
			continue;
		if (!ptz_picture_control_active(controls, c, expected))
			continue;
		int want = expected[c.key].toInt();
		int have = actual[c.key].toInt();
		if (want != have)
			drift.append({c.key, c.label, c.valueText(want), c.valueText(have)});
	}
	return drift;
}

/*
 * Dialog
 */
static QMap<PTZDevice *, QPointer<PTZPictureDialog>> open_dialogs;

void PTZPictureDialog::showForDevice(PTZDevice *ptz, QWidget *parent)
{
	if (!ptz)
		return;
	auto dlg = open_dialogs.value(ptz);
	if (!dlg) {
		dlg = new PTZPictureDialog(ptz, parent);
		dlg->setAttribute(Qt::WA_DeleteOnClose);
		open_dialogs[ptz] = dlg;
	}
	dlg->show();
	dlg->raise();
	dlg->activateWindow();
}

PTZPictureDialog::PTZPictureDialog(PTZDevice *ptz_, QWidget *parent) : QDialog(parent), ptz(ptz_)
{
	setWindowTitle(QString(obs_module_text("PTZ.Picture.Title")).arg(ptz->objectName()));
	resize(460, 640);

	auto layout = new QVBoxLayout(this);
	auto scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	auto inner = new QWidget(scroll);
	auto innerLayout = new QVBoxLayout(inner);
	scroll->setWidget(inner);
	layout->addWidget(scroll, 1);

	if (ptz->pictureControls().isEmpty()) {
		innerLayout->addWidget(new QLabel(obs_module_text("PTZ.Picture.NotSupported"), inner));
	} else {
		QMap<QString, QFormLayout *> groups;
		for (const auto &c : ptz->pictureControls()) {
			if (!groups.contains(c.group)) {
				auto box = new QGroupBox(c.group, inner);
				auto form = new QFormLayout(box);
				innerLayout->addWidget(box);
				groups[c.group] = form;
			}
		}
		innerLayout->addStretch(1);
		for (const auto &c : ptz->pictureControls()) {
			QFormLayout *form = groups[c.group];
			auto label = new QLabel(c.label, this);
			labels[c.key] = label;
			if (!c.options.isEmpty()) {
				auto combo = new QComboBox(this);
				for (const auto &o : c.options)
					combo->addItem(o.second, o.first);
				combo->setCurrentIndex(-1);
				QString key = c.key;
				connect(combo, &QComboBox::activated, this, [this, combo, key](int) {
					onEditorChanged(key, combo->currentData().toInt());
				});
				editors[c.key] = combo;
				form->addRow(label, combo);
			} else {
				auto row = new QWidget(this);
				auto h = new QHBoxLayout(row);
				h->setContentsMargins(0, 0, 0, 0);
				auto slider = new QSlider(Qt::Horizontal, row);
				slider->setRange(c.min, c.max);
				slider->setSingleStep(c.step);
				slider->setPageStep(std::max(c.step, (c.max - c.min) / 10));
				auto value = new QLabel("–", row);
				value->setMinimumWidth(40);
				h->addWidget(slider, 1);
				h->addWidget(value);
				QString key = c.key;
				PTZPictureControl ctl = c;
				connect(slider, &QSlider::valueChanged, this,
					[value, ctl](int v) { value->setText(ctl.valueText(v)); });
				/* Send once the slider is let go, or on each key step, so
				 * dragging doesn't flood the camera with commands */
				connect(slider, &QSlider::sliderReleased, this,
					[this, slider, key]() { onEditorChanged(key, slider->value()); });
				connect(slider, &QSlider::actionTriggered, this, [this, slider, key](int action) {
					if (action != QAbstractSlider::SliderMove)
						QTimer::singleShot(0, this, [this, slider, key]() {
							onEditorChanged(key, slider->value());
						});
				});
				slider->setProperty("valueLabel", QVariant::fromValue((void *)value));
				editors[c.key] = slider;
				form->addRow(label, row);
			}
		}
	}

	statusLabel = new QLabel(this);
	statusLabel->setWordWrap(true);
	layout->addWidget(statusLabel);

	auto buttons = new QHBoxLayout();
	auto readBtn = new QPushButton(obs_module_text("PTZ.Picture.Read"), this);
	auto saveBtn = new QPushButton(obs_module_text("PTZ.Picture.SaveHall"), this);
	auto restoreBtn = new QPushButton(obs_module_text("PTZ.Picture.RestoreHall"), this);
	auto checkBtn = new QPushButton(obs_module_text("PTZ.Picture.Check"), this);
	buttons->addWidget(readBtn);
	buttons->addWidget(checkBtn);
	buttons->addStretch(1);
	buttons->addWidget(saveBtn);
	buttons->addWidget(restoreBtn);
	layout->addLayout(buttons);
	auto close = new QDialogButtonBox(QDialogButtonBox::Close, this);
	connect(close, &QDialogButtonBox::rejected, this, &QDialog::close);
	layout->addWidget(close);

	connect(readBtn, &QPushButton::clicked, this, &PTZPictureDialog::readFromCamera);
	connect(saveBtn, &QPushButton::clicked, this, &PTZPictureDialog::saveHallProfile);
	connect(restoreBtn, &QPushButton::clicked, this, &PTZPictureDialog::restoreHallProfile);
	connect(checkBtn, &QPushButton::clicked, this, &PTZPictureDialog::checkDrift);
	connect(ptz, &PTZDevice::settingsChanged, this, &PTZPictureDialog::onSettingsChanged);
	connect(ptz, &QObject::destroyed, this, &QDialog::close);

	restoreBtn->setEnabled(!ptz->hallProfile().isEmpty());
	connect(saveBtn, &QPushButton::clicked, restoreBtn, [restoreBtn]() { restoreBtn->setEnabled(true); });

	refreshEditors();
	readFromCamera();
}

void PTZPictureDialog::onSettingsChanged(OBSData changed)
{
	for (auto item = obs_data_first(changed); item; obs_data_item_next(&item)) {
		if (QString(obs_data_item_get_name(item)).startsWith("pic_")) {
			obs_data_item_release(&item);
			refreshEditors();
			return;
		}
	}
}

void PTZPictureDialog::refreshEditors()
{
	if (!ptz)
		return;
	updating = true;
	for (const auto &c : ptz->pictureControls()) {
		/* A value the user picked and the camera has not confirmed
		 * yet stays shown, so the editor doesn't jump back to an older
		 * value while a newer one is on its way */
		auto v = ptz->pendingPictureValue(c.key);
		if (!v)
			v = ptz->pictureValue(c.key);
		QWidget *w = editors.value(c.key);
		if (!w || !v)
			continue;
		if (auto combo = qobject_cast<QComboBox *>(w)) {
			int i = combo->findData(*v);
			if (i < 0) {
				combo->addItem(c.valueText(*v), *v);
				i = combo->count() - 1;
			}
			combo->setCurrentIndex(i);
		} else if (auto slider = qobject_cast<QSlider *>(w)) {
			if (!slider->isSliderDown()) {
				slider->setValue(*v);
				auto label = static_cast<QLabel *>(slider->property("valueLabel").value<void *>());
				if (label)
					label->setText(c.valueText(*v));
			}
		}
	}
	updating = false;
	updateEnabled();
}

void PTZPictureDialog::updateEnabled()
{
	if (!ptz)
		return;
	auto controls = ptz->pictureControls();
	QVariantMap values = ptz->currentPicture();
	for (const auto &c : controls) {
		bool on = ptz_picture_control_active(controls, c, values);
		if (editors.contains(c.key))
			editors[c.key]->setEnabled(on);
		if (labels.contains(c.key))
			labels[c.key]->setEnabled(on);
	}
}

void PTZPictureDialog::onEditorChanged(const QString &key, int value)
{
	if (updating || !ptz)
		return;
	ptz->setPictureValue(key, value);
	updateEnabled();
}

void PTZPictureDialog::readFromCamera()
{
	if (!ptz)
		return;
	ptz->refreshPicture();
	statusLabel->setText(obs_module_text("PTZ.Picture.Reading"));
	QTimer::singleShot(2500, this, [this]() {
		if (statusLabel->text() == obs_module_text("PTZ.Picture.Reading"))
			statusLabel->setText("");
	});
}

void PTZPictureDialog::saveHallProfile()
{
	if (!ptz)
		return;
	QVariantMap pic = ptz->currentPicture();
	if (pic.isEmpty()) {
		statusLabel->setText(obs_module_text("PTZ.Picture.NothingToSave"));
		return;
	}
	ptz->setHallProfile(pic);
	obs_frontend_save(); /* writes the plugin config too */
	statusLabel->setText(QString(obs_module_text("PTZ.Picture.HallSaved")).arg(pic.size()));
}

void PTZPictureDialog::restoreHallProfile()
{
	if (!ptz || ptz->hallProfile().isEmpty())
		return;
	ptz->applyPicture(ptz->hallProfile());
	statusLabel->setText(obs_module_text("PTZ.Picture.HallRestored"));
	QTimer::singleShot(1500, this, [this]() {
		if (ptz)
			ptz->refreshPicture();
	});
}

void PTZPictureDialog::checkDrift()
{
	if (!ptz)
		return;
	ptz->refreshPicture();
	statusLabel->setText(obs_module_text("PTZ.Picture.Reading"));
	QTimer::singleShot(2500, this, [this]() {
		if (!ptz)
			return;
		QString source;
		QVariantMap expected = ptz->expectedPicture(&source);
		if (expected.isEmpty()) {
			statusLabel->setText(obs_module_text("PTZ.Picture.NoProfile"));
			return;
		}
		auto drift = ptz->pictureDrift();
		if (drift.isEmpty()) {
			statusLabel->setText(obs_module_text("PTZ.Picture.NoDrift"));
			return;
		}
		QStringList lines;
		for (const auto &d : drift)
			lines << QString("%1: %2 (%3 %4)")
					 .arg(d.label, d.actual, obs_module_text("PTZ.Picture.Expected"), d.expected);
		statusLabel->setText(QString(obs_module_text("PTZ.Picture.DriftFound")).arg(lines.join("\n")));
	});
}
