/* Automatic framing - the per-camera controller and the plugin-wide manager
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Plugin load/unload, settings, controller attachment, JSON helpers, the
 * Program/Preview checks, the detector worker pool, and the per-camera
 * closed loop (capture, detect, test nudge, step, settle) for paths (a)
 * and (b). See framing-controller.hpp for the binding behaviour.
 */
#include "framing/framing-controller.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThreadPool>
#include <algorithm>
#include <cmath>

#include <obs-frontend-api.h>
#include <obs-module.h>

#include "color/calib-lease.hpp"
#include "color/color-filter.hpp"
#include "ptz-device.hpp"
#include "ptz-list-model.hpp"
#include "ptz.h"

namespace ptzframe {

/* ------------------------------------------------------------ helpers */

static bool scene_shows(obs_source_t *scene, obs_source_t *camera)
{
	return scene && camera && ptz_scene_is_source_active(scene, camera);
}

bool cameraOnProgram(obs_source_t *camera)
{
	if (!camera)
		return true;
	OBSSourceAutoRelease program = obs_frontend_get_current_scene();
	if (!program)
		return true;
	if (scene_shows(program, camera))
		return true;
	/* During a transition both scenes are on screen */
	OBSSourceAutoRelease transition = obs_frontend_get_current_transition();
	if (transition) {
		OBSSourceAutoRelease a = obs_transition_get_source(transition, OBS_TRANSITION_SOURCE_A);
		OBSSourceAutoRelease b = obs_transition_get_source(transition, OBS_TRANSITION_SOURCE_B);
		if (scene_shows(a, camera) || scene_shows(b, camera))
			return true;
	}
	return false;
}

bool cameraInPreviewOnly(obs_source_t *camera)
{
	if (!camera || !obs_frontend_preview_program_mode_active())
		return false;
	OBSSourceAutoRelease preview = obs_frontend_get_current_preview_scene();
	return scene_shows(preview, camera) && !cameraOnProgram(camera);
}

static bool in_range(double v, double lo, double hi)
{
	return std::isfinite(v) && v >= lo && v <= hi;
}

std::optional<FramingRef> framingRefFromJson(const QString &json, bool *auto_on)
{
	if (auto_on)
		*auto_on = false;
	if (json.isEmpty())
		return std::nullopt;
	QJsonParseError err;
	QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject())
		return std::nullopt;
	QJsonObject o = doc.object();
	if (o.value("v").toInt(0) != 1)
		return std::nullopt;
	FramingRef r;
	r.cx = o.value("cx").toDouble(-1);
	r.cy = o.value("cy").toDouble(-1);
	r.h = o.value("h").toDouble(-1);
	r.subjects = o.value("subjects").toInt(1);
	r.group_cx = o.value("group_cx").toDouble(r.cx);
	r.group_cy = o.value("group_cy").toDouble(r.cy);
	r.group_w = o.value("group_w").toDouble(0.0);
	r.aspect = o.value("aspect").toDouble(16.0 / 9.0);
	if (!in_range(r.cx, -0.5, 1.5) || !in_range(r.cy, -0.5, 1.5) || !in_range(r.h, 0.005, 1.0) || r.subjects < 1 ||
	    !in_range(r.group_cx, -0.5, 1.5) || !in_range(r.group_cy, -0.5, 1.5) || !in_range(r.group_w, 0.0, 2.0) ||
	    !in_range(r.aspect, 0.1, 10.0))
		return std::nullopt;
	if (auto_on)
		*auto_on = o.value("auto").toBool(true);
	return r;
}

QString framingRefToJson(const FramingRef &ref, bool auto_on)
{
	QJsonObject o;
	o["v"] = 1;
	o["auto"] = auto_on;
	o["cx"] = ref.cx;
	o["cy"] = ref.cy;
	o["h"] = ref.h;
	o["subjects"] = ref.subjects;
	o["group_cx"] = ref.group_cx;
	o["group_cy"] = ref.group_cy;
	o["group_w"] = ref.group_w;
	o["aspect"] = ref.aspect;
	return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

UnitsModel unitsFromJson(const QString &json)
{
	UnitsModel m;
	QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
	if (!doc.isObject() || doc.object().value("v").toInt(0) != 1)
		return m;
	QJsonObject o = doc.object();
	double zpl = o.value("zoom_per_log").toDouble(0.0);
	m.zoom_per_log = std::isfinite(zpl) ? zpl : 0.0;
	const QJsonArray samples = o.value("samples").toArray();
	for (const QJsonValue v : samples) {
		QJsonObject s = v.toObject();
		UnitsSample u;
		u.zoom = s.value("zoom").toInt(0);
		u.pan_per_frac = s.value("pan_per_frac").toDouble(0.0);
		u.tilt_per_frac = s.value("tilt_per_frac").toDouble(0.0);
		if (std::isfinite(u.pan_per_frac) && std::isfinite(u.tilt_per_frac))
			m.add(u);
	}
	return m;
}

QString unitsToJson(const UnitsModel &units)
{
	QJsonObject o;
	o["v"] = 1;
	o["zoom_per_log"] = units.zoom_per_log;
	QJsonArray arr;
	for (const auto &s : units.samples()) {
		QJsonObject j;
		j["zoom"] = s.zoom;
		j["pan_per_frac"] = s.pan_per_frac;
		j["tilt_per_frac"] = s.tilt_per_frac;
		arr.append(j);
	}
	o["samples"] = arr;
	return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

/* ------------------------------------------------------------ controller */

static qint64 now_ms()
{
	return QDateTime::currentMSecsSinceEpoch();
}

FramingController::FramingController(PTZDevice *ptz) : QObject(ptz), m_ptz(ptz)
{
	m_budgetTimer.setSingleShot(true);
	m_recheckTimer.setSingleShot(true);
	m_settleTimer.setInterval(kSettlePollMs);
	connect(&m_budgetTimer, &QTimer::timeout, this, &FramingController::onBudgetTimeout);
	connect(&m_settleTimer, &QTimer::timeout, this, &FramingController::pollSettle);
	connect(&m_recheckTimer, &QTimer::timeout, this, &FramingController::onRecheck);
	loadUnits();
	if (ptz) {
		ptz->setFramingHoldHook([this](int preset_id) { return onHoldRequested(preset_id); });
		connect(ptz, &PTZDevice::presetRecalled, this, &FramingController::onPresetRecalled);
		connect(ptz, &PTZDevice::moveFinished, this, &FramingController::onMoveFinished);
		connect(ptz, &PTZDevice::manualMove, this, &FramingController::onManualMove);
		connect(ptz, &PTZDevice::framingHoldEnded, this, &FramingController::onHoldEnded);
		m_recallPreset = ptz->lastRecalledPreset();
		OBSSourceAutoRelease source = cameraSource();
		m_wasInPreview = cameraInPreviewOnly(source);
	}
	onSettingsChanged();
}

FramingController::~FramingController()
{
	m_job++;
	m_refJob++;
	if (m_ptz) {
		if (m_phase == Phase::Moving)
			m_ptz->framingStop();
		m_ptz->setFramingHoldHook({});
		m_ptz->releaseFramingHold();
	}
}

bool FramingController::deviceSupported(const PTZDevice *ptz)
{
	return ptz && ptz->supportsFramingMoves();
}

bool FramingController::active() const
{
	FramingManager *mgr = FramingManager::instance();
	return mgr && mgr->modelLoaded() && mgr->settings().enabled && deviceSupported(m_ptz);
}

PTZDevice *FramingController::device() const
{
	return m_ptz.data();
}

QString FramingController::logName() const
{
	return m_ptz ? m_ptz->objectName() : QStringLiteral("?");
}

bool FramingController::saveReferenceFromCurrent(int preset_id)
{
	FramingManager *mgr = FramingManager::instance();
	if (!m_ptz || !mgr || !mgr->modelLoaded() || !deviceSupported(m_ptz) || preset_id < 0 ||
	    m_savingRefPreset >= 0 || m_phase != Phase::Idle)
		return false;
	OBSSourceAutoRelease source = cameraSource();
	if (!source)
		return false;
	OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
	if (!filter)
		return false;
	/* No automatic correction for this shot until the reference is in */
	m_recheckTimer.stop();
	m_savingRefPreset = preset_id;
	const quint64 gen = ++m_refJob;
	QPointer<FramingController> self(this);
	auto fail = [this, preset_id]() {
		m_savingRefPreset = -1;
		blog(LOG_INFO, "[framing/%s] preset %d: no usable face, framing not saved", QT_TO_UTF8(logName()),
		     preset_id);
		emit referenceSaved(preset_id, false, QString::fromUtf8(obs_module_text("PTZ.Framing.SaveFailed")));
	};
	ptz_color_filter_request_capture(filter, [self, gen, preset_id, fail](std::shared_ptr<CapturedFrame> frame) {
		if (!self || self->m_refJob != gen)
			return;
		FramingManager *m = FramingManager::instance();
		if (!frame || frame->width <= 0 || frame->height <= 0 || !m) {
			fail();
			return;
		}
		const double aspect = (double)frame->width / (double)frame->height;
		FramingController *c = self.data();
		m->detectAsync(std::move(frame), c, [c, gen, preset_id, aspect, fail](std::vector<Face> faces) {
			if (c->m_refJob != gen)
				return;
			auto ref = makeReference(faces, aspect, c->rulesParams());
			if (!ref || !c->m_ptz) {
				fail();
				return;
			}
			/* Only "framing_json": the preset's position (pos_json,
			 * camera memory) stays exactly as the operator saved it */
			QVariantMap map;
			map["framing_json"] = framingRefToJson(*ref, true);
			if (!c->m_ptz->presets()->updatePreset(preset_id, map)) {
				fail(); /* the preset was deleted meanwhile */
				return;
			}
			c->m_savingRefPreset = -1;
			if (preset_id == c->m_recallPreset)
				c->m_offAirDone = true; /* this is the standard now */
			blog(LOG_INFO,
			     "[framing/%s] preset %d: framing saved (face centre %.3f,%.3f height %.3f, %d subject(s))",
			     QT_TO_UTF8(c->logName()), preset_id, ref->cx, ref->cy, ref->h, ref->subjects);
			emit c->referenceSaved(preset_id, true,
					       QString::fromUtf8(obs_module_text("PTZ.Framing.Saved")));
			c->updateIdleStatus();
		});
	});
	return true;
}

void FramingController::clearReference(int preset_id)
{
	if (!m_ptz)
		return;
	if (preset_id == m_preset && m_phase != Phase::Idle)
		abortInternal("saved framing forgotten", true);
	QVariantMap m;
	m["framing_json"] = QString();
	m_ptz->presets()->updatePreset(preset_id, m);
	updateIdleStatus();
}

std::optional<FramingRef> FramingController::reference(int preset_id) const
{
	if (!m_ptz)
		return std::nullopt;
	return framingRefFromJson(m_ptz->presets()->presetProperty(preset_id, "framing_json").toString());
}

bool FramingController::hasReference(int preset_id) const
{
	return reference(preset_id).has_value();
}

bool FramingController::autoFrameShot(int preset_id) const
{
	if (!m_ptz)
		return false;
	bool on = false;
	auto ref = framingRefFromJson(m_ptz->presets()->presetProperty(preset_id, "framing_json").toString(), &on);
	return ref && on;
}

void FramingController::setAutoFrameShot(int preset_id, bool on)
{
	auto ref = reference(preset_id);
	if (!m_ptz || !ref)
		return;
	if (!on && preset_id == m_preset && m_phase != Phase::Idle)
		abortInternal("auto-framing turned off for this shot", true);
	QVariantMap m;
	m["framing_json"] = framingRefToJson(*ref, on);
	m_ptz->presets()->updatePreset(preset_id, m);
	updateIdleStatus();
}

QString FramingController::statusText() const
{
	const char *key = "PTZ.Framing.Status.Off";
	switch (m_status) {
	case Status::Off:
		key = "PTZ.Framing.Status.Off";
		break;
	case Status::Ready:
		key = "PTZ.Framing.Status.Ready";
		break;
	case Status::NoStandard:
		key = "PTZ.Framing.Status.NoStandard";
		break;
	case Status::ShotOff:
		key = "PTZ.Framing.Status.ShotOff";
		break;
	case Status::Waiting:
		key = "PTZ.Framing.Status.Waiting";
		break;
	case Status::Working:
		key = "PTZ.Framing.Status.Working";
		break;
	case Status::LinedUp:
		key = "PTZ.Framing.Status.LinedUp";
		break;
	case Status::LimitReached:
		key = "PTZ.Framing.Status.LimitReached";
		break;
	case Status::OutOfTime:
		key = "PTZ.Framing.Status.OutOfTime";
		break;
	case Status::NoFace:
		key = "PTZ.Framing.Status.NoFace";
		break;
	case Status::Unclear:
		key = "PTZ.Framing.Status.Unclear";
		break;
	case Status::Ambiguous:
		key = "PTZ.Framing.Status.Ambiguous";
		break;
	case Status::NeedsFade:
		key = "PTZ.Framing.Status.NeedsFade";
		break;
	case Status::OnAir:
		key = "PTZ.Framing.Status.OnAir";
		break;
	case Status::PausedColour:
		key = "PTZ.Framing.Status.PausedColour";
		break;
	case Status::PausedManual:
		key = "PTZ.Framing.Status.PausedManual";
		break;
	case Status::NoPicture:
		key = "PTZ.Framing.Status.NoPicture";
		break;
	case Status::Failed:
		key = "PTZ.Framing.Status.Failed";
		break;
	}
	return QString::fromUtf8(obs_module_text(key));
}

FramingController::Status FramingController::statusForOutcome(Outcome o)
{
	switch (o) {
	case Outcome::LinedUp:
		return Status::LinedUp;
	case Outcome::NoFace:
		return Status::NoFace;
	case Outcome::Ambiguous:
		return Status::Ambiguous;
	case Outcome::NoStandard:
		return Status::NoStandard;
	case Outcome::FaceTooSmall:
	case Outcome::LowConfidence:
	case Outcome::Move:
		break;
	}
	return Status::Unclear;
}

void FramingController::abort(const char *why)
{
	m_recheckTimer.stop();
	abortInternal(why, true);
}

void FramingController::abortInternal(const char *why, bool stop_camera)
{
	m_budgetTimer.stop();
	m_settleTimer.stop();
	m_job++;
	const bool moving = m_phase == Phase::Moving;
	const bool was_running = m_phase != Phase::Idle;
	/* Idle before anything that can call back (framingHoldEnded) */
	m_phase = Phase::Idle;
	const Path path = m_path;
	m_path = Path::None;
	m_probing = false;
	if (m_ptz && stop_camera && moving)
		m_ptz->framingStop();
	if (was_running)
		blog(LOG_INFO, "[framing/%s] preset %d: stopped (%s)%s", QT_TO_UTF8(logName()), m_preset,
		     why ? why : "", moving && stop_camera ? ", camera stopped" : "");
	if (path == Path::BlackWindow && m_ptz)
		m_ptz->releaseFramingHold();
}

void FramingController::forgetUnits()
{
	m_units.clear();
	m_units.zoom_per_log = 0.0;
	saveUnits();
	blog(LOG_INFO, "[framing/%s] learned camera units forgotten", QT_TO_UTF8(logName()));
}

void FramingController::onSettingsChanged()
{
	if (!active()) {
		if (m_phase != Phase::Idle)
			abort("auto-framing turned off");
		m_recheckTimer.stop();
		setStatus(Status::Off);
		return;
	}
	/* The capture comes from the Camera colour filter: keep it first, so
	 * it sees the camera picture above "PTZ move fade". Only add it to a
	 * camera that can actually be lined up (a saved framing, or general
	 * rules); one already there is just kept first */
	OBSSourceAutoRelease source = cameraSource();
	if (source) {
		OBSSourceAutoRelease existing = ptz_color_filter_find(source);
		if (existing || anyShotStandard()) {
			OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
		}
	}
	updateIdleStatus();
}

void FramingController::onFrontendSceneChanged()
{
	if (!m_ptz)
		return;
	OBSSourceAutoRelease source = cameraSource();
	/* Rule (c), path b: going to Program mid-adjustment stops at once */
	if (m_path == Path::OffAir && m_phase != Phase::Idle && cameraOnProgram(source)) {
		abortInternal("camera went on air", true);
		setStatus(Status::OnAir);
	}
	/* Studio Mode: the camera just appeared in Preview (not Program):
	 * line it up before it goes live */
	const bool in_preview = cameraInPreviewOnly(source);
	if (in_preview && !m_wasInPreview && active()) {
		m_offAirDone = false;
		m_offAirTries = 0;
		const quint64 gen = m_job;
		QTimer::singleShot(kPictureLagMs, this, [this, gen]() {
			if (gen == m_job && m_phase == Phase::Idle)
				tryOffAir(currentShot());
		});
	}
	m_wasInPreview = in_preview;
	if (m_phase == Phase::Idle && cameraOnProgram(source))
		m_recheckTimer.stop();
}

bool FramingController::anyShotStandard() const
{
	if (!m_ptz)
		return false;
	FramingManager *mgr = FramingManager::instance();
	if (mgr && mgr->settings().general_rules)
		return true;
	PTZPresetListModel *presets = m_ptz->presets();
	for (int row = 0; row < presets->rowCount(); row++) {
		const int id = presets->getPresetId(presets->index(row, 0));
		if (id >= 0 && hasReference(id))
			return true;
	}
	return false;
}

int FramingController::currentShot() const
{
	if (m_recallPreset >= 0)
		return m_recallPreset;
	return m_ptz ? m_ptz->lastRecalledPreset() : -1;
}

void FramingController::onPresetRecalled(int preset_id)
{
	/* The recall's own command replaced any framing move: no stop */
	if (m_phase != Phase::Idle)
		abortInternal("another shot was picked", false);
	m_recheckTimer.stop();
	m_recallPreset = preset_id;
	m_recallMs = now_ms();
	m_recallPending = true;
	m_hookConsulted = false;
	m_offAirDone = false;
	m_offAirTries = 0;
	m_haveShotStart = false;
	m_preset = preset_id;
	updateIdleStatus();
}

int FramingController::onHoldRequested(int preset_id)
{
	/* Called from PTZDevice::onPositionTimer() right after moveFinished,
	 * with the live picture fully black. Never releases synchronously */
	m_hookConsulted = true;
	m_recallPending = false;
	if (!active() || !m_ptz)
		return 0;
	if (preset_id != m_recallPreset) {
		m_recallPreset = preset_id;
		m_haveShotStart = false;
	}
	std::optional<FramingRef> ref;
	Status why = Status::Ready;
	if (!shotStandard(preset_id, &ref, &why)) {
		setStatus(why);
		return 0;
	}
	if (m_savingRefPreset >= 0)
		return 0;
	if (pausedNow(&why)) {
		setStatus(why);
		return 0;
	}
	if (!m_ptz->fadedToBlack())
		return 0;
	RawPosition start;
	if (!readPosition(start)) {
		blog(LOG_INFO, "[framing/%s] preset %d: camera position unknown, not lining up", QT_TO_UTF8(logName()),
		     preset_id);
		setStatus(Status::Failed);
		return 0;
	}
	if (m_phase != Phase::Idle)
		abortInternal("new shot", true);
	FramingManager *mgr = FramingManager::instance();
	const int budget = std::clamp(mgr ? mgr->settings().budget_ms : 1500, 500, 3000);
	startShot(preset_id, Path::BlackWindow, start);
	m_budgetTimer.start(budget);
	return budget;
}

void FramingController::onMoveFinished(int preset_id)
{
	/* Also emitted after a preset SAVE: only recalls are lined up */
	if (!m_recallPending || preset_id != m_recallPreset)
		return;
	m_recallPending = false;
	/* Emitted just before the hold hook: give path (a) the first go */
	const quint64 gen = m_job;
	QTimer::singleShot(kPictureLagMs, this, [this, gen, preset_id]() {
		if (gen == m_job && m_phase == Phase::Idle && preset_id == m_recallPreset)
			tryOffAir(preset_id);
	});
}

void FramingController::tryOffAir(int preset_id)
{
	if (!m_ptz || preset_id < 0 || m_phase != Phase::Idle || m_savingRefPreset >= 0 || m_offAirDone)
		return;
	if (!active()) {
		setStatus(Status::Off);
		return;
	}
	std::optional<FramingRef> ref;
	Status why = Status::Ready;
	if (!shotStandard(preset_id, &ref, &why)) {
		setStatus(why);
		return;
	}
	OBSSourceAutoRelease source = cameraSource();
	if (cameraOnProgram(source)) {
		/* Live: only path (a) may move it, inside the black window */
		if (!m_ptz->fadeEnabled())
			setStatus(Status::NeedsFade);
		else if (!m_hookConsulted)
			setStatus(Status::OnAir);
		return;
	}
	if (pausedNow(&why)) {
		setStatus(why);
		return;
	}
	RawPosition start;
	if (!readPosition(start)) {
		setStatus(Status::Failed);
		return;
	}
	m_offAirTries++;
	startShot(preset_id, Path::OffAir, start);
	m_budgetTimer.start(kOffAirAttemptMs);
}

void FramingController::onRecheck()
{
	if (m_phase != Phase::Idle || m_offAirDone)
		return;
	tryOffAir(currentShot());
}

void FramingController::startShot(int preset_id, Path path, const RawPosition &start)
{
	m_job++;
	m_recheckTimer.stop();
	m_preset = preset_id;
	m_path = path;
	m_probing = false;
	m_probeTries = 0;
	m_probeFace.reset();
	m_shotStartMs = now_ms();
	/* The caps count from the preset's own position, across every
	 * attempt after the same recall */
	if (!m_haveShotStart) {
		m_shotStart = start;
		m_haveShotStart = true;
	}
	loopBegin(m_loop, m_shotStart);
	m_lastTarget = start;
	m_phase = Phase::Capturing;
	setStatus(Status::Working);
	blog(LOG_INFO, "[framing/%s] preset %d: lining up (%s), position pan %d tilt %d zoom %d", QT_TO_UTF8(logName()),
	     preset_id, path == Path::BlackWindow ? "live, picture black" : "off air", start.pan, start.tilt,
	     start.zoom);
	scheduleFrame(kPictureLagMs);
}

void FramingController::scheduleFrame(int delay_ms)
{
	const quint64 gen = m_job;
	QTimer::singleShot(delay_ms, this, [this, gen]() {
		if (gen == m_job && m_phase == Phase::Capturing)
			requestFrame();
	});
}

void FramingController::requestFrame()
{
	if (!stillAllowed())
		return;
	OBSSourceAutoRelease source = cameraSource();
	OBSSourceAutoRelease filter = source ? ptz_color_filter_ensure_first(source) : nullptr;
	if (!filter) {
		finishShot(Status::NoPicture);
		return;
	}
	const quint64 gen = m_job;
	QPointer<FramingController> self(this);
	ptz_color_filter_request_capture(filter, [self, gen](std::shared_ptr<CapturedFrame> frame) {
		if (self && self->m_job == gen && self->m_phase == Phase::Capturing)
			self->onFrame(std::move(frame));
	});
}

void FramingController::onFrame(std::shared_ptr<CapturedFrame> frame)
{
	if (!frame || frame->width <= 0 || frame->height <= 0) {
		blog(LOG_INFO, "[framing/%s] preset %d: no picture from the camera", QT_TO_UTF8(logName()), m_preset);
		finishShot(Status::NoPicture);
		return;
	}
	if (!stillAllowed())
		return;
	FramingManager *mgr = FramingManager::instance();
	if (!mgr) {
		finishShot(Status::Failed);
		return;
	}
	m_aspect = (double)frame->width / (double)frame->height;
	m_phase = Phase::Detecting;
	const quint64 gen = m_job;
	mgr->detectAsync(std::move(frame), this,
			 [this, gen](std::vector<Face> faces) { onFaces(gen, std::move(faces)); });
}

void FramingController::onFaces(quint64 job, std::vector<Face> faces)
{
	if (job != m_job || m_phase != Phase::Detecting)
		return; /* stale */
	if (!stillAllowed())
		return;
	RawPosition pos;
	if (!readPosition(pos)) {
		finishShot(Status::Failed);
		return;
	}
	std::optional<FramingRef> ref;
	Status why = Status::Ready;
	if (!shotStandard(m_preset, &ref, &why)) {
		finishShot(why);
		return;
	}
	const RulesParams p = rulesParams();
	const Correction c = computeCorrection(faces, ref ? &*ref : nullptr, p);
	blog(LOG_DEBUG, "[framing/%s] preset %d: %zu face(s), %s: %s", QT_TO_UTF8(logName()), m_preset, faces.size(),
	     outcomeName(c.outcome), c.reason.c_str());

	if (m_probing) {
		/* Learn the camera's units from the probe move */
		m_probing = false;
		const int dpan = pos.pan - m_probeFrom.pan;
		const int dtilt = pos.tilt - m_probeFrom.tilt;
		if (dpan == 0 && dtilt == 0) {
			blog(LOG_INFO, "[framing/%s] preset %d: the camera did not move for the test nudge",
			     QT_TO_UTF8(logName()), m_preset);
			finishShot(Status::Failed);
			return;
		}
		if (c.subject && m_probeFace) {
			auto s = learnFromProbe(pos.has_zoom ? pos.zoom : 0, dpan, dtilt,
						(double)c.subject->cx() - (double)m_probeFace->cx(),
						(double)c.subject->cy() - (double)m_probeFace->cy());
			if (s) {
				m_units.add(*s);
				saveUnits();
				blog(LOG_INFO,
				     "[framing/%s] learned camera units at zoom %d: pan %.1f, tilt %.1f per frame",
				     QT_TO_UTF8(logName()), s->zoom, s->pan_per_frac, s->tilt_per_frac);
			}
		}
	} else if (m_loop.moved) {
		/* Every correction move also measures the units */
		if (auto s = loopLearnUnits(m_loop, c, pos); s && m_units.consistent(*s)) {
			m_units.add(*s);
			saveUnits();
		}
		if (auto z = loopLearnZoom(m_loop, c, pos)) {
			m_units.zoom_per_log = *z;
			saveUnits();
		}
	}

	const LoopNext next = loopNext(m_loop, c, p);
	switch (next) {
	case LoopNext::Step:
		step(c, pos);
		return;
	case LoopNext::LinedUp:
		finishShot(Status::LinedUp);
		return;
	case LoopNext::LeftAsIs:
		finishShot(statusForOutcome(c.outcome));
		return;
	case LoopNext::WrongWay:
		blog(LOG_INFO,
		     "[framing/%s] preset %d: the camera moved the wrong way (picture flipped?): "
		     "forgetting what was learned",
		     QT_TO_UTF8(logName()), m_preset);
		forgetUnits();
		finishShot(Status::LimitReached);
		return;
	case LoopNext::NotImproving:
	case LoopNext::IterationsUsed:
		blog(LOG_INFO, "[framing/%s] preset %d: %s, left as close as it got", QT_TO_UTF8(logName()), m_preset,
		     loopNextName(next));
		finishShot(Status::LimitReached);
		return;
	}
}

void FramingController::step(const Correction &c, const RawPosition &pos)
{
	const RulesParams p = rulesParams();
	const UnitsSample units = unitsFor(pos);
	auto known = m_units.at(pos.has_zoom ? pos.zoom : 0);
	const bool need_pan = std::fabs(c.dx) >= p.deadband;
	const bool need_tilt = std::fabs(c.dy) >= p.deadband;
	if ((need_pan && (!known || known->pan_per_frac == 0.0)) ||
	    (need_tilt && (!known || known->tilt_per_frac == 0.0))) {
		probe(c, pos);
		return;
	}
	UnitsSample plan_units = known ? *known : UnitsSample();
	const double zpl = zoomPerLog();
	auto planned = planStep(c, pos, m_shotStart, plan_units, zpl, p);
	if (!planned) {
		finishShot(Status::LimitReached);
		return;
	}
	RawPosition target = planned->target;
	if (!planned->move_zoom)
		target.zoom = pos.zoom;
	const bool clamped = clampToCaps(target, units, zpl, p) || planned->clamped;
	if (target.pan == pos.pan && target.tilt == pos.tilt && (!planned->move_zoom || target.zoom == pos.zoom)) {
		finishShot(Status::LimitReached);
		return;
	}
	loopMoved(m_loop, c, pos, target);
	sendMove(pos, target, planned->move_zoom && target.zoom != pos.zoom, false, c.reason, clamped);
}

void FramingController::probe(const Correction &c, const RawPosition &pos)
{
	if (m_probeTries >= kMaxProbeTries) {
		blog(LOG_INFO, "[framing/%s] preset %d: could not measure how far the camera moves, left as it is",
		     QT_TO_UTF8(logName()), m_preset);
		finishShot(Status::Unclear);
		return;
	}
	const RulesParams p = rulesParams();
	auto known = m_units.at(pos.has_zoom ? pos.zoom : 0);
	const UnitsSample guess = guessUnits(pos.has_zoom ? pos.zoom : 0, m_aspect);
	const double scale = kProbeFrac * (double)(1 << m_probeTries);
	const bool probe_pan = std::fabs(c.dx) >= p.deadband && (!known || known->pan_per_frac == 0.0);
	const bool probe_tilt = std::fabs(c.dy) >= p.deadband && (!known || known->tilt_per_frac == 0.0);
	/* Towards the standard if the guessed direction is right */
	auto sgn = [](double v) {
		return v < 0.0 ? -1.0 : 1.0;
	};
	RawPosition target = pos;
	if (probe_pan)
		target.pan = pos.pan + (int)std::lround(sgn(c.dx) * scale * guess.pan_per_frac);
	if (probe_tilt)
		target.tilt = pos.tilt + (int)std::lround(sgn(c.dy) * scale * guess.tilt_per_frac);
	const bool clamped = clampToCaps(target, unitsFor(pos), zoomPerLog(), p);
	if (target.pan == pos.pan && target.tilt == pos.tilt) {
		finishShot(Status::LimitReached);
		return;
	}
	m_probeTries++;
	m_probing = true;
	m_probeFace = c.subject;
	m_probeFrom = pos;
	sendMove(pos, target, false, true, "test nudge to measure the camera", clamped);
}

void FramingController::sendMove(const RawPosition &from, const RawPosition &target_in, bool move_zoom, bool probing,
				 const std::string &why, bool clamped)
{
	if (!stillAllowed())
		return;
	if (!mayMoveNow()) { /* stillAllowed checks it too: belt and braces */
		abortInternal("camera is on air", false);
		setStatus(Status::OnAir);
		return;
	}
	if (m_path == Path::BlackWindow && m_budgetTimer.remainingTime() < kMinMoveMs) {
		finishShot(Status::OutOfTime);
		return;
	}
	/* Defence in depth: the caps once more, right before the camera */
	RawPosition target = target_in;
	const RulesParams p = rulesParams();
	clamped = clampToCaps(target, unitsFor(from), zoomPerLog(), p) || clamped;
	const bool zoom_ok = move_zoom && target.has_zoom && from.has_zoom;
	if (!m_ptz->framingMoveTo(target.pan, target.tilt, zoom_ok ? std::optional<int>(target.zoom) : std::nullopt)) {
		finishShot(Status::Failed);
		return;
	}
	const int zoom_after = zoom_ok ? target.zoom : from.zoom;
	blog(LOG_INFO, "[framing/%s] preset %d %s: pan %d -> %d, tilt %d -> %d, zoom %d -> %d (%s)%s [%s]",
	     QT_TO_UTF8(logName()), m_preset, probing ? "test nudge" : "automatic move", from.pan, target.pan,
	     from.tilt, target.tilt, from.zoom, zoom_after, why.c_str(),
	     clamped ? ", limited to a small correction" : "",
	     m_path == Path::BlackWindow ? "live, picture black" : "off air");
	emit framingMoved(m_preset, from.pan, from.tilt, from.zoom, target.pan, target.tilt, zoom_after);
	m_moveFrom = from;
	m_lastTarget = target;
	m_lastTarget.zoom = zoom_after;
	m_moveZoom = zoom_ok;
	m_phase = Phase::Moving;
	m_settleStartMs = now_ms();
	m_haveSettlePrev = false;
	m_ptz->requestPositionUpdate();
	m_settleTimer.start();
}

void FramingController::pollSettle()
{
	if (m_phase != Phase::Moving) {
		m_settleTimer.stop();
		return;
	}
	if (!stillAllowed())
		return;
	RawPosition cur;
	const bool have = readPosition(cur);
	const qint64 elapsed = now_ms() - m_settleStartMs;
	bool settled = false;
	if (have && m_haveSettlePrev && positionSettled(m_settlePrev, cur)) {
		const bool near = std::abs(cur.pan - m_lastTarget.pan) <= kNearPanTilt &&
				  std::abs(cur.tilt - m_lastTarget.tilt) <= kNearPanTilt &&
				  (!m_moveZoom || std::abs(cur.zoom - m_lastTarget.zoom) <= kNearZoom);
		settled = near || elapsed >= kSettleMinMs;
	}
	if (!settled && elapsed >= kSettleTimeoutMs) {
		blog(LOG_INFO, "[framing/%s] preset %d: camera still reporting movement after %d ms, checking anyway",
		     QT_TO_UTF8(logName()), m_preset, kSettleTimeoutMs);
		settled = true;
	}
	if (settled) {
		m_settleTimer.stop();
		m_phase = Phase::Capturing;
		scheduleFrame(kPictureLagMs);
		return;
	}
	if (have) {
		m_settlePrev = cur;
		m_haveSettlePrev = true;
	}
	m_ptz->requestPositionUpdate();
}

void FramingController::onBudgetTimeout()
{
	if (m_phase == Phase::Idle)
		return;
	blog(LOG_INFO, "[framing/%s] preset %d: out of time", QT_TO_UTF8(logName()), m_preset);
	finishShot(Status::OutOfTime);
}

void FramingController::finishShot(Status s)
{
	m_budgetTimer.stop();
	m_settleTimer.stop();
	m_job++;
	const bool moving = m_phase == Phase::Moving;
	const bool was_running = m_phase != Phase::Idle;
	m_phase = Phase::Idle;
	const Path path = m_path;
	m_path = Path::None;
	m_probing = false;
	/* Only timeouts end a shot with a move in flight: it must not still be
	 * moving when the picture comes back */
	if (moving && m_ptz)
		m_ptz->framingStop();
	setStatus(s);
	if (was_running)
		blog(LOG_INFO, "[framing/%s] preset %d: %s after %d move(s), %lld ms", QT_TO_UTF8(logName()), m_preset,
		     QT_TO_UTF8(statusText()), m_loop.steps, (long long)(now_ms() - m_shotStartMs));
	if (path == Path::BlackWindow && m_ptz)
		m_ptz->releaseFramingHold();
	if (path == Path::OffAir) {
		switch (s) {
		case Status::LinedUp:
		case Status::LimitReached:
			m_offAirDone = true;
			break;
		case Status::NoFace:
		case Status::Unclear:
		case Status::Ambiguous:
		case Status::OutOfTime:
			/* Someone may still walk into the shot: look again later */
			if (m_offAirTries < kOffAirMaxTries)
				m_recheckTimer.start(kOffAirRecheckMs);
			break;
		default:
			break;
		}
	}
}

void FramingController::onManualMove(bool moving)
{
	Q_UNUSED(moving);
	m_recheckTimer.stop();
	/* The operator has taken this shot over: no more corrections until
	 * the next recall */
	m_offAirDone = true;
	/* The operator's adjusted position is the new base: later corrections
	 * (Studio Mode preview) are capped from here, never back towards the
	 * old shot */
	m_haveShotStart = false;
	if (m_phase != Phase::Idle) {
		/* Their own command replaced the framing move: no stop */
		abortInternal("camera moved by hand", false);
		setStatus(Status::PausedManual);
	}
}

void FramingController::onHoldEnded()
{
	if (m_path == Path::BlackWindow && m_phase != Phase::Idle) {
		abortInternal("picture faded back in", true);
		setStatus(Status::OutOfTime);
	}
}

bool FramingController::stillAllowed()
{
	if (!m_ptz || !active()) {
		abortInternal("auto-framing not available", true);
		setStatus(Status::Off);
		return false;
	}
	Status why = Status::Working;
	if (pausedNow(&why)) {
		abortInternal(why == Status::PausedColour   ? "camera colour is being set up"
			      : why == Status::PausedManual ? "camera moved by hand"
							    : "a preset move is under way",
			      why != Status::PausedManual);
		setStatus(why);
		return false;
	}
	if (m_path == Path::BlackWindow && !m_ptz->framingHoldActive()) {
		abortInternal("picture no longer held black", true);
		setStatus(Status::OutOfTime);
		return false;
	}
	if (!mayMoveNow()) {
		abortInternal("camera went on air", true);
		setStatus(Status::OnAir);
		return false;
	}
	return true;
}

bool FramingController::mayMoveNow() const
{
	if (!m_ptz)
		return false;
	if (m_path == Path::BlackWindow)
		return m_ptz->framingHoldActive() && m_ptz->fadedToBlack();
	OBSSourceAutoRelease source = cameraSource();
	return !cameraOnProgram(source);
}

bool FramingController::pausedNow(Status *why) const
{
	if (!m_ptz)
		return true;
	Status s = Status::Working;
	bool paused = false;
	const qint64 manual = m_ptz->lastManualMoveMs();
	if (CalibLease::leaseFor(m_ptz)) {
		s = Status::PausedColour;
		paused = true;
	} else if (manual && manual >= m_recallMs && now_ms() - manual < kManualGraceMs) {
		/* A move by hand BEFORE the recall does not count: the recall
		 * replaced it */
		s = Status::PausedManual;
		paused = true;
	} else if (m_ptz->presetMoveInProgress()) {
		s = Status::Waiting;
		paused = true;
	}
	if (why)
		*why = s;
	return paused;
}

bool FramingController::shotStandard(int preset_id, std::optional<FramingRef> *ref, Status *why) const
{
	if (ref)
		ref->reset();
	if (!m_ptz || preset_id < 0) {
		if (why)
			*why = Status::NoStandard;
		return false;
	}
	bool on = false;
	auto r = framingRefFromJson(m_ptz->presets()->presetProperty(preset_id, "framing_json").toString(), &on);
	if (r) {
		if (!on) {
			if (why)
				*why = Status::ShotOff;
			return false;
		}
		if (ref)
			*ref = r;
		return true;
	}
	FramingManager *mgr = FramingManager::instance();
	if (mgr && mgr->settings().general_rules)
		return true; /* nullopt = general rules */
	if (why)
		*why = Status::NoStandard;
	return false;
}

void FramingController::updateIdleStatus()
{
	if (!active()) {
		setStatus(Status::Off);
		return;
	}
	if (m_phase != Phase::Idle)
		return;
	std::optional<FramingRef> ref;
	Status why = Status::Ready;
	setStatus(shotStandard(currentShot(), &ref, &why) ? Status::Ready : why);
}

bool FramingController::readPosition(RawPosition &pos) const
{
	if (!m_ptz)
		return false;
	const QVariantMap m = m_ptz->currentPosition();
	if (!m.contains("pan_pos") || !m.contains("tilt_pos"))
		return false;
	pos.pan = m.value("pan_pos").toInt();
	pos.tilt = m.value("tilt_pos").toInt();
	pos.has_zoom = m.contains("zoom_pos");
	pos.zoom = pos.has_zoom ? m.value("zoom_pos").toInt() : 0;
	return true;
}

UnitsSample FramingController::guessUnits(int zoom, double aspect)
{
	/* Typical VISCA camera: ~14.4 pan/tilt units per degree, ~60 degree
	 * wide angle, ~20x optical over zoom 0..0x4000. Signs: panning right
	 * moves the subject left; tilting up moves it down. Only used for the
	 * first test nudge and the caps until the real units are learned */
	const double z = std::clamp((double)zoom / 16384.0, 0.0, 1.0);
	const double hfov = 60.0 / std::pow(20.0, z);
	const double a = (std::isfinite(aspect) && aspect > 0.1) ? aspect : 16.0 / 9.0;
	UnitsSample u;
	u.zoom = zoom;
	u.pan_per_frac = -hfov * 14.4;
	u.tilt_per_frac = hfov / a * 14.4;
	return u;
}

UnitsSample FramingController::unitsFor(const RawPosition &pos, bool *learned) const
{
	const int zoom = pos.has_zoom ? pos.zoom : 0;
	UnitsSample u = guessUnits(zoom, m_aspect);
	auto known = m_units.at(zoom);
	if (learned)
		*learned = known.has_value();
	if (known) {
		if (known->pan_per_frac != 0.0)
			u.pan_per_frac = known->pan_per_frac;
		if (known->tilt_per_frac != 0.0)
			u.tilt_per_frac = known->tilt_per_frac;
	}
	return u;
}

double FramingController::zoomPerLog() const
{
	return m_units.zoom_per_log != 0.0 ? m_units.zoom_per_log : kDefaultViscaZoomPerLog;
}

bool FramingController::clampToCaps(RawPosition &target, const UnitsSample &units, double zoom_per_log,
				    const RulesParams &p) const
{
	bool clamped = false;
	auto clampAxis = [&clamped](int &v, int start, double cap) {
		if (!std::isfinite(cap))
			return;
		const int c = (int)std::floor(std::max(0.0, cap) + 1e-9);
		const int lo = start - c, hi = start + c;
		if (v < lo) {
			v = lo;
			clamped = true;
		} else if (v > hi) {
			v = hi;
			clamped = true;
		}
	};
	clampAxis(target.pan, m_shotStart.pan, p.max_pan_frac * std::fabs(units.pan_per_frac));
	clampAxis(target.tilt, m_shotStart.tilt, p.max_tilt_frac * std::fabs(units.tilt_per_frac));
	if (target.has_zoom && m_shotStart.has_zoom) {
		clampAxis(target.zoom, m_shotStart.zoom,
			  std::log(1.0 + std::max(0.0, p.max_zoom_change)) * std::fabs(zoom_per_log));
		if (target.zoom < 0) {
			target.zoom = 0;
			clamped = true;
		}
	}
	return clamped;
}

void FramingController::setStatus(Status s)
{
	if (s == m_status)
		return;
	m_status = s;
	emit statusChanged(s, statusText());
}

obs_source_t *FramingController::cameraSource() const
{
	if (!m_ptz)
		return nullptr;
	return obs_get_source_by_name(QT_TO_UTF8(m_ptz->objectName()));
}

RulesParams FramingController::rulesParams() const
{
	return RulesParams();
}

void FramingController::loadUnits()
{
	if (m_ptz)
		m_units = unitsFromJson(m_ptz->framingUnitsJson());
}

void FramingController::saveUnits()
{
	if (m_ptz)
		m_ptz->setFramingUnitsJson(unitsToJson(m_units));
}

/* ------------------------------------------------------------ manager */

static FramingManager *g_manager = nullptr;

FramingManager *FramingManager::instance()
{
	return g_manager;
}

FramingManager::FramingManager() : m_pool(new QThreadPool(this))
{
	m_pool->setMaxThreadCount(1);
	char *path = obs_module_file("models/yunet.bin");
	if (!path || !m_detector.load(path))
		blog(LOG_INFO, "Auto-framing unavailable: %s",
		     path ? m_detector.lastError().c_str() : "models/yunet.bin not found");
	bfree(path);
}

FramingManager::~FramingManager()
{
	m_pool->waitForDone();
}

void FramingManager::load()
{
	if (g_manager)
		return;
	g_manager = new FramingManager();
	/* Queued: PTZListModel::add() runs inside the PTZDevice base
	 * constructor, before the driver's overrides (supportsFramingMoves)
	 * and its config (framing_units_json) are in place */
	connect(&ptzDeviceList, &QAbstractItemModel::rowsInserted, g_manager, &FramingManager::attachAll,
		Qt::QueuedConnection);
	connect(&ptzDeviceList, &QAbstractItemModel::modelReset, g_manager, &FramingManager::attachAll,
		Qt::QueuedConnection);
	obs_frontend_add_event_callback(&FramingManager::onFrontendEvent, g_manager);
	g_manager->attachAll();
}

void FramingManager::unload()
{
	if (!g_manager)
		return;
	obs_frontend_remove_event_callback(&FramingManager::onFrontendEvent, g_manager);
	/* Each controller stops, gives the black window back (fade in) and
	 * removes its hook from the device */
	for (const auto &name : ptzDeviceList.getDeviceNames()) {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (auto *c = g_manager->controllerFor(ptz)) {
			c->abort("plugin unloading");
			delete c;
		}
	}
	g_manager->m_pool->waitForDone();
	FramingManager *mgr = g_manager;
	g_manager = nullptr;
	delete mgr;
}

void FramingManager::onFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto *mgr = static_cast<FramingManager *>(data);
	switch (event) {
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
		for (const auto &name : ptzDeviceList.getDeviceNames()) {
			if (auto *c = mgr->controllerFor(ptzDeviceList.getDeviceByName(name)))
				c->onFrontendSceneChanged();
		}
		break;
	default:
		break;
	}
}

void FramingManager::attachAll()
{
	for (const auto &name : ptzDeviceList.getDeviceNames()) {
		PTZDevice *ptz = ptzDeviceList.getDeviceByName(name);
		if (!FramingController::deviceSupported(ptz) || controllerFor(ptz))
			continue;
		auto *c = new FramingController(ptz);
		connect(this, &FramingManager::settingsChanged, c, &FramingController::onSettingsChanged);
		emit controllerAttached(ptz, c);
	}
}

FramingController *FramingManager::controllerFor(const PTZDevice *ptz) const
{
	if (!ptz)
		return nullptr;
	return ptz->findChild<FramingController *>(QString(), Qt::FindDirectChildrenOnly);
}

void FramingManager::setEnabled(bool on)
{
	if (m_settings.enabled == on)
		return;
	m_settings.enabled = on;
	emit settingsChanged();
}

void FramingManager::setGeneralRules(bool on)
{
	if (m_settings.general_rules == on)
		return;
	m_settings.general_rules = on;
	emit settingsChanged();
}

void FramingManager::setBudgetMs(int ms)
{
	ms = std::clamp(ms, 500, 3000);
	if (m_settings.budget_ms == ms)
		return;
	m_settings.budget_ms = ms;
	emit settingsChanged();
}

void FramingManager::loadSettings(obs_data_t *config)
{
	if (!config)
		return;
	OBSDataAutoRelease f = obs_data_get_obj(config, "framing");
	FramingSettings s;
	if (f) {
		obs_data_set_default_bool(f, "enabled", true);
		obs_data_set_default_bool(f, "general_rules", false);
		obs_data_set_default_int(f, "budget_ms", 1500);
		s.enabled = obs_data_get_bool(f, "enabled");
		s.general_rules = obs_data_get_bool(f, "general_rules");
		s.budget_ms = (int)std::clamp<long long>(obs_data_get_int(f, "budget_ms"), 500, 3000);
	}
	m_settings = s;
	emit settingsChanged();
}

void FramingManager::saveSettings(obs_data_t *config) const
{
	if (!config)
		return;
	OBSDataAutoRelease f = obs_data_create();
	obs_data_set_bool(f, "enabled", m_settings.enabled);
	obs_data_set_bool(f, "general_rules", m_settings.general_rules);
	obs_data_set_int(f, "budget_ms", m_settings.budget_ms);
	obs_data_set_obj(config, "framing", f);
}

void FramingManager::detectAsync(std::shared_ptr<CapturedFrame> frame, QObject *context,
				 std::function<void(std::vector<Face>)> done, float min_score, int input_width)
{
	if (!frame || !context || !done)
		return;
	/* The QPointer is only read on the UI thread; the result is posted to
	 * the manager, which outlives every job (unload waits for the pool) */
	QPointer<QObject> ctx(context);
	const FaceDetector *det = &m_detector;
	FramingManager *self = this;
	m_pool->start([frame = std::move(frame), ctx, done = std::move(done), det, self, min_score, input_width]() {
		std::vector<Face> faces = det->detect(frame->view(), min_score, input_width);
		QMetaObject::invokeMethod(
			self,
			[ctx, done, faces = std::move(faces)]() mutable {
				if (ctx)
					done(std::move(faces));
			},
			Qt::QueuedConnection);
	});
}

} // namespace ptzframe

extern "C" void ptz_load_framing(void)
{
	ptzframe::FramingManager::load();
}

extern "C" void ptz_unload_framing(void)
{
	ptzframe::FramingManager::unload();
}
