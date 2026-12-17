/* Pan Tilt Zoom Controls - PTZDevice base object
 *
 * Copyright 2020-2026 Grant Likely <grant.likely@secretlab.ca>
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <obs.hpp>
#include <algorithm>
#include "ptz-device.hpp"
#include "ptz-list-model.hpp"
#include "ptz-preset-model.hpp"
#include "ptz.h"
#include "protocol-helpers.hpp"

/**
 * Lambda factory macro for the PTZ proc_handler methods. This macro
 * simplifies the registration of PTZDevice methods as targets for
 * proc_handler calls.
 *
 * In this current implementation, the proc_handler can be called from
 * any thread, and the calldata method must decode the arguments and use
 * invokeMethod to call the real target. invokeMethod will check if it
 * was called from the object's thread. If it wasn't, and if the method
 * doesn't return anything, then the call is queued on the correct
 * thread. For methods that do return data, they aren't handled yet and
 * will log an error when calling from a different thread.
 */
#define ptz_ph_lambda(_method) [](void *p, calldata_t *cd) \
	{ \
		auto ptz = static_cast<PTZDevice *>(p); \
		if (!ptz) { \
			blog(LOG_ERROR, "PTZ proc_handler called without PTZDevice pointer"); \
			return; \
		} \
		ptz->_method(cd); \
	}

PTZDevice::PTZDevice(OBSData config) : QObject()
{
	/* Create and populate the proc handler methods */
	handler = proc_handler_create();
	if (!handler) {
		blog(LOG_ERROR, "could not allocate proc_handler for %s", obs_data_get_string(config, "name"));
		return;
	}

	/* The PTZ Device API. All these functions are prefixed with 'ptz_' so that they can
	 * be added to an existing proc_handler with low risk of conflicts */
	proc_handler_add(handler, "void ptz_stop()", ptz_ph_lambda(stop), this);
	proc_handler_add(handler, "void ptz_home_recall()", ptz_ph_lambda(pantilt_home), this);
	proc_handler_add(handler, "void ptz_home_save()", ptz_ph_lambda(pantilt_set_home), this);
	proc_handler_add(handler, "void ptz_move()", ptz_ph_lambda(move), this);
	proc_handler_add(handler, "void ptz_move_abs()", ptz_ph_lambda(move_abs), this);
	proc_handler_add(handler, "void ptz_move_rel()", ptz_ph_lambda(move_rel), this);
	proc_handler_add(handler, "void ptz_get()", ptz_ph_lambda(get), this);
	proc_handler_add(handler, "void ptz_set()", ptz_ph_lambda(set), this);
	proc_handler_add(handler, "void ptz_preset_save()", ptz_ph_lambda(preset_save), this);
	proc_handler_add(handler, "void ptz_preset_recall()", ptz_ph_lambda(preset_recall), this);
	proc_handler_add(handler, "void ptz_preset_clear()", ptz_ph_lambda(preset_clear), this);

	setObjectName(obs_data_get_string(config, "name"));
	id = (int)obs_data_get_int(config, "id");
	type = obs_data_get_string(config, "type");
	settings = obs_data_create();
	obs_data_release(settings);
	statistics = obs_data_create();
	obs_data_release(statistics);
	obs_data_set_obj(settings, "statistics", statistics);
	stale_settings = {"pan_pos", "tilt_pos", "zoom_pos", "focus_pos"};

	autosave_timer.setSingleShot(true);
	connect(&autosave_timer, &QTimer::timeout, this, &PTZDevice::onAutosaveTimeout);
	delayed_recall_timer.setSingleShot(true);
	connect(&delayed_recall_timer, &QTimer::timeout, this, [this]() {
		if (delayed_recall_preset >= 0 && !calib_leased)
			presetRecallNow(delayed_recall_preset);
	});
	connect(&position_timer, &QTimer::timeout, this, &PTZDevice::onPositionTimer);
	connect(&fade_anim_timer, &QTimer::timeout, this, &PTZDevice::fadeStep);
	fade_safety_timer.setSingleShot(true);
	connect(&fade_safety_timer, &QTimer::timeout, this, &PTZDevice::fadeIn);

	ptzDeviceList.add(this);
}

PTZDevice::~PTZDevice()
{
	/* Never leave the camera's picture black: a device removed during a
	 * move fade or an auto-framing hold gives the picture back at once */
	framing_hold_hook = {};
	framing_hold = false;
	fade_anim_timer.stop();
	fade_safety_timer.stop();
	fade_state = 0;
	if (fade_level > 0.0)
		setFadeLevel(0.0);
	ptzDeviceList.remove(this);
	proc_handler_destroy(handler);
	handler = nullptr;
}

void PTZDevice::setObjectName(QString name)
{
	if (name.simplified().isEmpty()) {
		if (objectName().startsWith(obs_module_text("PTZ.Device.DefaultName")))
			return;
		name = obs_module_text("PTZ.Device.DefaultName");
	}
	if (name == objectName())
		return;
	QString new_name = name;
	for (int i = 1;; i++) {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(new_name);
		if (!ptz)
			break;
		new_name = name + " " + QString::number(i);
	}
	QObject::setObjectName(new_name);
	ptzDeviceList.name_changed(this);
}

QString PTZDevice::description()
{
	return QString::fromStdString(type);
}

/**
 * Update state of the device when the frontend scene changes
 */
void PTZDevice::onSceneChanged()
{
	locked = false;
	live = false;
	// Check if the device's source is in the active program scene
	// If it is then disable the pan/tilt/zoom controls
	auto source = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (source) {
		auto program = obs_frontend_get_current_scene();
		locked = live = ptz_scene_is_source_active(program, source);
		obs_source_release(program);
		obs_source_release(source);
	}
}

void PTZDevice::stop()
{
	pantilt(0, 0);
	zoom(0);
	focus(0);
}

void PTZDevice::pantilt(double pan, double tilt)
{
	pan = std::clamp(pan * (pan_invert ? -1 : 1), -pantilt_speed_max, pantilt_speed_max);
	tilt = std::clamp(tilt * (tilt_invert ? -1 : 1), -pantilt_speed_max, pantilt_speed_max);
	if ((pan_speed == pan) && (tilt_speed == tilt))
		return;
	pan_speed = pan;
	tilt_speed = tilt;
	pantilt_changed = true;
	do_update();
	userMoved(pan_speed != 0 || tilt_speed != 0 || zoom_speed != 0 || focus_speed != 0);
}

void PTZDevice::zoom(double speed)
{
	speed = std::clamp(speed * (zoom_invert ? -1 : 1), -zoom_speed_max, zoom_speed_max);
	if (zoom_speed == speed)
		return;
	zoom_speed = speed;
	zoom_changed = true;
	do_update();
	userMoved(pan_speed != 0 || tilt_speed != 0 || zoom_speed != 0 || focus_speed != 0);
}

void PTZDevice::focus(double speed)
{
	speed = std::clamp(speed * (focus_invert ? -1 : 1), -focus_speed_max, focus_speed_max);
	if (focus_speed == speed)
		return;
	focus_speed = speed;
	focus_changed = true;
	do_update();
	userMoved(pan_speed != 0 || tilt_speed != 0 || zoom_speed != 0 || focus_speed != 0);
}

void PTZDevice::move(calldata_t *cd)
{
	double p = 0, t = 0, z = 0, f = 0;

	if (calldata_get_float(cd, "pan", &p) + calldata_get_float(cd, "tilt", &t))
		QMetaObject::invokeMethod(this, "pantilt", Q_ARG(double, p), Q_ARG(double, t));

	if (calldata_get_float(cd, "zoom", &z))
		QMetaObject::invokeMethod(this, "zoom", Q_ARG(double, z));

	if (calldata_get_float(cd, "focus", &f))
		QMetaObject::invokeMethod(this, "focus", Q_ARG(double, f));
}

void PTZDevice::move_abs(calldata_t *cd)
{
	double p = 0, t = 0, z = 0, f = 0;

	if (calldata_get_float(cd, "pan", &p) + calldata_get_float(cd, "tilt", &t))
		QMetaObject::invokeMethod(this, "pantilt_abs", Q_ARG(double, p), Q_ARG(double, t));

	if (calldata_get_float(cd, "zoom", &z))
		QMetaObject::invokeMethod(this, "zoom_abs", Q_ARG(double, z));

	if (calldata_get_float(cd, "focus", &f))
		QMetaObject::invokeMethod(this, "focus_abs", Q_ARG(double, f));
	QMetaObject::invokeMethod(this, [this]() { userMoved(false); });
}

void PTZDevice::move_rel(calldata_t *cd)
{
	double p = 0, t = 0;

	if (calldata_get_float(cd, "pan", &p) + calldata_get_float(cd, "tilt", &t))
		QMetaObject::invokeMethod(this, "pantilt_rel", Q_ARG(double, p), Q_ARG(double, t));
	QMetaObject::invokeMethod(this, [this]() { userMoved(false); });
}

void PTZDevice::get(calldata_t *cd) const
{
	if (QThread::currentThread() != thread()) {
		ptz_log(LOG_ERROR, "PTZDevice::get(calldata) called from wrong thread; ignored");
		return;
	}
	QString arg = calldata_string(cd, "property");
	if (arg == "power_on")
		calldata_set_bool(cd, "power_on", obs_data_get_bool(settings, "power_on"));
	else if (arg == "focus_af_enabled")
		calldata_set_bool(cd, "focus_af_enabled", obs_data_get_bool(settings, "focus_af_enabled"));
	return;
}

void PTZDevice::set(calldata_t *cd)
{
	bool enable;
	if (calldata_get_bool(cd, "focus_af_enabled", &enable))
		QMetaObject::invokeMethod(this, "set_autofocus", Q_ARG(bool, enable));
	bool trigger;
	if (calldata_get_bool(cd, "focus_onetouch_trigger", &trigger) && trigger)
		QMetaObject::invokeMethod(this, &PTZDevice::focus_onetouch);
}

void PTZDevice::preset_save(calldata_t *cd)
{
	long long id;
	if (calldata_get_int(cd, "preset_id", &id))
		QMetaObject::invokeMethod(this, "presetSaveNow", Q_ARG(int, (int)id));
}

void PTZDevice::preset_recall(calldata_t *cd)
{
	long long id;
	if (!calldata_get_int(cd, "preset_id", &id))
		return;
	/* Optional: wait before moving, e.g. so a scene transition finishes
	 * on the old shot before the camera starts to move */
	long long delay_ms = 0;
	bool add_transition = false;
	calldata_get_int(cd, "delay_ms", &delay_ms);
	calldata_get_bool(cd, "delay_add_transition", &add_transition);
	if (delay_ms > 0 || add_transition)
		QMetaObject::invokeMethod(this, "presetRecallDelayed", Q_ARG(int, (int)id), Q_ARG(int, (int)delay_ms),
					  Q_ARG(bool, add_transition));
	else
		QMetaObject::invokeMethod(this, "presetRecallAutomatic", Q_ARG(int, (int)id));
}

void PTZDevice::preset_clear(calldata_t *cd)
{
	long long id;
	if (calldata_get_int(cd, "preset_id", &id))
		QMetaObject::invokeMethod(this, "memory_reset", Q_ARG(int, id));
}

void PTZDevice::getDefaults(OBSData config) const
{
	obs_data_set_default_int(config, "preset_max", 16);
	obs_data_set_default_double(config, "pantilt_speed_max", 1.0);
	obs_data_set_default_double(config, "zoom_speed_max", 1.0);
	obs_data_set_default_double(config, "focus_speed_max", 1.0);
	obs_data_set_default_bool(config, "pan_invert", false);
	obs_data_set_default_bool(config, "tilt_invert", false);
	obs_data_set_default_bool(config, "zoom_invert", false);
	obs_data_set_default_bool(config, "focus_invert", false);
	obs_data_set_default_bool(config, "autosave_enabled", false);
	obs_data_set_default_int(config, "autosave_delay_s", 3);
	obs_data_set_default_bool(config, "fade_enabled", false);
	obs_data_set_default_int(config, "fade_ms", 500);
	obs_data_set_default_int(config, "fade_timeout_s", 2);
	obs_data_set_default_string(config, "calibrate_url", "http://localhost:8080/#/setup");
}

void PTZDevice::update(OBSData config)
{
	getDefaults(config);

	/* Update the list of preset names */
	/* Clamp to the same range enforced by the properties slider; a corrupt
	 * or hand-edited config must not yield an absurd preset count. */
	long long preset_max = std::clamp<long long>(obs_data_get_int(config, "preset_max"), 1, 128);
	m_presetsModel.setMaxPresets((size_t)preset_max);
	OBSDataArrayAutoRelease preset_array = obs_data_get_array(config, "presets");
	m_presetsModel.loadPresets(preset_array.Get());

	setObjectName(obs_data_get_string(config, "name"));
	pantilt_speed_max = obs_data_get_double(config, "pantilt_speed_max");
	zoom_speed_max = obs_data_get_double(config, "zoom_speed_max");
	focus_speed_max = obs_data_get_double(config, "focus_speed_max");
	pan_invert = obs_data_get_bool(config, "pan_invert");
	tilt_invert = obs_data_get_bool(config, "tilt_invert");
	zoom_invert = obs_data_get_bool(config, "zoom_invert");
	focus_invert = obs_data_get_bool(config, "focus_invert");

	/* Hall additions. The settings dialog passes back what save() wrote,
	 * so only replace the profile when the config actually carries one */
	if (obs_data_has_user_value(config, "hall_profile_json"))
		hall_profile = ptz_picture_from_json(obs_data_get_string(config, "hall_profile_json"));
	updateLutConfig(QString(obs_data_get_string(config, "lut_filter_name")).trimmed(),
			obs_data_get_string(config, "lut_default_path"));
	calibrate_url = QString(obs_data_get_string(config, "calibrate_url")).trimmed();
	if (obs_data_has_user_value(config, "color_model_default_json"))
		color_model_default_json = obs_data_get_string(config, "color_model_default_json");
	if (obs_data_has_user_value(config, "chart_quad_json"))
		color_chart_quad_json = obs_data_get_string(config, "chart_quad_json");
	if (obs_data_has_user_value(config, "framing_units_json"))
		framing_units_json = obs_data_get_string(config, "framing_units_json");
	autosave_enabled = obs_data_get_bool(config, "autosave_enabled");
	autosave_delay_ms = (int)std::clamp<long long>(obs_data_get_int(config, "autosave_delay_s"), 1, 60) * 1000;
	if (!autosave_enabled)
		autosave_timer.stop();
	fade_enabled = obs_data_get_bool(config, "fade_enabled");
	fade_ms = (int)std::clamp<long long>(obs_data_get_int(config, "fade_ms"), 0, 5000);
	fade_timeout_ms = (int)std::clamp<long long>(obs_data_get_int(config, "fade_timeout_s"), 1, 60) * 1000;
}

void PTZDevice::save(OBSData config) const
{
	obs_data_set_string(config, "name", QT_TO_UTF8(objectName()));
	obs_data_set_int(config, "id", id);
	obs_data_set_string(config, "type", type.c_str());
	obs_data_set_double(config, "pantilt_speed_max", pantilt_speed_max);
	obs_data_set_double(config, "zoom_speed_max", zoom_speed_max);
	obs_data_set_double(config, "focus_speed_max", focus_speed_max);
	obs_data_set_bool(config, "pan_invert", pan_invert);
	obs_data_set_bool(config, "tilt_invert", tilt_invert);
	obs_data_set_bool(config, "zoom_invert", zoom_invert);
	obs_data_set_bool(config, "focus_invert", focus_invert);
	obs_data_set_int(config, "preset_max", m_presetsModel.maxPresets());

	OBSDataArrayAutoRelease preset_array = m_presetsModel.savePresets();
	obs_data_set_array(config, "presets", preset_array);

	obs_data_set_string(config, "hall_profile_json", QT_TO_UTF8(ptz_picture_to_json(hall_profile)));
	obs_data_set_string(config, "lut_filter_name", QT_TO_UTF8(lut_filter_name));
	obs_data_set_string(config, "lut_default_path", QT_TO_UTF8(lut_default_path));
	obs_data_set_string(config, "calibrate_url", QT_TO_UTF8(calibrate_url));
	obs_data_set_string(config, "color_model_default_json", QT_TO_UTF8(color_model_default_json));
	obs_data_set_string(config, "chart_quad_json", QT_TO_UTF8(color_chart_quad_json));
	obs_data_set_string(config, "framing_units_json", QT_TO_UTF8(framing_units_json));
	obs_data_set_bool(config, "autosave_enabled", autosave_enabled);
	obs_data_set_int(config, "autosave_delay_s", autosave_delay_ms / 1000);
	obs_data_set_bool(config, "fade_enabled", fade_enabled);
	obs_data_set_int(config, "fade_ms", fade_ms);
	obs_data_set_int(config, "fade_timeout_s", fade_timeout_ms / 1000);
}

obs_properties_t *PTZDevice::get_obs_properties()
{
	obs_properties_t *rtn_props = obs_properties_create();

	/* Combo box list for associated OBS source */
	auto src_cb = [](void *data, obs_source_t *src) {
		auto srcnames = static_cast<QStringList *>(data);
		if (obs_source_get_type(src) != OBS_SOURCE_TYPE_SCENE)
			srcnames->append(obs_source_get_name(src));
		return true;
	};
	auto srcs_prop = obs_properties_add_list(rtn_props, "name", obs_module_text("PTZ.Source"), OBS_COMBO_TYPE_LIST,
						 OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(srcs_prop, obs_module_text("PTZ.Device.NoSource"), "");
	/* Add current source to top list */
	OBSSourceAutoRelease src = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (src)
		obs_property_list_add_string(srcs_prop, QT_TO_UTF8(objectName()), QT_TO_UTF8(objectName()));
	/* Add all sources not assigned to a camera */
	QStringList srcnames;
	obs_enum_sources(src_cb, &srcnames);
	for (auto n : ptzDeviceList.getDeviceNames())
		srcnames.removeAll(n);
	for (auto n : srcnames)
		obs_property_list_add_string(srcs_prop, QT_TO_UTF8(n), QT_TO_UTF8(n));

	obs_properties_t *config = obs_properties_create();
	obs_properties_add_group(rtn_props, "interface", obs_module_text("PTZ.Device.Connection"), OBS_GROUP_NORMAL,
				 config);

	/* Generic camera limits and speeds properties */
	auto speed = obs_properties_create();
	obs_properties_add_group(rtn_props, "general", obs_module_text("PTZ.Device.CameraSettings"), OBS_GROUP_NORMAL,
				 speed);
	obs_properties_add_int_slider(speed, "preset_max", obs_module_text("PTZ.Device.MaxPresets"), 1, 0x80, 1);
	obs_properties_add_float_slider(speed, "pantilt_speed_max", obs_module_text("PTZ.Device.PanTiltMaxSpeed"), 0.1,
					1.0, 1.0 / 1024);
	obs_properties_add_bool(speed, "pan_invert", obs_module_text("PTZ.Device.PanInvertAxis"));
	obs_properties_add_bool(speed, "tilt_invert", obs_module_text("PTZ.Device.TiltInvertAxis"));
	obs_properties_add_float_slider(speed, "zoom_speed_max", obs_module_text("PTZ.Device.ZoomMaxSpeed"), 0.1, 1.0,
					1.0 / 1024);
	obs_properties_add_bool(speed, "zoom_invert", obs_module_text("PTZ.Device.ZoomInvertAxis"));
	obs_properties_add_float_slider(speed, "focus_speed_max", obs_module_text("PTZ.Device.FocusMaxSpeed"), 0.1, 1.0,
					1.0 / 1024);
	obs_properties_add_bool(speed, "focus_invert", obs_module_text("PTZ.Device.FocusInvertAxis"));

	/* Hall additions */
	auto hall = obs_properties_create();
	obs_properties_add_group(rtn_props, "hall", obs_module_text("PTZ.Hall.Group"), OBS_GROUP_NORMAL, hall);
	auto p = obs_properties_add_bool(hall, "autosave_enabled", obs_module_text("PTZ.Hall.Autosave"));
	obs_property_set_long_description(p, obs_module_text("PTZ.Hall.Autosave.Tooltip"));
	obs_properties_add_int_slider(hall, "autosave_delay_s", obs_module_text("PTZ.Hall.AutosaveDelay"), 1, 30, 1);
	p = obs_properties_add_bool(hall, "fade_enabled", obs_module_text("PTZ.Hall.Fade"));
	obs_property_set_long_description(p, obs_module_text("PTZ.Hall.Fade.Tooltip"));
	obs_properties_add_int_slider(hall, "fade_ms", obs_module_text("PTZ.Hall.FadeTime"), 0, 2000, 50);
	obs_properties_add_int_slider(hall, "fade_timeout_s", obs_module_text("PTZ.Hall.FadeTimeout"), 1, 30, 1);
	p = obs_properties_add_text(hall, "lut_filter_name", obs_module_text("PTZ.Hall.LutFilter"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, obs_module_text("PTZ.Hall.LutFilter.Tooltip"));
	obs_properties_add_path(hall, "lut_default_path", obs_module_text("PTZ.Hall.LutDefault"), OBS_PATH_FILE,
				"LUT (*.cube *.png);;All files (*.*)", nullptr);
	p = obs_properties_add_text(hall, "calibrate_url", obs_module_text("PTZ.Hall.CalibrateUrl"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, obs_module_text("PTZ.Hall.CalibrateUrl.Tooltip"));

	return rtn_props;
}

/* C interface for non-QT parts of the plugin */
obs_data_array_t *ptz_devices_get_config()
{
	obs_data_array_t *devices = obs_data_array_create();
	ptzDeviceList.save(devices);
	return devices;
}

obs_source_t *ptz_device_find_source_using_ptz_name(uint32_t device_id)
{
	PTZDevice *ptz = ptzDeviceList.getDevice(device_id);
	if (!ptz)
		return NULL;
	return obs_get_source_by_name(QT_TO_UTF8(ptz->objectName()));
}

void ptz_devices_set_config(obs_data_array_t *devices)
{
	if (!devices) {
		blog(LOG_INFO, "No PTZ device configuration found");
		return;
	}
	for (size_t i = 0; i < obs_data_array_count(devices); i++) {
		OBSData ptzcfg = obs_data_array_item(devices, i);
		obs_data_release(ptzcfg);
		ptzDeviceList.make_device(ptzcfg);
	}
}

static proc_handler_t *ptz_ph = NULL;

proc_handler_t *ptz_get_proc_handler()
{
	return ptz_ph;
}

void ptz_load_devices()
{
	/* Register the proc handlers for issuing PTZ commands */
	ptz_ph = proc_handler_create();
	if (!ptz_ph)
		return;

	/* Preset Recall/Save Callback */
	auto ptz_cb = [](void *p, calldata_t *cd) {
		ptzDeviceList.callDevice(static_cast<const char *>(p), cd);
	};
	proc_handler_add(ptz_ph, "void ptz_preset_save(int device_id, int preset_id)", ptz_cb,
			 (void *)"ptz_preset_save");
	proc_handler_add(ptz_ph, "void ptz_preset_recall(int device_id, int preset_id)", ptz_cb,
			 (void *)"ptz_preset_recall");
	proc_handler_add(ptz_ph,
			 "void ptz_move_continuous(int device_id, float pan, float tilt, float zoom, float focus)",
			 ptz_cb, (void *)"ptz_move");

	/* Register the new proc hander with the main proc handler */
	proc_handler_t *ph = obs_get_proc_handler();
	if (!ph)
		return;

	/* Register a function for retrieving the PTZ call handler */
	auto ptz_get_proc_handler = [](void *, calldata_t *cd) {
		calldata_set_ptr(cd, "return", ptz_ph);
	};
	proc_handler_add(ph, "ptr ptz_get_proc_handler()", ptz_get_proc_handler, NULL);

	/* Deprecated pantilt callback for compatibility with existing plugins */
	proc_handler_add(ph, "void ptz_pantilt(int device_id, float pan, float tilt, float zoom, float focus)", ptz_cb,
			 (void *)"ptz_move");
}

void ptz_unload_devices(void)
{
	proc_handler_destroy(ptz_ph);
	ptz_ph = nullptr;
}

void PTZDevice::incrementStatistic(const char *name)
{
	obs_data_set_int(statistics, name, obs_data_get_int(statistics, name) + 1);
}

void PTZDevice::setConnected(bool _connected)
{
	bool was_connected = connected;
	connected = _connected;
	if (was_connected != connected)
		emit connectionStatusChanged(connected);
}
