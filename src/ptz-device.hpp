/* Pan Tilt Zoom Controls - PTZDevice base object
 *
 * Copyright 2020-2026 Grant Likely <grant.likely@secretlab.ca>
 *
 * SPDX-License-Identifier: GPLv2
 */
#pragma once

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QVariantMap>
#include <functional>
#include <optional>
#include <obs.hpp>
#include <obs-frontend-api.h>
#include <qt-wrappers.hpp>
#include <util/platform.h>
#include "ptz.h"
#include "ptz-preset-model.hpp"
#include "ptz-picture.hpp"

#define ptz_log(level, format, ...) \
	blog(level, "[%s/%.12s] " format, this->type.c_str(), QT_TO_UTF8(this->objectName()), ##__VA_ARGS__)
#define ptz_info(format, ...) ptz_log(LOG_INFO, format, ##__VA_ARGS__)
#define ptz_debug(format, ...) ptz_log(LOG_DEBUG, format, ##__VA_ARGS__)
#define ptz_debug_trace(format, ...) \
	if (this->protocol_trace)    \
	ptz_log(LOG_DEBUG, format, ##__VA_ARGS__)

class PTZDevice : public QObject {
	Q_OBJECT
	friend class PTZListModel;

protected:
	uint32_t id = 0;
	std::string type;
	bool connected = false;
	bool locked = false;
	bool live = false;
	double pan_speed = 0;
	double tilt_speed = 0;
	double pantilt_speed_max = 1.0;
	bool pan_invert = false;
	bool tilt_invert = false;
	bool pantilt_changed = false;
	double zoom_speed = 0;
	double zoom_speed_max = 1.0;
	bool zoom_invert = false;
	bool zoom_changed = false;
	double focus_speed = 0;
	double focus_speed_max = 1.0;
	bool focus_invert = false;
	bool focus_changed = false;

	PTZPresetListModel m_presetsModel;
	void setConnected(bool connected);
	obs_properties_t *props;
	OBSData settings;
	OBSData statistics;
	QSet<QString> stale_settings;
	void incrementStatistic(const char *name);

	/* Picture values sent to the camera and not yet confirmed, the count
	 * of finished picture refreshes, and the controls the last refresh
	 * got no answer for before it timed out */
	QMap<QString, int> pic_pending;
	quint64 picture_epoch = 0;
	QStringList picture_unanswered;
	void finishPictureRefresh(const QStringList &unanswered = {})
	{
		picture_unanswered = unanswered;
		emit pictureRefreshed(++picture_epoch);
	}

	// Each PTZ device has a proc handler so methods can be called
	// from other plugins
	proc_handler_t *handler = nullptr;

	/* Hall additions: picture profile, per-shot LUT, autosave, move delay */
	QVariantMap hall_profile;
	QString lut_filter_name;
	QString lut_default_path;
	bool lut_config_loaded = false;
	QString calibrate_url;
	/* Camera colour: the model for shots without their own, and the chart
	 * corners for "All shots" (see src/color/color-session.hpp) */
	QString color_model_default_json;
	QString color_chart_quad_json;
	bool autosave_enabled = false;
	int autosave_delay_ms = 3000;
	int last_recalled_preset = -1;
	int autosave_preset = -1;
	int autosave_count = 0;
	bool autosave_nudged = false;
	QTimer autosave_timer;
	QTimer delayed_recall_timer;
	int delayed_recall_preset = -1;
	QTimer position_timer;
	int position_capture_preset = -1;
	QVariantMap position_last;
	QVariantMap position_first;
	bool position_changed = false;
	int position_tries = 0;
	/* Fade to black around a move of a live camera */
	bool fade_enabled = false;
	int fade_ms = 500;
	int fade_timeout_ms = 2000;
	int fade_state = 0;      /* 0 idle, 1 fading out, 2 black and moving, 3 fading in */
	double fade_level = 0.0; /* 0 = picture, 1 = black */
	int fade_pending_preset = -1;
	QTimer fade_anim_timer;
	QTimer fade_safety_timer;
	qint64 fade_anim_start = 0;
	void fadeStep();
	void fadeIn();
	void setFadeLevel(double level);
	bool sourceIsLive() const;
	void doPresetRecall(int preset_id);
	void userMoved(bool moving);
	void startPositionCapture(int preset_id);
	void applyPresetLut(int preset_id, const QString &old_preset_lut = QString());
	void updateLutConfig(const QString &filter_name, const QString &default_path);
	void onAutosaveTimeout();
	void onPositionTimer();

	/* Calibration lease (Phase 3). setCalibrationLeased(true) stops
	 * autosave_timer and delayed_recall_timer (a scene move already
	 * waiting is dropped) and emits calibrationLeaseChanged */
	friend class CalibLease;
	bool calib_leased = false;
	void setCalibrationLeased(bool leased);
	/* setPictureValueConfirmed() calls still waiting, one per key (the
	 * waiters are children of this device, see ptz-device-calib.cpp) */
	QMap<QString, QPointer<QObject>> pic_set_waiters;

	/* Automatic framing (src/ptz-device-framing.cpp, hooks in
	 * ptz-device-hall.cpp): see the public section below */
	std::function<int(int preset_id)> framing_hold_hook;
	bool framing_hold = false;
	qint64 last_manual_move_ms = 0;
	QString framing_units_json;
	/* onPositionTimer(): asks the hook whether to hold the black window;
	 * true = held (fade_safety_timer re-armed with budget + margin) */
	bool beginFramingHold(int preset_id);
	/* fadeIn() and the destructor: ends a hold, emits framingHoldEnded */
	void endFramingHold();

signals:
	void settingsChanged(OBSData settings);
	void connectionStatusChanged(bool connected);
	void presetRecalled(int preset_id);
	void moveFinished(int preset_id);
	void presetAutosaved(int preset_id);
	/* A picture refresh finished: every inquiry answered, or it timed out */
	void pictureRefreshed(quint64 epoch);
	/* The calibration lease was taken (true) or given back (false) */
	void calibrationLeaseChanged(bool leased);
	/* Automatic framing: the black-window hold ended for any reason
	 * (releaseFramingHold, fade_safety_timer, manual move -> fadeIn) */
	void framingHoldEnded();
	/* Automatic framing: the operator (or a proc-handler/websocket/joystick
	 * move) changed pan/tilt/zoom/focus speed or sent move_abs/move_rel.
	 * Emitted from userMoved(); framing moves never emit it */
	void manualMove(bool moving);

public:
	~PTZDevice();
	PTZDevice(OBSData config);
	uint32_t getId() const { return id; }

	void setObjectName(QString name);
	virtual QString description();
	bool isLive() const { return live; }
	void onSceneChanged();

	QString presetName(size_t id);
	void setPresetName(size_t id, QString name);

	/**
	 * do_update() method is to be implemented by each driver as the way
	 * to communicate movement commands to the camera. Since movement
	 * speed is cached in the generic model, the backend driver can
	 * throttle how many commands are actually sent to the device by
	 * arranging to call itself back at a later time
	 */
	virtual void do_update() = 0;

	/** Movement Methods
	 * All movement commands are normalized to floating point ranges of
	 * -1.0 to 1.0, or 0.0 to 1.0, as listed below.
	 *
	 * Drive commands. Starts a continuous move of the camera that
	 * continues until told to stop, or the far limit of the camera is
	 * reached. Values passed in are the speed of movement. 1.0 means full
	 * speed, and 0.0 means stop. (continuous movement)
	 * pantilt: range[-1.0, 1.0], positive for clockwise, move to up/right
	 * zoom: range[-1.0, 1.0], positive for TELE zoom
	 * focus: range[-1.0, 1.0], positive for near-end focus
	 *
	 * Relative position commands. Perform a specific distance relative to
	 * the current position of the camera. 1.0 == full range movement
	 * pantilt: range[-1.0, 1.0], positive for clockwise, move to up/right
	 * zoom: range[-1.0, 1.0], positive for tele zoom
	 * focus: range[-1.0, 1.0], positive for near-end focus
	 *
	 * Absolute position commands. A 1.0 magnitude value means full range
	 * of movement
	 * pantilt: range[-1.0, 1.0], positive for clockwise, move to up/right
	 * zoom: range[0.0, 1.0], 0.0 == wide angle, 1.0 == telephoto
	 * focus: range[0.0, 1.0], 0.0 == far focus, 1.0 == near focus
	 */
protected slots:
	void stop();
	void pantilt(double pan, double tilt);
	virtual void pantilt_rel(double pan, double tilt)
	{
		Q_UNUSED(pan);
		Q_UNUSED(tilt);
	}
	virtual void pantilt_abs(double pan, double tilt)
	{
		Q_UNUSED(pan);
		Q_UNUSED(tilt);
	}
	virtual void pantilt_home() {}
	/**
	 * pantilt_set_home(): record the camera's *current* pan/tilt/zoom as
	 * its new home position (so a later pantilt_home() returns here).
	 * Optional — drivers that don't implement it should leave the default
	 * empty body and return false from supportsSetHome(), so the UI can
	 * hide the action entirely instead of presenting a dead control.
	 */
	virtual void pantilt_set_home() {}
	virtual bool supportsSetHome() const { return false; }
	void zoom(double speed);
	virtual void zoom_abs(double pos) { Q_UNUSED(pos); };
	virtual void set_autofocus(bool enabled) { Q_UNUSED(enabled); };
	void focus(double speed);
	virtual void focus_abs(double pos) { Q_UNUSED(pos); }
	virtual void focus_onetouch() {}
	virtual void memory_set(int i) { Q_UNUSED(i); }
	virtual void memory_recall(int i) { Q_UNUSED(i); }
	virtual void memory_reset(int i) { Q_UNUSED(i); }

	/* Preset recall/save as seen by the user. These wrap memory_recall()
	 * and memory_set() with the hall additions (picture, LUT, autosave) */
	void presetRecallNow(int preset_id);
	void presetRecallDelayed(int preset_id, int delay_ms, bool add_transition);
	/* An immediate recall that did not come from this plugin's own UI
	 * (proc handler: PTZ Action sources, websocket, other plugins). Ignored
	 * while the calibration lease is held, otherwise presetRecallNow() */
	void presetRecallAutomatic(int preset_id);
	void presetSaveNow(int preset_id);

	void stop(calldata_t *) { QMetaObject::invokeMethod(this, "stop"); }
	void pantilt_home(calldata_t *) { QMetaObject::invokeMethod(this, "pantilt_home"); }
	void pantilt_set_home(calldata_t *) { QMetaObject::invokeMethod(this, "pantilt_set_home"); }
	void move(calldata_t *cd);
	void move_abs(calldata_t *cd);
	void move_rel(calldata_t *cd);
	virtual void get(calldata_t *cd) const;
	virtual void set(calldata_t *cd);
	void preset_save(calldata_t *cd);
	void preset_recall(calldata_t *cd);
	void preset_clear(calldata_t *cd);

public:
	virtual QAbstractListModel *presetModel() { return &m_presetsModel; }
	PTZPresetListModel *presets() { return &m_presetsModel; }

	/* Picture settings. Drivers that support them override the three
	 * virtual methods; values are the camera's raw codes. What the camera
	 * has confirmed (an inquiry reply or a completed set command) is kept
	 * in settings under "pic_<key>"; a value sent but not yet confirmed is
	 * pending. pictureValue()/currentPicture() return the confirmed value
	 * and fall back to the pending one.
	 *
	 * refreshPicture() asks the camera for every value. When all replies
	 * are in, or after a timeout, the picture epoch goes up and
	 * pictureRefreshed(epoch) is emitted. pictureUnanswered() then lists
	 * the controls whose value may be old because the refresh timed out
	 * before the camera answered them (empty when it finished in time). */
	virtual QList<PTZPictureControl> pictureControls() const { return {}; }
	virtual void setPictureValue(const QString &key, int value)
	{
		Q_UNUSED(key);
		Q_UNUSED(value);
	}
	virtual void refreshPicture() {}
	std::optional<int> pictureValue(const QString &key) const;
	std::optional<int> pendingPictureValue(const QString &key) const
	{
		auto it = pic_pending.constFind(key);
		if (it == pic_pending.cend())
			return std::nullopt;
		return *it;
	}
	quint64 pictureEpoch() const { return picture_epoch; }
	QStringList pictureUnanswered() const { return picture_unanswered; }
	QVariantMap currentPicture() const;
	void applyPicture(const QVariantMap &picture);
	QVariantMap hallProfile() const { return hall_profile; }
	void setHallProfile(const QVariantMap &profile) { hall_profile = profile; }
	/* The profile the camera should currently be in: the recalled preset's
	 * own picture when it remembers one, otherwise the hall profile */
	QVariantMap expectedPicture(QString *source = nullptr) const;
	QList<PTZPictureDrift> pictureDrift() const;

	/* ---- Phase 3: camera suggestions (src/ptz-device-calib.cpp) ----
	 *
	 * The camera-confirmed value only (settings "pic_<key>"), never the
	 * pending one; nullopt when the camera has not reported it */
	std::optional<int> confirmedPictureValue(const QString &key) const;
	/* The driver can set picture values AND confirm them, so the colour
	 * wizard may offer Apply. VISCA: true. USB/ONVIF/Pelco: false (their
	 * cards are step-by-step instructions) */
	virtual bool supportsPictureApply() const { return false; }
	/* Sends the one-push white balance trigger (VISCA 81 01 04 10 05 FF).
	 * The camera should be in its one-push WB mode first. Returns false if
	 * the driver has none. Completion is not reported: wait (~2 s), then
	 * refreshPicture() to read the resulting rgain/bgain */
	virtual bool triggerWhiteBalanceOnePush() { return false; }

	/* Result of setPictureValueConfirmed():
	 *  ok        the camera confirmed exactly `requested`
	 *  confirmed the camera's confirmed value at the end (nullopt: unknown)
	 * ok == false covers: refused up front (see below), the camera rejected
	 * it, no confirmation within the timeout, or it read back a different
	 * value. Nothing is put back here: reverting is the caller's job */
	using PictureSetCallback = std::function<void(bool ok, std::optional<int> confirmed)>;
	/* Sends one picture value and waits for the camera to confirm it
	 * (pending -> confirmed, via the set command completing and/or the
	 * read-back inquiry; if neither arrives within timeout_ms, one
	 * refreshPicture() is run and its epoch awaited, max another
	 * timeout_ms). Refused up front, callback(false, current) on the next
	 * event loop turn, when: !supportsPictureApply(), unknown key, the
	 * control is not readable (can't be verified), or !control.allows(value).
	 * The callback runs on the UI thread exactly once, unless `context` is
	 * destroyed first (then never). A second call for the same key while one
	 * is waiting finishes the first with ok=false.
	 * Never used for focus, zoom, pan/tilt or presets (picture keys only) */
	void setPictureValueConfirmed(const QString &key, int value, QObject *context, PictureSetCallback callback,
				      int timeout_ms = 3000);

	/* Calibration lease (src/color/calib-lease.hpp). While held:
	 *  - onAutosaveTimeout()/userMoved() do not autosave (timer stopped),
	 *  - preset_recall() from the proc handler (PTZ Action sources,
	 *    websocket, Stream Deck) and presetRecallDelayed() (scene-driven)
	 *    are ignored with a log line; the PTZ dock's own recalls (preset
	 *    list, hotkeys - which Stream Deck and websocket can trigger too)
	 *    and "Restore hall profile" are refused with a notice, because they
	 *    would move the camera off the card or change its picture under the
	 *    measurement; presetRecallNow() called directly (the colour
	 *    wizard's own moves) works,
	 *  - PTZControls::runDriftCheck() skips this device.
	 * Only CalibLease takes and gives back the lease */
	bool calibrationLeased() const { return calib_leased; }

	/* Per preset options */
	bool presetRemembersPicture(int preset_id);
	void setPresetRemembersPicture(int preset_id, bool remember);
	QString presetLut(int preset_id);
	void setPresetLut(int preset_id, const QString &path);
	bool presetAutosaveAllowed(int preset_id);
	void setPresetAutosaveAllowed(int preset_id, bool allowed);
	bool canUndoAutosave(int preset_id);
	void undoAutosave(int preset_id);
	int lastRecalledPreset() const { return last_recalled_preset; }

	/* Device-wide hall options */
	QString lutFilterName() const { return lut_filter_name; }
	QString lutDefaultPath() const { return lut_default_path; }
	void setLutDefaultPath(const QString &path);
	QString calibrateUrl() const { return calibrate_url; }
	QString colorModelDefaultJson() const { return color_model_default_json; }
	void setColorModelDefaultJson(const QString &json) { color_model_default_json = json; }
	QString colorChartQuadJson() const { return color_chart_quad_json; }
	void setColorChartQuadJson(const QString &json) { color_chart_quad_json = json; }
	bool autosaveEnabled() const { return autosave_enabled; }
	obs_source_t *findLutFilter() const; /* caller releases */
	/* Puts the current shot's colour fix on the camera again (Camera
	 * colour model or Apply LUT, never both); call after changing a saved
	 * fix */
	void reapplyColour() { applyPresetLut(last_recalled_preset); }
	/* Enabled stock Apply LUT filters on this camera holding a LUT picked
	 * by hand (not one this plugin loads per shot or as the default). Such
	 * a LUT applies to every shot and would stack on a Camera colour fix.
	 * With disable, they are turned off. Returns their names */
	QStringList handPickedLutFilters(bool disable);

	/* Raw camera position, used to undo an autosave. Drivers that can
	 * read their position back override these */
	virtual QVariantMap currentPosition() const { return {}; }
	virtual void restorePosition(const QVariantMap &pos) { Q_UNUSED(pos); }
	virtual void requestPositionUpdate() {}

	/* ---- Automatic framing (src/framing/framing-controller.hpp) ----
	 *
	 * Fade state, read only. fadedToBlack(): the Program output of this
	 * camera is fully black (fade_state == 2 and fade_level >= 1) */
	bool fadeEnabled() const { return fade_enabled; }
	int fadeState() const { return fade_state; }
	double fadeLevel() const { return fade_level; }
	bool fadedToBlack() const { return fade_state == 2 && fade_level >= 1.0; }
	/* A preset move is still under way: fading out, or the position poll
	 * after a recall/save has not seen the camera settle yet */
	bool presetMoveInProgress() const { return fade_state == 1 || position_timer.isActive(); }
	/* When userMoved() last ran (ms since the epoch, 0 = never) */
	qint64 lastManualMoveMs() const { return last_manual_move_ms; }

	/* Black-window hold (path a). The hook is called by onPositionTimer()
	 * when the camera settled after a recall while fade_state == 2, in
	 * place of fadeIn(). It returns the budget in ms to keep the picture
	 * black (0 = fade in now, as before). On a hold the device re-arms
	 * fade_safety_timer with budget + FramingController::kSafetyMarginMs so
	 * the picture always comes back; fadeIn() (safety timer, manual move,
	 * releaseFramingHold) ends the hold and emits framingHoldEnded. One
	 * hook per device (the FramingController); an empty function removes it */
	void setFramingHoldHook(std::function<int(int preset_id)> hook) { framing_hold_hook = std::move(hook); }
	bool framingHoldActive() const { return framing_hold; }
	/* Ends the hold and fades in (no-op without a hold) */
	void releaseFramingHold();

	/* Framing moves: absolute move to raw driver units (as
	 * currentPosition() reports "pan_pos"/"tilt_pos"/"zoom_pos"). Never
	 * focus, not a manual move (no userMoved, no autosave), never touches
	 * the preset's stored position. Drivers without absolute position
	 * return false from supportsFramingMoves() (the feature is hidden).
	 * framingMoveTo returns false if it could not be sent */
	virtual bool supportsFramingMoves() const { return false; }
	virtual bool framingMoveTo(int pan, int tilt, std::optional<int> zoom)
	{
		Q_UNUSED(pan);
		Q_UNUSED(tilt);
		Q_UNUSED(zoom);
		return false;
	}
	/* Stops pan/tilt and zoom at once (not focus), without userMoved() */
	virtual void framingStop() {}

	/* Learned field-of-view units (FramingController), saved with the
	 * device config as "framing_units_json" */
	QString framingUnitsJson() const { return framing_units_json; }
	void setFramingUnitsJson(const QString &json) { framing_units_json = json; }

	bool isLocked() const { return locked; };
	bool isConnected() const { return connected; }
	void setLock(bool state) { locked = state; }
	bool pantiltChanged() const { return pantilt_changed; }
	bool zoomChanged() const { return zoom_changed; }
	bool focusChanged() const { return focus_changed; }

	/* Device configuration methods
	 * These match the pattern used by sources in OBS studio with the following methods:
	 * `getDefaults()`: loads OBSData with default values for the device
	 * `update()`: which informs the device of changes to the configuration
	 * `save()`: Make sure device configuration is written to an OBSData
	 */
	virtual void getDefaults(OBSData defaults) const;
	virtual void update(OBSData ptz_config);
	virtual void save(OBSData ptz_config) const;

	/* Properties describe how to display the settings in a GUI dialog */
	virtual obs_properties_t *get_obs_properties();
};
