/* Pan Tilt Zoom Controls - obs-websocket vendor requests
 *
 * Lets a colour calibration app on the network list the cameras and
 * presets, and send back a finished LUT (and optionally the camera's
 * current picture settings as the profile) for a camera or one shot.
 *
 * Vendor name "obs-ptz". Requests:
 *   GetCameras                  -> {cameras: [...]}
 *   GetPicture {camera}         -> {picture, expected, drift}
 *   ApplyCalibration {camera, preset_id?, lut_name?, lut_cube?, lut_path?,
 *                     profile?: "hall" | "preset" | "none"} -> {lut_path}
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <qt-wrappers.hpp>
#include "obs-websocket-api.h"
#include "ptz-device.hpp"
#include "ptz-list-model.hpp"
#include "ptz.h"

static obs_websocket_vendor vendor = nullptr;

/* Requests arrive on obs-websocket's thread; devices live on the UI thread */
template<typename F> static void run_on_ui(F f)
{
	QMetaObject::invokeMethod(qApp, f, Qt::BlockingQueuedConnection);
}

static void set_error(obs_data_t *response, const char *msg)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", msg);
}

static obs_data_t *picture_to_data(const QVariantMap &pic)
{
	obs_data_t *d = obs_data_create();
	for (auto it = pic.cbegin(); it != pic.cend(); ++it)
		obs_data_set_int(d, QT_TO_UTF8(it.key()), it.value().toInt());
	return d;
}

static void get_cameras(obs_data_t *, obs_data_t *response, void *)
{
	run_on_ui([response]() {
		OBSDataArrayAutoRelease cams = obs_data_array_create();
		for (auto name : ptzDeviceList.getDeviceNames()) {
			PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
			if (!ptz)
				continue;
			OBSDataAutoRelease cam = obs_data_create();
			obs_data_set_string(cam, "name", QT_TO_UTF8(ptz->objectName()));
			obs_data_set_int(cam, "id", ptz->getId());
			obs_data_set_int(cam, "last_preset", ptz->lastRecalledPreset());
			obs_data_set_bool(cam, "has_picture", !ptz->pictureControls().isEmpty());
			obs_data_set_bool(cam, "has_hall_profile", !ptz->hallProfile().isEmpty());
			obs_data_set_string(cam, "default_lut", QT_TO_UTF8(ptz->lutDefaultPath()));
			OBSSourceAutoRelease filter = ptz->findLutFilter();
			obs_data_set_bool(cam, "lut_filter_found", filter != nullptr);
			OBSDataArrayAutoRelease presets = obs_data_array_create();
			auto model = ptz->presets();
			for (int row = 0; row < model->rowCount(); row++) {
				int id = model->getPresetId(model->index(row, 0));
				if (id < 0)
					continue;
				OBSDataAutoRelease p = obs_data_create();
				obs_data_set_int(p, "id", id);
				obs_data_set_string(p, "name", QT_TO_UTF8(ptz->presetName(id)));
				obs_data_set_string(p, "lut_path", QT_TO_UTF8(ptz->presetLut(id)));
				obs_data_set_bool(p, "remember_picture", ptz->presetRemembersPicture(id));
				obs_data_array_push_back(presets, p);
			}
			obs_data_set_array(cam, "presets", presets);
			obs_data_array_push_back(cams, cam);
		}
		obs_data_set_array(response, "cameras", cams);
		obs_data_set_bool(response, "ok", true);
	});
}

static void get_picture(obs_data_t *request, obs_data_t *response, void *)
{
	QString name = obs_data_get_string(request, "camera");
	run_on_ui([name, response]() {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!ptz) {
			set_error(response, "camera not found");
			return;
		}
		OBSDataAutoRelease current = picture_to_data(ptz->currentPicture());
		OBSDataAutoRelease expected = picture_to_data(ptz->expectedPicture());
		obs_data_set_obj(response, "picture", current);
		obs_data_set_obj(response, "expected", expected);
		OBSDataArrayAutoRelease drift = obs_data_array_create();
		for (const auto &d : ptz->pictureDrift()) {
			OBSDataAutoRelease item = obs_data_create();
			obs_data_set_string(item, "key", QT_TO_UTF8(d.key));
			obs_data_set_string(item, "label", QT_TO_UTF8(d.label));
			obs_data_set_string(item, "expected", QT_TO_UTF8(d.expected));
			obs_data_set_string(item, "actual", QT_TO_UTF8(d.actual));
			obs_data_array_push_back(drift, item);
		}
		obs_data_set_array(response, "drift", drift);
		obs_data_set_bool(response, "ok", true);
		/* Ask the camera again so the next read is fresh */
		ptz->refreshPicture();
	});
}

static QString safe_file_part(QString s)
{
	s.replace(QRegularExpression("[^A-Za-z0-9 _.-]"), "_");
	s = s.trimmed();
	while (s.startsWith('.'))
		s.remove(0, 1);
	return s.left(80);
}

static void apply_calibration(obs_data_t *request, obs_data_t *response, void *)
{
	QString name = obs_data_get_string(request, "camera");
	long long preset_id = obs_data_has_user_value(request, "preset_id") ? obs_data_get_int(request, "preset_id")
									  : -1;
	QString lut_name = obs_data_get_string(request, "lut_name");
	QString lut_cube = obs_data_get_string(request, "lut_cube");
	QString lut_path = obs_data_get_string(request, "lut_path");
	QString profile = obs_data_get_string(request, "profile");

	run_on_ui([=]() {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!ptz) {
			set_error(response, "camera not found");
			return;
		}
		if (preset_id >= 0 && ptz->presetName((size_t)preset_id).isEmpty()) {
			set_error(response, "preset not found");
			return;
		}
		QString path = lut_path;
		if (!lut_cube.isEmpty()) {
			if (!lut_cube.contains("LUT_3D_SIZE")) {
				set_error(response, "lut_cube is not a .cube 3D LUT");
				return;
			}
			char *dir = obs_module_config_path("luts");
			if (!dir) {
				set_error(response, "no config folder");
				return;
			}
			QDir().mkpath(dir);
			QString base = safe_file_part(lut_name.isEmpty() ? name : lut_name);
			if (base.isEmpty())
				base = "calibration";
			if (!base.endsWith(".cube", Qt::CaseInsensitive))
				base += ".cube";
			path = QDir(dir).filePath(base);
			bfree(dir);
			QFile f(path);
			if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				set_error(response, "could not write the LUT file");
				return;
			}
			f.write(lut_cube.toUtf8());
			f.close();
		}
		if (!path.isEmpty()) {
			if (!QFile::exists(path)) {
				set_error(response, "lut_path does not exist on the OBS computer");
				return;
			}
			if (preset_id >= 0)
				ptz->setPresetLut((int)preset_id, path);
			else
				ptz->setLutDefaultPath(path);
		}
		if (profile == "hall") {
			ptz->setHallProfile(ptz->currentPicture());
		} else if (profile == "preset" && preset_id >= 0) {
			ptz->setPresetRemembersPicture((int)preset_id, true);
		}
		obs_frontend_save();
		obs_data_set_string(response, "lut_path", QT_TO_UTF8(path));
		obs_data_set_bool(response, "ok", true);
		blog(LOG_INFO, "[obs-ptz] calibration applied to %s%s", QT_TO_UTF8(name),
		     preset_id >= 0 ? QT_TO_UTF8(QString(" preset %1").arg(preset_id)) : "");
	});
}

extern "C" void ptz_websocket_register(void)
{
	vendor = obs_websocket_register_vendor("obs-ptz");
	if (!vendor) {
		blog(LOG_INFO, "[obs-ptz] obs-websocket not available; calibration push-back disabled");
		return;
	}
	obs_websocket_vendor_register_request(vendor, "GetCameras", get_cameras, nullptr);
	obs_websocket_vendor_register_request(vendor, "GetPicture", get_picture, nullptr);
	obs_websocket_vendor_register_request(vendor, "ApplyCalibration", apply_calibration, nullptr);
}
