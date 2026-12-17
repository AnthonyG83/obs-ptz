/* Pan Tilt Zoom Controls - hall additions to PTZDevice
 *
 * Picture profiles, per-preset camera settings, per-shot LUTs, preset
 * autosave after a nudge and delayed (transition safe) preset recall.
 *
 * Copyright 2026 PTZ Controls contributors
 *
 * SPDX-License-Identifier: GPLv2
 */

#include <QDateTime>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <obs.hpp>
#include <vector>
#include <obs-frontend-api.h>
#include "ptz-device.hpp"
#include "ptz.h"
#include "color/color-filter.hpp"
#include "color/color-session.hpp"

static QString variant_to_json(const QVariantMap &map)
{
	return QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(map)).toJson(QJsonDocument::Compact));
}

static QVariantMap json_to_variant(const QString &json)
{
	if (json.isEmpty())
		return {};
	return QJsonDocument::fromJson(json.toUtf8()).object().toVariantMap();
}

std::optional<int> PTZDevice::pictureValue(const QString &key) const
{
	/* The camera-confirmed value when known, else the one sent to it */
	QByteArray name = ("pic_" + key).toUtf8();
	if (!obs_data_has_user_value(settings, name.constData()))
		return pendingPictureValue(key);
	return (int)obs_data_get_int(settings, name.constData());
}

QVariantMap PTZDevice::currentPicture() const
{
	QVariantMap map;
	for (const auto &c : pictureControls()) {
		auto v = pictureValue(c.key);
		if (v)
			map[c.key] = *v;
	}
	return map;
}

void PTZDevice::applyPicture(const QVariantMap &picture)
{
	if (picture.isEmpty())
		return;
	auto controls = pictureControls();
	/* Controls are listed with their modes first, so sending them in
	 * order puts the camera in the right mode before the values that
	 * depend on it */
	for (const auto &c : controls) {
		if (!picture.contains(c.key))
			continue;
		if (!ptz_picture_control_active(controls, c, picture))
			continue;
		setPictureValue(c.key, picture[c.key].toInt());
	}
}

QVariantMap PTZDevice::expectedPicture(QString *source) const
{
	if (last_recalled_preset >= 0) {
		auto *self = const_cast<PTZDevice *>(this);
		if (self->presetRemembersPicture(last_recalled_preset)) {
			auto pic = ptz_picture_from_json(
				self->m_presetsModel.presetProperty(last_recalled_preset, "picture_json").toString());
			if (!pic.isEmpty()) {
				if (source)
					*source = self->presetName(last_recalled_preset);
				return pic;
			}
		}
	}
	if (source)
		*source = QString();
	return hall_profile;
}

QList<PTZPictureDrift> PTZDevice::pictureDrift() const
{
	return ptz_picture_compare(pictureControls(), expectedPicture(), currentPicture());
}

bool PTZDevice::presetRemembersPicture(int preset_id)
{
	return m_presetsModel.presetProperty(preset_id, "remember_picture").toBool();
}

void PTZDevice::setPresetRemembersPicture(int preset_id, bool remember)
{
	QVariantMap m;
	m["remember_picture"] = remember;
	/* Capture what the camera is set to now, so turning the option on
	 * keeps the shot looking the way it does at this moment */
	if (remember)
		m["picture_json"] = ptz_picture_to_json(currentPicture());
	m_presetsModel.updatePreset(preset_id, m);
}

QString PTZDevice::presetLut(int preset_id)
{
	return m_presetsModel.presetProperty(preset_id, "lut_path").toString();
}

void PTZDevice::setPresetLut(int preset_id, const QString &path)
{
	/* Read the old path first: once the model is updated it is gone, and
	 * clearing needs it to recognise the LUT as this plugin's */
	QString old_path = presetLut(preset_id);
	QVariantMap m;
	m["lut_path"] = path;
	/* Only one colour fix per shot: a .cube picked for this shot replaces
	 * the shot's own Camera colour fix */
	if (!path.isEmpty() && !ColorSession::presetModelJson(this, preset_id).isEmpty()) {
		m["color_model_json"] = QString();
		m["calib_json"] = QString();
		ptz_info("shot %d: a picked LUT replaces its Camera colour fix", preset_id);
	}
	m_presetsModel.updatePreset(preset_id, m);
	if (preset_id == last_recalled_preset)
		applyPresetLut(preset_id, old_path);
}

void PTZDevice::setLutDefaultPath(const QString &path)
{
	lut_default_path = path;
	/* The same for the camera's default: the newest choice wins */
	if (!path.isEmpty() && !color_model_default_json.isEmpty()) {
		color_model_default_json.clear();
		ptz_info("a default LUT replaces the camera's default Camera colour fix");
	}
	applyPresetLut(last_recalled_preset);
}

bool PTZDevice::presetAutosaveAllowed(int preset_id)
{
	return !m_presetsModel.presetProperty(preset_id, "autosave_off").toBool();
}

void PTZDevice::setPresetAutosaveAllowed(int preset_id, bool allowed)
{
	QVariantMap m;
	m["autosave_off"] = !allowed;
	m_presetsModel.updatePreset(preset_id, m);
	if (!allowed && autosave_preset == preset_id)
		autosave_timer.stop();
}

bool PTZDevice::canUndoAutosave(int preset_id)
{
	return !m_presetsModel.presetProperty(preset_id, "undo_pos_json").toString().isEmpty();
}

void PTZDevice::undoAutosave(int preset_id)
{
	QString undo = m_presetsModel.presetProperty(preset_id, "undo_pos_json").toString();
	QVariantMap pos = json_to_variant(undo);
	if (pos.isEmpty())
		return;
	/* Stop treating the undo move as a nudge to be saved */
	autosave_timer.stop();
	autosave_nudged = false;
	autosave_preset = -1;
	position_timer.stop();
	restorePosition(pos);
	ptz_info("undoing autosave of preset %i", preset_id);
	/* Give the camera time to arrive, then store the old position again */
	QTimer::singleShot(5000, this, [this, preset_id, undo]() {
		memory_set(preset_id);
		QVariantMap m;
		m["pos_json"] = undo;
		m["undo_pos_json"] = QString();
		m_presetsModel.updatePreset(preset_id, m);
		autosave_preset = preset_id;
	});
}

obs_source_t *PTZDevice::findLutFilter() const
{
	OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (!source)
		return nullptr;
	if (!lut_filter_name.isEmpty())
		return obs_source_get_filter_by_name(source, QT_TO_UTF8(lut_filter_name));

	obs_source_t *found = nullptr;
	auto cb = [](obs_source_t *, obs_source_t *filter, void *param) {
		auto f = static_cast<obs_source_t **>(param);
		if (*f == nullptr && strcmp(obs_source_get_unversioned_id(filter), "clut_filter") == 0)
			*f = obs_source_get_ref(filter);
	};
	obs_source_enum_filters(source, cb, &found);
	return found;
}

/* Private keys kept in the Apply LUT filter's settings: the path this
 * plugin last loaded and that file's modification time and size. They let a
 * LUT rewritten at the same path be reloaded, and stop a LUT the user picked
 * by hand in the filter from being cleared */
static const char *lut_key_managed_path = "ptz_hall_lut_path";
static const char *lut_key_mtime = "ptz_hall_lut_mtime";
static const char *lut_key_size = "ptz_hall_lut_size";

static void clear_lut_filter(obs_source_t *filter)
{
	OBSDataAutoRelease change = obs_data_create();
	obs_data_set_string(change, "image_path", "");
	obs_data_set_string(change, lut_key_managed_path, "");
	obs_data_set_int(change, lut_key_mtime, 0);
	obs_data_set_int(change, lut_key_size, 0);
	obs_source_update(filter, change);
	blog(LOG_INFO, "[obs-ptz] LUT cleared on filter '%s'", obs_source_get_name(filter));
}

QStringList PTZDevice::handPickedLutFilters(bool disable)
{
	QStringList names;
	OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (!source)
		return names;
	std::vector<OBSSource> filters;
	auto cb = [](obs_source_t *, obs_source_t *filter, void *param) {
		if (strcmp(obs_source_get_unversioned_id(filter), "clut_filter") == 0 && obs_source_enabled(filter))
			static_cast<std::vector<OBSSource> *>(param)->push_back(OBSSource(filter));
	};
	obs_source_enum_filters(source, cb, &filters);
	for (const OBSSource &filter : filters) {
		OBSDataAutoRelease fs = obs_source_get_settings(filter);
		QString current = QString::fromUtf8(obs_data_get_string(fs, "image_path"));
		QString managed = QString::fromUtf8(obs_data_get_string(fs, lut_key_managed_path));
		/* Empty: passes the picture through. Managed, a shot's or the
		 * default .cube: recall already decides per shot (older builds
		 * did not record the managed path, hence the path matches) */
		if (current.isEmpty() || current == managed || current == lut_default_path ||
		    m_presetsModel.find("lut_path", current) >= 0)
			continue;
		names << QString::fromUtf8(obs_source_get_name(filter));
		if (disable) {
			obs_source_set_enabled(filter, false);
			ptz_info("turned off the hand-picked LUT '%s' in filter '%s' on '%s'", QT_TO_UTF8(current),
				 obs_source_get_name(filter), QT_TO_UTF8(objectName()));
		}
	}
	return names;
}

void PTZDevice::updateLutConfig(const QString &filter_name, const QString &default_path)
{
	bool first = !lut_config_loaded;
	lut_config_loaded = true;
	bool name_changed = filter_name != lut_filter_name;
	bool default_changed = default_path != lut_default_path;
	if (first || (!name_changed && !default_changed)) {
		/* Loading the config, or nothing changed: leave the filters as
		 * they are */
		lut_filter_name = filter_name;
		lut_default_path = default_path;
		return;
	}

	if (name_changed) {
		/* The LUT moves to another filter: take it off the old one if this
		 * plugin put it there (or the old filter was named for this plugin)
		 * so two filters do not both correct the picture */
		OBSSourceAutoRelease old_filter = findLutFilter();
		bool old_named = !lut_filter_name.isEmpty();
		lut_filter_name = filter_name;
		lut_default_path = default_path;
		OBSSourceAutoRelease new_filter = findLutFilter();
		if (old_filter && old_filter.Get() != new_filter.Get()) {
			OBSDataAutoRelease fs = obs_source_get_settings(old_filter);
			const char *current = obs_data_get_string(fs, "image_path");
			const char *managed = obs_data_get_string(fs, lut_key_managed_path);
			if (*current && (old_named || strcmp(current, managed) == 0))
				clear_lut_filter(old_filter);
		}
	} else {
		lut_default_path = default_path;
	}
	/* A default LUT chosen in the camera settings replaces the camera's
	 * default Camera colour fix, so only one correction applies */
	if (default_changed && !lut_default_path.isEmpty() && !color_model_default_json.isEmpty()) {
		color_model_default_json.clear();
		ptz_info("a default LUT replaces the camera's default Camera colour fix");
	}

	/* Re-apply so a changed or cleared default, or a newly named filter,
	 * takes effect now rather than at the next recall. With nothing
	 * recalled and no default there is nothing to put in a new filter */
	if (last_recalled_preset >= 0 || !lut_default_path.isEmpty() || default_changed)
		applyPresetLut(last_recalled_preset);
}

/* Camera colour: puts the colour fix for this shot (ColorSession::
 * modelJsonForShot) on the "Camera colour" filter, adding the filter when a
 * fix exists but the filter does not (scene collection switched, source
 * recreated), or identity when there is none. Returns true when a model
 * applies */
static bool apply_color_model(PTZDevice *ptz, int preset_id)
{
	OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(ptz->objectName()));
	if (!source)
		return false;
	QString json = ColorSession::modelJsonForShot(ptz, preset_id);
	OBSSourceAutoRelease filter = json.isEmpty() ? ptz_color_filter_find(source)
						     : ptz_color_filter_ensure_first(source);
	if (!filter)
		return false;
	ptz_color_filter_set_model(filter, json.toStdString());
	return !json.isEmpty();
}

/* The one place that decides a shot's colour fix: its Camera colour model
 * when one applies (ColorSession::modelJsonForShot: the shot's own, else
 * its picked .cube, else the camera's default model), otherwise its .cube
 * or the default .cube in the Apply LUT filter. When a model applies, a LUT
 * this plugin put in the Apply LUT filter is cleared so two corrections are
 * never stacked (one picked by hand in that filter is left alone) */
void PTZDevice::applyPresetLut(int preset_id, const QString &old_preset_lut)
{
	QString path;
	if (!apply_color_model(this, preset_id)) {
		path = preset_id >= 0 ? presetLut(preset_id) : QString();
		if (path.isEmpty())
			path = lut_default_path;
	}
	OBSSourceAutoRelease filter = findLutFilter();
	if (!filter) {
		if (!path.isEmpty())
			ptz_info("no Apply LUT filter found on source '%s'", QT_TO_UTF8(objectName()));
		return;
	}
	OBSDataAutoRelease fs = obs_source_get_settings(filter);
	QString current = QString::fromUtf8(obs_data_get_string(fs, "image_path"));
	QString managed = QString::fromUtf8(obs_data_get_string(fs, lut_key_managed_path));

	if (path.isEmpty()) {
		/* No LUT for this shot and no default: turn the correction off so
		 * the previous shot's LUT does not stay on. An empty image_path makes
		 * the clut filter pass the picture through untouched. Only clear a
		 * LUT this plugin loaded (or any LUT in a filter named for this
		 * plugin in the camera settings); one chosen by hand in a filter
		 * found by type is kept. Matching a preset's LUT, or the LUT the
		 * caller just removed from this preset, covers filters set up by
		 * older builds that did not record the managed path */
		if (current.isEmpty())
			return;
		bool ours = !lut_filter_name.isEmpty() || current == managed ||
			    (!old_preset_lut.isEmpty() && current == old_preset_lut) ||
			    m_presetsModel.find("lut_path", current) >= 0;
		if (!ours)
			return;
		clear_lut_filter(filter);
		return;
	}

	QFileInfo fi(path);
	long long mtime = fi.exists() ? (long long)fi.lastModified().toMSecsSinceEpoch() : 0;
	long long size = fi.exists() ? (long long)fi.size() : 0;
	/* Skip only when the same, unchanged file is already loaded. The clut
	 * filter reloads its file on every update, so updating with the same
	 * path is enough to pick up a rewritten LUT */
	if (current == path && managed == path && obs_data_get_int(fs, lut_key_mtime) == mtime &&
	    obs_data_get_int(fs, lut_key_size) == size)
		return;
	OBSDataAutoRelease change = obs_data_create();
	obs_data_set_string(change, "image_path", QT_TO_UTF8(path));
	obs_data_set_string(change, lut_key_managed_path, QT_TO_UTF8(path));
	obs_data_set_int(change, lut_key_mtime, mtime);
	obs_data_set_int(change, lut_key_size, size);
	obs_source_update(filter, change);
	ptz_info("LUT set to %s", QT_TO_UTF8(path));
}

void PTZDevice::presetRecallDelayed(int preset_id, int delay_ms, bool add_transition)
{
	/* Scene-driven moves would pull the camera off the colour chart */
	if (calib_leased) {
		ptz_info("scene move to preset %i ignored: camera colour is being set up", preset_id);
		return;
	}
	int total = std::max(0, delay_ms);
	if (add_transition)
		total += std::max(0, obs_frontend_get_transition_duration());
	if (total <= 0) {
		presetRecallNow(preset_id);
		return;
	}
	/* The latest request wins: a second scene change before the first
	 * delay runs out replaces the first move */
	delayed_recall_preset = preset_id;
	delayed_recall_timer.start(total);
}

void PTZDevice::presetRecallAutomatic(int preset_id)
{
	if (calib_leased) {
		ptz_info("move to preset %i ignored: camera colour is being set up", preset_id);
		return;
	}
	presetRecallNow(preset_id);
}

void PTZDevice::presetRecallNow(int preset_id)
{
	delayed_recall_timer.stop();
	delayed_recall_preset = -1;

	if (fade_enabled && sourceIsLive()) {
		/* Fade the live picture to black, move, and fade back in once the
		 * camera reports it has stopped. A second recall during the fade
		 * just changes where the camera goes */
		fade_pending_preset = preset_id;
		if (fade_state == 0 || fade_state == 3) {
			fade_state = 1;
			fade_anim_start = QDateTime::currentMSecsSinceEpoch() - (qint64)(fade_level * fade_ms);
			fade_anim_timer.start(15);
		} else if (fade_state == 2) {
			doPresetRecall(preset_id);
		}
		return;
	}
	doPresetRecall(preset_id);
}

void PTZDevice::doPresetRecall(int preset_id)
{
	bool had_own_picture = last_recalled_preset >= 0 && presetRemembersPicture(last_recalled_preset);
	/* A new recall while framing holds the black window: framing stops, the
	 * picture stays black for the new move (the safety timer still runs) */
	if (framing_hold) {
		framing_hold = false;
		fade_safety_timer.start(fade_timeout_ms);
		emit framingHoldEnded();
	}
	memory_recall(preset_id);
	last_recalled_preset = preset_id;

	if (presetRemembersPicture(preset_id)) {
		applyPicture(
			ptz_picture_from_json(m_presetsModel.presetProperty(preset_id, "picture_json").toString()));
	} else if (had_own_picture && !hall_profile.isEmpty()) {
		/* Leaving a shot with its own settings: back to the hall profile */
		applyPicture(hall_profile);
	}
	applyPresetLut(preset_id);

	autosave_timer.stop();
	autosave_preset = preset_id;
	autosave_nudged = false;
	autosave_count = 0;
	startPositionCapture(preset_id);
	emit presetRecalled(preset_id);
}

bool PTZDevice::sourceIsLive() const
{
	OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (!source)
		return false;
	OBSSourceAutoRelease program = obs_frontend_get_current_scene();
	return program && ptz_scene_is_source_active(program, source);
}

void PTZDevice::setFadeLevel(double level)
{
	fade_level = std::clamp(level, 0.0, 1.0);
	OBSSourceAutoRelease source = obs_get_source_by_name(QT_TO_UTF8(objectName()));
	if (!source)
		return;
	static const char *fade_name = "PTZ move fade";
	OBSSourceAutoRelease filter = obs_source_get_filter_by_name(source, fade_name);
	if (!filter) {
		if (fade_level <= 0.0)
			return;
		OBSDataAutoRelease fs = obs_data_create();
		filter = obs_source_create("color_filter_v2", fade_name, fs, nullptr);
		if (!filter)
			return;
		obs_source_filter_add(source, filter);
	}
	OBSDataAutoRelease fs = obs_data_create();
	obs_data_set_double(fs, "brightness", -fade_level);
	obs_source_update(filter, fs);
	/* Only spend the extra render pass while it is doing something */
	obs_source_set_enabled(filter, fade_level > 0.0);
}

void PTZDevice::fadeStep()
{
	qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - fade_anim_start;
	double t = fade_ms > 0 ? (double)elapsed / fade_ms : 1.0;
	if (fade_state == 1) {
		setFadeLevel(t);
		if (t >= 1.0) {
			fade_anim_timer.stop();
			fade_state = 2;
			fade_safety_timer.start(fade_timeout_ms);
			doPresetRecall(fade_pending_preset);
		}
	} else if (fade_state == 3) {
		setFadeLevel(1.0 - t);
		if (t >= 1.0) {
			fade_anim_timer.stop();
			fade_state = 0;
		}
	} else {
		fade_anim_timer.stop();
	}
}

void PTZDevice::fadeIn()
{
	fade_safety_timer.stop();
	endFramingHold();
	if (fade_state != 2 && fade_state != 1)
		return;
	fade_state = 3;
	fade_anim_start = QDateTime::currentMSecsSinceEpoch() - (qint64)((1.0 - fade_level) * fade_ms);
	fade_anim_timer.start(15);
}

void PTZDevice::presetSaveNow(int preset_id)
{
	memory_set(preset_id);
	if (presetRemembersPicture(preset_id)) {
		QVariantMap m;
		m["picture_json"] = ptz_picture_to_json(currentPicture());
		m_presetsModel.updatePreset(preset_id, m);
	}
	last_recalled_preset = preset_id;
	autosave_preset = preset_id;
	autosave_nudged = false;
	autosave_count = 0;
	startPositionCapture(preset_id);
}

void PTZDevice::userMoved(bool moving)
{
	/* A move by hand cancels a scene-triggered move still waiting */
	if (delayed_recall_timer.isActive()) {
		delayed_recall_timer.stop();
		delayed_recall_preset = -1;
	}
	position_timer.stop();
	last_manual_move_ms = QDateTime::currentMSecsSinceEpoch();
	emit manualMove(moving);
	if (fade_state == 2)
		fadeIn();
	/* No autosave while the colour wizard has the camera: it may aim the
	 * camera at the chart, which must not overwrite the shot */
	if (calib_leased)
		return;
	if (autosave_preset < 0 || !autosave_enabled || !presetAutosaveAllowed(autosave_preset))
		return;
	autosave_nudged = true;
	if (moving)
		autosave_timer.stop();
	else
		autosave_timer.start(autosave_delay_ms);
}

void PTZDevice::onAutosaveTimeout()
{
	int id = autosave_preset;
	if (calib_leased || id < 0 || !autosave_nudged)
		return;
	if (pan_speed != 0 || tilt_speed != 0 || zoom_speed != 0 || focus_speed != 0) {
		/* Still moving; wait for the next stop */
		return;
	}
	autosave_nudged = false;
	QVariantMap m;
	/* Keep the position from before the first autosave since the preset
	 * was recalled, so Undo goes back to the shot as it was, not to a
	 * half-corrected nudge */
	if (autosave_count == 0) {
		QString old = m_presetsModel.presetProperty(id, "pos_json").toString();
		if (!old.isEmpty())
			m["undo_pos_json"] = old;
	}
	m["pos_json"] = QString();
	m_presetsModel.updatePreset(id, m);
	memory_set(id);
	autosave_count++;
	ptz_info("autosaved preset %i after adjustment", id);
	startPositionCapture(id);
	emit presetAutosaved(id);
}

void PTZDevice::startPositionCapture(int preset_id)
{
	position_capture_preset = preset_id;
	position_last.clear();
	position_first.clear();
	position_changed = false;
	position_tries = 0;
	requestPositionUpdate();
	position_timer.start(300);
}

void PTZDevice::onPositionTimer()
{
	/* Poll the camera's position until it stops changing. The camera may
	 * take a moment to start moving after a recall, so a still reading
	 * only counts once the position has changed, or after 1.5 seconds */
	QVariantMap pos = currentPosition();
	position_tries++;
	if (!pos.isEmpty()) {
		if (position_first.isEmpty())
			position_first = pos;
		else if (pos != position_first)
			position_changed = true;
	}
	bool settled_long_enough = position_changed || position_tries * position_timer.interval() >= 1500;
	if (!pos.isEmpty() && pos == position_last && settled_long_enough) {
		position_timer.stop();
		QVariantMap m;
		m["pos_json"] = variant_to_json(pos);
		m_presetsModel.updatePreset(position_capture_preset, m);
		emit moveFinished(position_capture_preset);
		/* Automatic framing may keep the picture black a little longer to
		 * line the shot up (FramingController); it fades in itself */
		if (fade_state == 2 && !beginFramingHold(position_capture_preset))
			fadeIn();
		return;
	}
	position_last = pos;
	/* Safety cap: a camera that never answers is treated as stopped
	 * after the fade timeout (the fade has its own timer as well) */
	if (position_tries * position_timer.interval() > std::max(fade_timeout_ms, 15000)) {
		position_timer.stop();
		if (fade_state == 2)
			fadeIn();
		return;
	}
	requestPositionUpdate();
}

QString PTZDevice::presetName(size_t id)
{
	return m_presetsModel.presetProperty(id, "name").toString();
}
