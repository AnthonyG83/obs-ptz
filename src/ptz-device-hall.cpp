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
#include <QJsonDocument>
#include <QJsonObject>
#include <obs.hpp>
#include <obs-frontend-api.h>
#include "ptz-device.hpp"
#include "ptz.h"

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
	QByteArray name = ("pic_" + key).toUtf8();
	if (!obs_data_has_user_value(settings, name.constData()))
		return std::nullopt;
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
	QVariantMap m;
	m["lut_path"] = path;
	m_presetsModel.updatePreset(preset_id, m);
	if (preset_id == last_recalled_preset)
		applyPresetLut(preset_id);
}

void PTZDevice::setLutDefaultPath(const QString &path)
{
	lut_default_path = path;
	if (last_recalled_preset < 0 || presetLut(last_recalled_preset).isEmpty())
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

void PTZDevice::applyPresetLut(int preset_id)
{
	QString path = preset_id >= 0 ? presetLut(preset_id) : QString();
	if (path.isEmpty())
		path = lut_default_path;
	if (path.isEmpty())
		return;
	OBSSourceAutoRelease filter = findLutFilter();
	if (!filter) {
		ptz_info("no Apply LUT filter found on source '%s'", QT_TO_UTF8(objectName()));
		return;
	}
	OBSDataAutoRelease fs = obs_source_get_settings(filter);
	if (QString(obs_data_get_string(fs, "image_path")) == path)
		return;
	OBSDataAutoRelease change = obs_data_create();
	obs_data_set_string(change, "image_path", QT_TO_UTF8(path));
	obs_source_update(filter, change);
	ptz_info("LUT set to %s", QT_TO_UTF8(path));
}

void PTZDevice::presetRecallDelayed(int preset_id, int delay_ms, bool add_transition)
{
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
	memory_recall(preset_id);
	last_recalled_preset = preset_id;

	if (presetRemembersPicture(preset_id)) {
		applyPicture(ptz_picture_from_json(m_presetsModel.presetProperty(preset_id, "picture_json").toString()));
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
	if (fade_state == 2)
		fadeIn();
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
	if (id < 0 || !autosave_nudged)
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
		if (fade_state == 2)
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
