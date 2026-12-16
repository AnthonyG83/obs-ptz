/* Pan Tilt Zoom Controls - obs-websocket vendor requests
 *
 * Lets a colour calibration app on the network list the cameras and
 * presets, and send back a finished LUT (and optionally the camera's
 * current picture settings as the profile) for a camera or one shot.
 *
 * Vendor name "obs-ptz". Requests:
 *   GetCameras                  -> {cameras: [...]}
 *   GetPicture {camera}         -> {picture, expected, drift,
 *                                   picture_complete, stale_keys}
 *   ApplyCalibration {camera, preset_id?, lut_name?, lut_cube?, lut_path?,
 *                     profile?: "hall" | "preset" | "none"}
 *                               -> {lut_path, picture_complete?, stale_keys?}
 *
 * Every reply has "ok" (bool) and, when false, "error" (text).
 *
 * GetPicture, and ApplyCalibration with a "hall" or "preset" profile, ask
 * the camera for its picture first and wait (up to about 3 s) for the
 * replies, so the values returned or saved are what the camera reports.
 * When the camera did not answer every inquiry in time, the request still
 * succeeds but "picture_complete" is false and "stale_keys" lists the
 * controls whose value may be old (the snapshot is saved anyway and a
 * warning is logged; the caller may retry).
 *
 * ApplyCalibration with lut_cube writes the LUT into the plugin's "luts"
 * config folder: as <lut_name>.cube when lut_name is given (replacing a
 * file of that name), otherwise under a new name
 * <camera>__p<preset_id|default>__<yyyyMMdd-HHmmss>.cube. The cube must
 * be a 3D LUT (LUT_3D_SIZE 2..256 with exactly N^3 rows of 3 numbers) of
 * at most 64 MB.
 *
 * Requests arrive on obs-websocket's thread and the devices live on the
 * UI thread. The work is queued to the UI thread and waited for with a
 * timeout, so a busy or closing UI gives an error instead of a deadlock.
 * The requests are unregistered when OBS exits.
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSemaphore>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <qt-wrappers.hpp>
#include "obs-websocket-api.h"
#include "ptz-device.hpp"
#include "ptz-list-model.hpp"
#include "ptz.h"

static obs_websocket_vendor vendor = nullptr;
static bool requests_registered = false; /* UI thread only */
static const char *const request_names[] = {"GetCameras", "GetPicture", "ApplyCalibration"};

/* Set when OBS starts to close; requests then fail straight away */
static std::atomic<bool> shutting_down{false};
/* Requests currently inside this file, so unload can wait for them */
static std::atomic<int> requests_running{0};

static const int UI_TIMEOUT_MS = 5000;
static const int REFRESH_TIMEOUT_MS = 3000;
static const size_t LUT_MAX_BYTES = 64 * 1024 * 1024;

namespace {

struct RequestGuard {
	RequestGuard() { requests_running++; }
	~RequestGuard() { requests_running--; }
};

enum class UiResult { Ok, TimedOut, ShuttingDown };

/* Waiting state for a picture refresh, shared with the UI thread */
struct RefreshWait {
	std::mutex lock;
	std::condition_variable cv;
	bool done = false;
	QStringList unanswered;       /* set with done */
	QMetaObject::Connection conn; /* UI thread only */
};

/* How a picture refresh ended */
struct RefreshOutcome {
	/* Every inquiry was answered before the refresh ended */
	bool complete = true;
	/* Controls whose value may be old. Empty with complete false when
	 * the wait here ran out, so which ones is not known */
	QStringList unanswered;
};

} // namespace

static OBSData new_data()
{
	obs_data_t *d = obs_data_create();
	OBSData ref(d);
	obs_data_release(d);
	return ref;
}

/*
 * Run f on the UI thread and wait for it, at most UI_TIMEOUT_MS. f must
 * only write to data it owns a reference to (an OBSData captured by
 * value), never to the caller's response: after a timeout the caller has
 * returned and f may still run.
 */
template<typename F> static UiResult run_on_ui(F f)
{
	if (shutting_down || !qApp)
		return UiResult::ShuttingDown;
	auto done = std::make_shared<QSemaphore>(0);
	auto abandoned = std::make_shared<std::atomic<bool>>(false);
	bool queued = QMetaObject::invokeMethod(
		qApp,
		[f, done, abandoned]() mutable {
			if (!*abandoned && !shutting_down)
				f();
			done->release();
		},
		Qt::QueuedConnection);
	if (!queued)
		return UiResult::ShuttingDown;
	for (int waited = 0; waited < UI_TIMEOUT_MS; waited += 100) {
		if (done->tryAcquire(1, 100))
			return UiResult::Ok;
		if (shutting_down) {
			*abandoned = true;
			return UiResult::ShuttingDown;
		}
	}
	*abandoned = true;
	return UiResult::TimedOut;
}

static void set_error(obs_data_t *response, const char *msg)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", msg);
}

/* Copy the result built on the UI thread into the response */
static void finish(obs_data_t *response, obs_data_t *out, UiResult r)
{
	if (r == UiResult::Ok)
		obs_data_apply(response, out);
	else if (r == UiResult::TimedOut)
		set_error(response, "OBS did not answer in time");
	else
		set_error(response, "OBS is shutting down");
}

static obs_data_t *picture_to_data(const QVariantMap &pic)
{
	obs_data_t *d = obs_data_create();
	for (auto it = pic.cbegin(); it != pic.cend(); ++it)
		obs_data_set_int(d, QT_TO_UTF8(it.key()), it.value().toInt());
	return d;
}

/*
 * Ask the camera for its picture settings and wait, on this (websocket)
 * thread, until it has answered or the device's refresh timed out. An
 * unknown camera or one without picture controls returns at once; the
 * caller reports that.
 */
static UiResult refresh_picture_and_wait(const QString &name, RefreshOutcome *outcome = nullptr)
{
	auto wait = std::make_shared<RefreshWait>();
	UiResult r = run_on_ui([name, wait]() {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!ptz || ptz->pictureControls().isEmpty()) {
			std::lock_guard<std::mutex> l(wait->lock);
			wait->done = true;
			return;
		}
		quint64 start = ptz->pictureEpoch();
		wait->conn =
			QObject::connect(ptz, &PTZDevice::pictureRefreshed, ptz, [wait, start, ptz](quint64 epoch) {
				if (epoch <= start)
					return;
				QStringList unanswered = ptz->pictureUnanswered();
				std::lock_guard<std::mutex> l(wait->lock);
				if (wait->done)
					return;
				wait->unanswered = unanswered;
				wait->done = true;
				wait->cv.notify_all();
			});
		ptz->refreshPicture();
	});
	if (r == UiResult::Ok) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(REFRESH_TIMEOUT_MS);
		std::unique_lock<std::mutex> l(wait->lock);
		while (!wait->done && !shutting_down && std::chrono::steady_clock::now() < deadline)
			wait->cv.wait_for(l, std::chrono::milliseconds(100));
		if (outcome) {
			outcome->complete = wait->done && wait->unanswered.isEmpty();
			outcome->unanswered = wait->done ? wait->unanswered : QStringList();
		}
	}
	/* Drop the connection on the UI thread, after the lambda above has
	 * run even if it ran late. No need to wait for it */
	if (!shutting_down && qApp)
		QMetaObject::invokeMethod(qApp, [wait]() { QObject::disconnect(wait->conn); }, Qt::QueuedConnection);
	if (shutting_down)
		return UiResult::ShuttingDown;
	/* A refresh that timed out still answers with what is known */
	return r;
}

/* UI thread. Adds picture_complete and stale_keys to a reply */
static void set_refresh_outcome(obs_data_t *out, PTZDevice *ptz, const RefreshOutcome &outcome)
{
	QStringList stale = outcome.unanswered;
	if (!outcome.complete && stale.isEmpty()) {
		/* The wait ran out: any value might be old */
		for (const auto &c : ptz->pictureControls())
			if (c.readable)
				stale << c.key;
	}
	obs_data_set_bool(out, "picture_complete", outcome.complete);
	OBSDataArrayAutoRelease keys = obs_data_array_create();
	for (const auto &key : stale) {
		OBSDataAutoRelease item = obs_data_create();
		obs_data_set_string(item, "key", QT_TO_UTF8(key));
		obs_data_array_push_back(keys, item);
	}
	obs_data_set_array(out, "stale_keys", keys);
}

static void get_cameras(obs_data_t *, obs_data_t *response, void *)
{
	RequestGuard guard;
	OBSData out = new_data();
	UiResult r = run_on_ui([out]() {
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
		obs_data_set_array(out, "cameras", cams);
		obs_data_set_bool(out, "ok", true);
	});
	finish(response, out, r);
}

static void get_picture(obs_data_t *request, obs_data_t *response, void *)
{
	RequestGuard guard;
	QString name = obs_data_get_string(request, "camera");
	OBSData out = new_data();
	/* Read the camera first, so the reply is what it has now */
	RefreshOutcome outcome;
	UiResult r = refresh_picture_and_wait(name, &outcome);
	if (r == UiResult::Ok) {
		r = run_on_ui([name, out, outcome]() {
			PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
			if (!ptz) {
				set_error(out, "camera not found");
				return;
			}
			set_refresh_outcome(out, ptz, outcome);
			OBSDataAutoRelease current = picture_to_data(ptz->currentPicture());
			OBSDataAutoRelease expected = picture_to_data(ptz->expectedPicture());
			obs_data_set_obj(out, "picture", current);
			obs_data_set_obj(out, "expected", expected);
			OBSDataArrayAutoRelease drift = obs_data_array_create();
			for (const auto &d : ptz->pictureDrift()) {
				OBSDataAutoRelease item = obs_data_create();
				obs_data_set_string(item, "key", QT_TO_UTF8(d.key));
				obs_data_set_string(item, "label", QT_TO_UTF8(d.label));
				obs_data_set_string(item, "expected", QT_TO_UTF8(d.expected));
				obs_data_set_string(item, "actual", QT_TO_UTF8(d.actual));
				obs_data_array_push_back(drift, item);
			}
			obs_data_set_array(out, "drift", drift);
			obs_data_set_bool(out, "ok", true);
		});
	}
	finish(response, out, r);
}

static QString safe_file_part(QString s)
{
	s.replace(QRegularExpression("[^A-Za-z0-9 _.-]"), "_");
	s = s.trimmed();
	while (s.startsWith('.'))
		s.remove(0, 1);
	return s.left(80);
}

/* Checks the text is a usable 3D .cube LUT. Returns an error, or an empty
 * string when it is fine */
static QString validate_cube(const QByteArray &data)
{
	int size = -1;
	qint64 expected = 0;
	qint64 rows = 0;
	int line_no = 0;
	qsizetype pos = 0;
	while (pos < data.size()) {
		qsizetype end = data.indexOf('\n', pos);
		if (end < 0)
			end = data.size();
		QByteArray line = data.mid(pos, end - pos).trimmed();
		pos = end + 1;
		line_no++;
		if (line.isEmpty() || line.startsWith('#'))
			continue;
		QList<QByteArray> parts = line.simplified().split(' ');
		char c = line[0];
		if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
			if (size < 0)
				return QString("lut_cube line %1: data before LUT_3D_SIZE").arg(line_no);
			if (parts.size() != 3)
				return QString("lut_cube line %1: expected 3 numbers").arg(line_no);
			for (const auto &p : parts) {
				bool ok = false;
				double v = p.toDouble(&ok);
				if (!ok || !std::isfinite(v))
					return QString("lut_cube line %1: \"%2\" is not a number")
						.arg(line_no)
						.arg(QString::fromUtf8(p.left(32)));
			}
			if (++rows > expected)
				return QString("lut_cube has more than %1 data rows for LUT_3D_SIZE %2")
					.arg(expected)
					.arg(size);
			continue;
		}
		if (parts[0] == "LUT_3D_SIZE") {
			if (size >= 0)
				return QString("lut_cube line %1: LUT_3D_SIZE given twice").arg(line_no);
			bool ok = false;
			int n = parts.size() == 2 ? parts[1].toInt(&ok) : 0;
			if (!ok || n < 2 || n > 256)
				return QString("lut_cube line %1: LUT_3D_SIZE must be 2 to 256").arg(line_no);
			size = n;
			expected = (qint64)n * n * n;
		} else if (parts[0] == "LUT_1D_SIZE") {
			return "lut_cube is a 1D LUT; a 3D LUT is needed";
		}
		/* TITLE, DOMAIN_MIN, DOMAIN_MAX and other keywords are kept as
		 * they are for the LUT filter to read */
	}
	if (size < 0)
		return "lut_cube is not a .cube 3D LUT (no LUT_3D_SIZE)";
	if (rows != expected)
		return QString("lut_cube has %1 data rows; LUT_3D_SIZE %2 needs %3").arg(rows).arg(size).arg(expected);
	return QString();
}

/* Writes the LUT to a new file named after the camera, shot and time */
static QString write_unique_lut(const QString &dir, const QString &camera, long long preset_id, const QByteArray &cube)
{
	QString base = safe_file_part(camera);
	if (base.isEmpty())
		base = "calibration";
	QString shot = preset_id >= 0 ? QString("p%1").arg(preset_id) : QString("pdefault");
	QString stamp = QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
	QString stem = QString("%1__%2__%3").arg(base, shot, stamp);
	for (int n = 1; n < 100; n++) {
		QString file = n == 1 ? stem + ".cube" : QString("%1-%2.cube").arg(stem).arg(n);
		QString path = QDir(dir).filePath(file);
		QFile f(path);
		if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
			if (f.exists())
				continue;
			return QString();
		}
		bool ok = f.write(cube) == cube.size();
		f.close();
		if (!ok) {
			QFile::remove(path);
			return QString();
		}
		return path;
	}
	return QString();
}

static void apply_calibration(obs_data_t *request, obs_data_t *response, void *)
{
	RequestGuard guard;
	QString name = obs_data_get_string(request, "camera");
	long long preset_id = obs_data_has_user_value(request, "preset_id") ? obs_data_get_int(request, "preset_id")
									    : -1;
	QString lut_name = obs_data_get_string(request, "lut_name");
	const char *cube_str = obs_data_get_string(request, "lut_cube");
	size_t cube_len = cube_str ? strlen(cube_str) : 0;
	QString lut_path = obs_data_get_string(request, "lut_path");
	QString profile = obs_data_get_string(request, "profile");

	if (cube_len > LUT_MAX_BYTES) {
		set_error(response, "lut_cube is larger than 64 MB");
		return;
	}

	/* Check the camera and shot before writing anything */
	OBSData check = new_data();
	UiResult r = run_on_ui([name, preset_id, check]() {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!ptz) {
			set_error(check, "camera not found");
			return;
		}
		if (preset_id >= 0 && ptz->presetName((size_t)preset_id).isEmpty()) {
			set_error(check, "preset not found");
			return;
		}
		obs_data_set_bool(check, "ok", true);
	});
	if (r != UiResult::Ok || !obs_data_get_bool(check, "ok")) {
		finish(response, check, r);
		return;
	}

	/* Validate and write the LUT here, off the UI thread */
	QString path = lut_path;
	if (cube_len > 0) {
		QByteArray cube(cube_str, (qsizetype)cube_len);
		QString err = validate_cube(cube);
		if (!err.isEmpty()) {
			set_error(response, QT_TO_UTF8(err));
			return;
		}
		char *dir_c = obs_module_config_path("luts");
		if (!dir_c) {
			set_error(response, "no config folder");
			return;
		}
		QString dir = QString::fromUtf8(dir_c);
		bfree(dir_c);
		QDir().mkpath(dir);
		if (lut_name.isEmpty()) {
			path = write_unique_lut(dir, name, preset_id, cube);
		} else {
			QString base = safe_file_part(lut_name);
			if (base.isEmpty())
				base = "calibration";
			if (!base.endsWith(".cube", Qt::CaseInsensitive))
				base += ".cube";
			path = QDir(dir).filePath(base);
			QFile f(path);
			if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(cube) != cube.size())
				path.clear();
		}
		if (path.isEmpty()) {
			set_error(response, "could not write the LUT file");
			return;
		}
	}

	/* A profile snapshot must be what the camera has now */
	bool snapshot = profile == "hall" || (profile == "preset" && preset_id >= 0);
	RefreshOutcome outcome;
	if (snapshot) {
		r = refresh_picture_and_wait(name, &outcome);
		if (r != UiResult::Ok) {
			finish(response, nullptr, r);
			return;
		}
	}

	OBSData out = new_data();
	r = run_on_ui([name, preset_id, path, profile, snapshot, outcome, out]() {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!ptz) {
			set_error(out, "camera not found");
			return;
		}
		if (!path.isEmpty()) {
			if (!QFile::exists(path)) {
				set_error(out, "lut_path does not exist on the OBS computer");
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
		if (snapshot) {
			set_refresh_outcome(out, ptz, outcome);
			if (!outcome.complete)
				blog(LOG_WARNING,
				     "[obs-ptz] %s did not report every picture setting in time; "
				     "the saved profile may hold old values",
				     QT_TO_UTF8(name));
		}
		obs_frontend_save();
		obs_data_set_string(out, "lut_path", QT_TO_UTF8(path));
		obs_data_set_bool(out, "ok", true);
		blog(LOG_INFO, "[obs-ptz] calibration applied to %s%s", QT_TO_UTF8(name),
		     preset_id >= 0 ? QT_TO_UTF8(QString(" preset %1").arg(preset_id)) : "");
	});
	finish(response, out, r);
}

/* UI thread. Only safe while obs-websocket is loaded */
static void unregister_requests()
{
	if (!vendor || !requests_registered)
		return;
	for (auto request : request_names)
		obs_websocket_vendor_unregister_request(vendor, request);
	requests_registered = false;
	blog(LOG_INFO, "obs-websocket requests unregistered");
}

static void on_frontend_event(enum obs_frontend_event event, void *)
{
	if (event != OBS_FRONTEND_EVENT_EXIT)
		return;
	/* Every module is still loaded here, so obs-websocket can be told */
	shutting_down = true;
	unregister_requests();
}

/* The exit callback was added and not yet removed */
static bool frontend_callback_added = false;

extern "C" void ptz_websocket_register(void)
{
	shutting_down = false;
	vendor = obs_websocket_register_vendor("obs-ptz");
	if (!vendor) {
		blog(LOG_INFO, "[obs-ptz] obs-websocket not available; calibration push-back disabled");
		return;
	}
	obs_websocket_vendor_register_request(vendor, "GetCameras", get_cameras, nullptr);
	obs_websocket_vendor_register_request(vendor, "GetPicture", get_picture, nullptr);
	obs_websocket_vendor_register_request(vendor, "ApplyCalibration", apply_calibration, nullptr);
	requests_registered = true;
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
	frontend_callback_added = true;
}

extern "C" void ptz_websocket_unregister(void)
{
	shutting_down = true;
	/* Don't leave the callback behind this module's state. The frontend
	 * API belongs to OBS itself, so it is still there at unload */
	if (frontend_callback_added) {
		obs_frontend_remove_event_callback(on_frontend_event, nullptr);
		frontend_callback_added = false;
	}
	/* The requests are normally unregistered at OBS_FRONTEND_EVENT_EXIT.
	 * Modules unload one after another, so by now obs-websocket and its
	 * API may already be gone and calling it could crash. If the exit
	 * event never came, leave the requests registered: the handlers stay
	 * loaded (OBS does not unload plugin libraries) and answer with an
	 * error once shutting_down is set. */
	if (requests_registered)
		blog(LOG_WARNING, "obs-websocket requests still registered at unload; they now refuse");
	/* Let requests already running leave this code. They check
	 * shutting_down at least every 100 ms */
	for (int i = 0; i < 200 && requests_running > 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	if (requests_running > 0)
		blog(LOG_WARNING, "%d obs-websocket request(s) still running at unload", (int)requests_running);
}
