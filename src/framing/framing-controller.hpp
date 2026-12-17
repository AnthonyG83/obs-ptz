/* Automatic framing - the per-camera controller and the plugin-wide manager
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Qt + OBS. Lines each shot (preset) up with its framing standard by itself
 * (no Apply button: a deliberate exception to the suggest-confirm rule, for
 * framing only). Detection: ptzframe::FaceDetector (face-detect.hpp), maths:
 * framing-rules.hpp. Frames: the off-air capture of the "Camera colour"
 * filter (ptz_color_filter_request_capture), which is FIRST on the source and
 * so sees the real camera picture even while "PTZ move fade" (added later,
 * so below it) blacks the output.
 *
 * ---------------------------------------------------------------- objects
 * FramingManager (one, created by ptz_load_framing() from obs_module_load,
 * destroyed by ptz_unload_framing() from obs_module_unload BEFORE
 * ptz_unload_color()/ptz_unload_devices()):
 *  - loads data/models/yunet.bin (obs_module_file("models/yunet.bin")) once;
 *    without it the feature is unavailable (controls hidden, one log line),
 *  - owns the global settings (PTZ dock config.json, see loadSettings),
 *  - owns the detector worker pool (QThreadPool, max 1 thread; QtConcurrent
 *    is not used) and waits for it on unload,
 *  - attaches one FramingController to every PTZDevice for which
 *    FramingController::deviceSupported() is true (watches ptzDeviceList
 *    rowsInserted / modelReset; the controller is a CHILD of the PTZDevice,
 *    so it dies with it; find it with FramingManager::controllerFor()).
 *
 * FramingController (one per supported camera, UI thread only).
 *
 * ---------------------------------------------------------------- storage
 *  global (PTZ dock config.json, key "framing", an object):
 *    "enabled"        bool, default true   (PTZ dock switch "Auto-framing")
 *    "general_rules"  bool, default false  ("Use general framing rules for
 *                                           other shots")
 *    "budget_ms"      int,  default 1500, clamped 500..3000 (time allowed
 *                                           while the live picture is black)
 *  per device (PTZDevice config, "framing_units_json"; see
 *    PTZDevice::framingUnitsJson()):
 *    {"v":1,"zoom_per_log":<double>,"samples":[{"zoom":<int>,
 *     "pan_per_frac":<double>,"tilt_per_frac":<double>}, ...]}
 *  per preset (preset property "framing_json", "" or absent = none):
 *    {"v":1,"auto":<bool>,"cx":..,"cy":..,"h":..,"subjects":<int>,
 *     "group_cx":..,"group_cy":..,"group_w":..,"aspect":..}
 *    "auto" = "Auto-frame this shot" (true when the reference is saved).
 *    Saving a reference NEVER touches the preset's position (pos_json,
 *    memory_set): the preset stays the operator's base shot and framing is
 *    re-applied after every recall.
 *
 * ---------------------------------------------------------------- when
 *  (a) MAIN PATH, live with fade. PTZDevice::onPositionTimer() calls the
 *      framing hold hook (PTZDevice::setFramingHoldHook, installed by the
 *      controller) when the camera has settled after a recall with
 *      fade_state == 2, instead of fadeIn(). The hook returns the budget in
 *      ms to hold the black window (0 = don't hold: fade in as before). It
 *      returns 0 when: feature off / no model, shot has no standard (and no
 *      general rules) or "auto" is off, CalibLease held, manual move within
 *      kManualGraceMs, or the picture is not fully black
 *      (PTZDevice::fadedToBlack()). While held the device re-arms
 *      fade_safety_timer with budget + kSafetyMarginMs, so the picture always
 *      comes back. The controller runs the closed loop and calls
 *      PTZDevice::releaseFramingHold() (-> fadeIn) when lined up, when the
 *      budget runs out (own QTimer, budget ms), on any failure, or on abort.
 *      PTZDevice::framingHoldEnded is emitted whenever the hold ends for any
 *      reason (release, safety timer, manual move -> fadeIn): the controller
 *      then stops at once (framingStop() if a move is in flight) and never
 *      moves again until the next trigger.
 *  (b) Camera NOT on Program: after a recall (PTZDevice::moveFinished) and,
 *      in Studio Mode, when the camera's source becomes visible in Preview
 *      but not Program (OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED /
 *      SCENE_CHANGED / TRANSITION_*). May re-check at most every
 *      kOffAirRecheckMs until within tolerance, then stops.
 *  (c) NEVER moves while the camera is visible on Program and not fully
 *      black. Before EVERY move: cameraOnProgram(source) must be false, or
 *      (path a) ptz->framingHoldActive() && ptz->fadedToBlack(). If the
 *      camera goes to Program mid-adjustment in path (b): framingStop() at
 *      once and stop. Live with fade disabled: does nothing, status
 *      NeedsFade.
 *  Paused (no detection, no moves) while: CalibLease::leaseFor(ptz),
 *      the operator moved by hand within kManualGraceMs
 *      (PTZDevice::manualMove / lastManualMoveMs()), a preset move is in
 *      progress (PTZDevice::presetMoveInProgress()).
 *
 * ---------------------------------------------------------------- loop
 *  per shot: shot_start = current raw position; up to
 *  RulesParams::max_iterations times: request capture -> detect (worker) ->
 *  computeCorrection -> (units unknown at this zoom: one probe move, see
 *  below) -> planStep -> PTZDevice::framingMoveTo -> wait to settle (poll
 *  requestPositionUpdate()/currentPosition() every 100 ms until two equal
 *  readings, or kSettleTimeoutMs) -> next iteration. Stops at LinedUp,
 *  a non-Move outcome (left as it is), planStep nullopt (cap reached),
 *  budget out, or abort. Every move is logged at LOG_INFO with
 *  before/after raw positions, the correction and the reason.
 *  Units probe: a pan of kProbeFrac of the field of view estimated from a
 *  default (or a tilt when pan is fine), measured with learnFromProbe();
 *  stored in the device's UnitsModel and persisted.
 *  Path (a) starts a move only while >= kMinMoveMs of the budget is left;
 *  a budget/safety timeout with a move in flight stops the camera first.
 *  Cameras that do not report their position are not lined up (status
 *  Failed): there is no speed-pulse fallback, because a pulse through the
 *  speed API would count as a manual move (userMoved: autosave, fade-in).
 *
 *  Detector input: the captured frame (<= 1280 wide) is given to
 *  FaceDetector::detect(view, 0.6f, 320) on the manager's worker pool; the
 *  CapturedFrame shared_ptr is moved into the job, the result is posted
 *  back to the controller with QMetaObject::invokeMethod (QPointer guard).
 *  The colour filter is put first with ptz_color_filter_ensure_first()
 *  whenever framing is enabled for the device (it is invisible with no
 *  model).
 */
#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <obs.h>
#include <obs-frontend-api.h>

#include "framing/face-detect.hpp"
#include "framing/framing-rules.hpp"

class PTZDevice;
class QThreadPool;
struct CapturedFrame;

namespace ptzframe {

/* ------------------------------------------------------------ helpers */

/* True when `camera` is visible in the Program output, including nested
 * scenes and groups (ptz_scene_is_source_active on the current program
 * scene). During a Studio Mode transition both the outgoing and incoming
 * scenes count as Program. Anything unknown (no frontend scene, null
 * camera) counts as live: returns true */
bool cameraOnProgram(obs_source_t *camera);
/* Studio Mode on, camera visible in the Preview scene and
 * !cameraOnProgram(camera) */
bool cameraInPreviewOnly(obs_source_t *camera);

/* "framing_json" <-> FramingRef. fromJson: nullopt on "" or anything
 * unreadable / out of range (cx, cy in -0.5..1.5, h in 0.005..1,
 * subjects >= 1). auto_on gets "auto" (default true) */
std::optional<FramingRef> framingRefFromJson(const QString &json, bool *auto_on = nullptr);
QString framingRefToJson(const FramingRef &ref, bool auto_on);
/* "framing_units_json" <-> UnitsModel. fromJson on bad input: empty model */
UnitsModel unitsFromJson(const QString &json);
QString unitsToJson(const UnitsModel &units);

/* Global settings (PTZ dock config.json, object "framing") */
struct FramingSettings {
	bool enabled = true;
	bool general_rules = false;
	int budget_ms = 1500; /* clamped to 500..3000 */
};

/* ------------------------------------------------------------ controller */

class FramingController : public QObject {
	Q_OBJECT

public:
	/* What the PTZ dock's status line shows; text via statusText() */
	enum class Status {
		Off,          /* global switch off: "Auto-framing is off" */
		Ready,        /* shot has a standard: lines up after each move */
		NoStandard,   /* shot has no saved framing (and no general rules) */
		ShotOff,      /* "Auto-frame this shot" is off for this shot */
		Waiting,      /* paused: preset move in progress */
		Working,      /* "Lining up…" */
		LinedUp,      /* "Lined up ✓" */
		LimitReached, /* cap reached: "Lined up as far as allowed" */
		OutOfTime,    /* budget ran out while black */
		NoFace,       /* "Couldn't find a face — left as it is" */
		Unclear,      /* face too small / low confidence */
		Ambiguous,    /* several similar faces */
		NeedsFade,    /* live, fade disabled */
		OnAir,        /* live, not black: waits for the next move */
		PausedColour, /* CalibLease held */
		PausedManual, /* operator moving by hand */
		NoPicture,    /* capture gave no frame */
		Failed,       /* camera did not answer / position unknown */
	};
	Q_ENUM(Status)

	static constexpr int kManualGraceMs = 3000;
	static constexpr int kSafetyMarginMs = 500;
	static constexpr int kOffAirRecheckMs = 2000;
	static constexpr int kSettleTimeoutMs = 1500;
	static constexpr double kProbeFrac = 0.04;
	/* Wait after the camera reports it stopped before taking the next
	 * picture (network cameras deliver frames a little late) */
	static constexpr int kPictureLagMs = 150;
	/* Path (b): one attempt may take this long; tries after a recall or
	 * after the camera appears in Preview */
	static constexpr int kOffAirAttemptMs = 10000;
	static constexpr int kOffAirMaxTries = 15;
	static constexpr int kSettlePollMs = 150;

	/* Parent = ptz. Installs the hold hook and connects to the device */
	explicit FramingController(PTZDevice *ptz);
	~FramingController() override; /* removes the hook, releases any hold */

	/* VISCA-family devices with readable position
	 * (PTZDevice::supportsFramingMoves()). USB/ONVIF/Pelco: false */
	static bool deviceSupported(const PTZDevice *ptz);

	PTZDevice *device() const;
	/* Supported, model loaded and global switch on */
	bool active() const;

	/* ---- UI API (PTZ dock) ---- */
	/* "This framing is right": captures a frame now, detects, makes a
	 * reference with makeReference() and stores it in the preset's
	 * "framing_json" with auto = true. Does NOT touch the preset's position.
	 * Asynchronous: false only if it cannot start (unsupported, no model,
	 * no such preset, already busy); result via referenceSaved() */
	bool saveReferenceFromCurrent(int preset_id);
	void clearReference(int preset_id);
	bool hasReference(int preset_id) const;
	std::optional<FramingRef> reference(int preset_id) const;
	/* "Auto-frame this shot" (stored as "auto" in framing_json; false
	 * when there is no reference) */
	bool autoFrameShot(int preset_id) const;
	void setAutoFrameShot(int preset_id, bool on);

	Status status() const { return m_status; }
	/* Plain operator sentence for status() (obs_module_text
	 * "PTZ.Framing.Status.*") */
	QString statusText() const;

	/* Stops at once: framingStop() if a framing move is in flight, cancels
	 * the loop, releases the black-window hold (fade in). why: log text */
	void abort(const char *why);

	/* Clears the learned units for this camera (settings "Forget") */
	void forgetUnits();

signals:
	void statusChanged(ptzframe::FramingController::Status status, const QString &text);
	void referenceSaved(int preset_id, bool ok, const QString &message);
	/* After each automatic move, for UI/tests: before/after raw positions */
	void framingMoved(int preset_id, int pan_before, int tilt_before, int zoom_before, int pan_after,
			  int tilt_after, int zoom_after);

public slots:
	/* From FramingManager: global settings or OBS scene/preview changed */
	void onSettingsChanged();
	void onFrontendSceneChanged();

private:
	enum class Phase { Idle, Capturing, Detecting, Moving };
	enum class Path { None, BlackWindow, OffAir };

	/* Path (a): a framing move is only started while at least this much
	 * of the budget is left (it must settle before the picture comes back) */
	static constexpr int kMinMoveMs = 400;
	/* Settled when two equal readings come in and the camera reached the
	 * target (within these raw units) or this long has passed */
	static constexpr int kNearPanTilt = 2;
	static constexpr int kNearZoom = 4;
	static constexpr int kSettleMinMs = 600;
	static constexpr int kMaxProbeTries = 2;

	/* PTZDevice hold hook (path a): budget ms or 0 */
	int onHoldRequested(int preset_id);
	void onMoveFinished(int preset_id); /* path b trigger */
	void onPresetRecalled(int preset_id);
	void onManualMove(bool moving);
	void onHoldEnded();
	void onBudgetTimeout();
	void onRecheck();
	void tryOffAir(int preset_id); /* path b: starts a shot if allowed */
	void startShot(int preset_id, Path path, const RawPosition &start);
	void scheduleFrame(int delay_ms);
	void requestFrame();
	void onFrame(std::shared_ptr<CapturedFrame> frame);
	void onFaces(quint64 job, std::vector<Face> faces);
	void step(const Correction &c, const RawPosition &pos);
	void probe(const Correction &c, const RawPosition &pos);
	void sendMove(const RawPosition &from, const RawPosition &target, bool move_zoom, bool probing,
		      const std::string &why, bool clamped);
	void pollSettle();
	void finishShot(Status s);
	/* Stops the loop. stop_camera: framingStop() if a framing move is in
	 * flight (not after a recall or a manual move: their own command
	 * already replaced the framing move, a stop would cancel it) */
	void abortInternal(const char *why, bool stop_camera);
	/* Before every frame, detection result and move: rule (c), pauses,
	 * hold still held. Ends the shot itself and returns false otherwise */
	bool stillAllowed();
	bool mayMoveNow() const; /* rule (c), checked before every move */
	bool pausedNow(Status *why) const;
	/* The shot's standard: true with *ref set (or nullopt = general
	 * rules); false with *why = NoStandard / ShotOff */
	bool shotStandard(int preset_id, std::optional<FramingRef> *ref, Status *why) const;
	/* Status while idle for the current shot (Ready / NoStandard / ...) */
	void updateIdleStatus();
	int currentShot() const;
	/* A saved framing on any shot, or general rules on */
	bool anyShotStandard() const;
	bool readPosition(RawPosition &pos) const;
	/* Units for planning/caps at `zoom`: learned, else guessUnits() */
	UnitsSample unitsFor(const RawPosition &pos, bool *learned = nullptr) const;
	double zoomPerLog() const;
	/* Defence in depth: clamps target to the per-shot caps around
	 * m_shotStart (true = clamped) */
	bool clampToCaps(RawPosition &target, const UnitsSample &units, double zoom_per_log,
			 const RulesParams &p) const;
	static UnitsSample guessUnits(int zoom, double aspect);
	static Status statusForOutcome(Outcome o);
	void setStatus(Status s);
	obs_source_t *cameraSource() const; /* caller releases */
	RulesParams rulesParams() const;
	void loadUnits();
	void saveUnits();
	QString logName() const;

	QPointer<PTZDevice> m_ptz;
	Status m_status = Status::Off;
	Phase m_phase = Phase::Idle;
	Path m_path = Path::None;
	int m_preset = -1;
	quint64 m_job = 0; /* increments per shot / abort; stale results dropped */
	LoopState m_loop;
	RawPosition m_shotStart;
	RawPosition m_lastTarget;
	UnitsModel m_units;
	QTimer m_budgetTimer;  /* path a: budget ms; path b: kOffAirAttemptMs */
	QTimer m_settleTimer;  /* kSettlePollMs position poll */
	QTimer m_recheckTimer; /* path b: kOffAirRecheckMs */
	qint64 m_settleStartMs = 0;
	int m_savingRefPreset = -1;
	quint64 m_refJob = 0;
	/* per shot / attempt */
	bool m_probing = false; /* the move in flight / last move is a units probe */
	std::optional<Face> m_probeFace;
	RawPosition m_probeFrom;
	int m_probeTries = 0;
	qint64 m_shotStartMs = 0;
	bool m_haveShotStart = false; /* m_shotStart belongs to the last recall */
	double m_aspect = 16.0 / 9.0;
	RawPosition m_moveFrom;
	bool m_moveZoom = false;
	RawPosition m_settlePrev;
	bool m_haveSettlePrev = false;
	/* per recall */
	int m_recallPreset = -1;
	qint64 m_recallMs = 0;
	bool m_recallPending = false; /* recalled, move not finished yet */
	bool m_hookConsulted = false; /* path (a) hook was asked for this recall */
	bool m_offAirDone = false;    /* path b lined up / gave up for this recall */
	int m_offAirTries = 0;
	bool m_wasInPreview = false;
};

/* ------------------------------------------------------------ manager */

class FramingManager : public QObject {
	Q_OBJECT

public:
	static FramingManager *instance(); /* nullptr before load / after unload */

	/* Plugin load/unload (ptz_load_framing / ptz_unload_framing) */
	static void load();
	static void unload(); /* aborts every controller, waits for workers */

	bool modelLoaded() const { return m_detector.loaded(); }
	const FaceDetector &detector() const { return m_detector; }

	const FramingSettings &settings() const { return m_settings; }
	void setEnabled(bool on);
	void setGeneralRules(bool on);
	void setBudgetMs(int ms);
	/* PTZ dock config.json: reads/writes the "framing" object of `config` */
	void loadSettings(obs_data_t *config);
	void saveSettings(obs_data_t *config) const;

	FramingController *controllerFor(const PTZDevice *ptz) const;

	/* Runs detector().detect(frame->view(), min_score, input_width) on the
	 * worker pool; done(faces) is invoked on the UI thread unless context
	 * was destroyed first */
	void detectAsync(std::shared_ptr<CapturedFrame> frame, QObject *context,
			 std::function<void(std::vector<Face>)> done, float min_score = 0.6f,
			 int input_width = FaceDetector::kDefaultInputWidth);

signals:
	void settingsChanged();
	void controllerAttached(PTZDevice *ptz, ptzframe::FramingController *controller);

private:
	FramingManager();
	~FramingManager() override;
	void attachAll();
	static void onFrontendEvent(enum obs_frontend_event event, void *data);

	FaceDetector m_detector;
	FramingSettings m_settings;
	QThreadPool *m_pool = nullptr;
};

} // namespace ptzframe
