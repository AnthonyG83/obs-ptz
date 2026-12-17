/* Camera colour calibration - one calibration of one camera and shot
 *
 * SPDX-License-Identifier: GPLv2
 *
 * A UI-thread state machine. The dock (and, in Phase 4, the phone page) are
 * views of it: they call the methods below and redraw on the signals.
 *
 *   Idle --start()--> Idle(target set) --startDetecting()--> Detecting
 *   Detecting --chart held steady--> Reading (read() with the found corners)
 *   Detecting --placeCornersManually()--> PlaceCorners (last found corners, or capture())
 *   Idle --capture()--> Capturing
 *   Capturing --frame--> PlaceCorners            (nullptr frame -> error, back to Idle/previous)
 *   PlaceCorners --setQuad()...read()--> Reading --done--> ShowResult
 *   ShowResult --saveForShot()/saveAsDefault()--> Saving --done--> ShowResult (isSaved() true)
 *   ShowResult --verify()--> Verifying --done--> ShowResult (verification() set)
 *   PlaceCorners/ShowResult --capture()--> Capturing  (retake, manual)
 *   PlaceCorners/ShowResult --startDetecting()--> Detecting  (retake, automatic)
 *   ShowResult --adjustCorners()--> PlaceCorners (the corners that were read)
 *   any --cancel()--> Idle
 *
 * Camera suggestions (Phase 3, see the block before startSuggestions()):
 *   ShowResult --startSuggestions()--> Suggesting (lease taken, picture read first)
 *   Suggesting --applySuggestion(i)--> Applying --confirmed+800 ms--> Remeasuring
 *              --frame read--> Suggesting (lastOutcome() set)
 *   Applying --not confirmed--> (value put back) Suggesting (card now instruction-only)
 *   Suggesting --skipSuggestion(i)--> Suggesting
 *   Suggesting --remeasure()--> Remeasuring --> Suggesting
 *   Suggesting --undoLast()/undoAll()--> Applying --> Remeasuring --> Suggesting
 *   Suggesting --continueToColour()--> Reading (FitMode::Colour) --> ShowResult
 *   Suggesting --endSuggestions()--> ShowResult (lease given back)
 *   (startSuggestions() reads the camera in Applying, readingCameraSettings()
 *   true; undoAll() runs in Applying, undoingAll() true)
 *
 * Methods called in a state where they make no sense are ignored (return
 * false). All methods and signals are on the UI thread. Heavy work
 * (readRegion = 8 fits, fit, evaluate, cameraAdvice, bakeLut/cubeText) runs
 * on ColorSession::workerPool() via QThreadPool::start(std::function)
 * (QtConcurrent is NOT used: OBS does not ship Qt6Concurrent on Windows).
 * Results come back with QMetaObject::invokeMethod(this, ..., Qt::QueuedConnection);
 * a generation counter drops results that arrive after cancel()/restart.
 * Workers copy what they need (frame shared_ptr, quad, chart id) and never
 * touch PTZDevice or OBS objects.
 *
 * Automatic chart finding (Phase 2, chart-detect.hpp): in Detecting a timer
 * asks the filter for a frame about every 1.2 s; each frame is searched
 * with ptzcolor::detectChart() on workerPool(), hinted with the last found
 * corners (or the shot's saved chart_quad_json). At most one capture or
 * search is in flight at a time; a result is dropped when the generation
 * changed (cancel, start, another step) or the state left Detecting. The
 * results feed a ptzcolor::QuadTracker on the UI thread; when it reports
 * the chart steady the session reads that frame straight away, with the
 * patches and orientation the detector found (DetectResult::measured;
 * readRegion() is only used for corners placed by hand). After about
 * 12 s without a steady chart detectSlow() turns true (the dock then offers
 * manual corners) while searching goes on. setDetectPaused() stops the
 * timer while nobody can see the dock. startDetecting(settle_ms) after a
 * preset recall: frames asked for in the first settle_ms are shown but
 * never count towards "steady", so a camera still moving or still
 * adjusting its exposure and white balance is not read.
 * Which charts are tried: only chartId() after setChart(); every chart
 * after setChartAutomatic() (then chartId() becomes the chart found; for
 * corners placed by hand read() tries every chart and keeps the one that
 * reads best).
 *
 * Persistence (PTZDevice's config.json, free-form keys, no schema change):
 *  preset  "color_model_json"  ptzcolor::Model::toJson() for that shot
 *  preset  "calib_json"        {"at": unix seconds, "chart": "spyder24",
 *                               "mode": "full"|"color", "score": read score,
 *                               "de_before", "de_after", "de_after_max",
 *                               "facts": Facts::toJson object,
 *                               "measured": measuredToJson object,
 *                               "lut_path": exported .cube}
 *  preset  "chart_quad_json"   [[x,y]x4] TL,TR,BR,BL as FRACTIONS (0..1) of the
 *                               frame width/height, so it survives resolution changes
 *  device  "color_model_default_json"   model for shots without their own
 *                               (PTZDevice::colorModelDefaultJson())
 *  device  "chart_quad_json"   same as the preset key, for "All shots"
 *                               (stored via PTZDevice::colorChartQuadJson())
 * Saving also: puts the current shot's fix on the camera again
 * (PTZDevice::reapplyColour, the same decision as a recall), and writes
 * <module config>/luts/<camera>__p<id>__<yyyyMMdd-HHmmss>.cube
 * ("__default__" instead of "__p<id>" for saveAsDefault) with QSaveFile,
 * recording the path in calib_json and the filter's "lut_export_path".
 * Decision (Phase 1): the "Camera colour" filter is always the path that
 * applies a saved fix, so the exported .cube is only a copy for other
 * software. It is NOT written into the preset's legacy "lut_path" field:
 * that field drives the stock "Apply LUT" filter and would stack a second
 * correction. Presets that only have a legacy "lut_path" keep working
 * through that filter until that shot gets its own fix (a picked .cube is
 * more specific than the camera's default fix). Picking a .cube for a shot
 * (or a default .cube) clears that shot's (or the default) model, so the
 * newest choice wins. A LUT picked by hand in an Apply LUT filter applies
 * to every shot; the dock offers to turn it off (replaceOlderCorrection).
 */
#pragma once

#include <QElapsedTimer>
#include <QList>
#include <QPair>
#include <functional>
#include <QObject>
#include <QImage>
#include <QPointer>
#include <QString>
#include <QMetaObject>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <set>
#include <vector>
#include <QMap>
#include <QSet>
#include <QStringList>
#include "camera-advisor.hpp"
#include "chart-detect.hpp"
#include "color-math.hpp"

class CalibLease;
class PTZDevice;
class QThreadPool;
class QTimer;
struct CapturedFrame;

class ColorSession : public QObject {
	Q_OBJECT

public:
	enum class State {
		Idle,
		Detecting,
		Capturing,
		PlaceCorners,
		Reading,
		ShowResult,
		Saving,
		Verifying,
		/* Phase 3: camera suggestions */
		Suggesting, /* a card (or none left) is shown; waiting for the operator */
		Applying,   /* sending a change / undo and waiting for the camera to confirm */
		Remeasuring /* waiting ~800 ms, then a fresh frame is read and advised */
	};
	Q_ENUM(State)

	/* What the live search would like the operator to change (Detecting) */
	enum class DetectHint {
		None,
		NotFound,      /* no card seen: whole card in view, well lit */
		PartlyOutside, /* part of the card is outside the picture */
		TooSmall,      /* card too far away / too small */
		Colours,       /* a grid was seen but its colours don't match: glare or uneven light */
		WrongSide,     /* colours don't match the card picked on the first page */
		HoldStill,     /* found, but it keeps moving */
		NoPicture      /* the frames are unusable */
	};
	Q_ENUM(DetectHint)

	/* preset_id meaning "the camera's default, used by every shot without
	 * its own correction" */
	static constexpr int AllShots = -1;

	explicit ColorSession(QObject *parent = nullptr);
	~ColorSession() override;

	/* ------------------------------------------------ state and target */
	State state() const { return m_state; }
	bool isBusy() const;       /* Capturing, Reading, Saving, Verifying, Applying or Remeasuring
				(not Detecting, not Suggesting) */
	PTZDevice *device() const; /* defined out of line: PTZDevice is incomplete here */
	int presetId() const { return m_presetId; }
	QString cameraName() const;
	QString shotName() const; /* preset name, or the "All shots" text */
	/* The camera is in the program scene: measuring is invisible, but the
	 * dock shows the on-air notice */
	bool cameraIsLive() const;

	/* Picks camera + shot, resets everything else, makes sure the "Camera
	 * colour" filter is first on the camera's source (adds it; never changes
	 * its model here) and loads the saved corners for that shot (or the
	 * device's, or a centred default). Stays/returns to Idle. false (plus
	 * error()) if there is no OBS source named like the camera */
	bool start(PTZDevice *ptz, int preset_id);

	/* ------------------------------------------------ steps */
	/* Asks the filter for a pre-correction frame. -> Capturing -> PlaceCorners */
	bool capture();
	/* Corners in frame pixel coordinates (TL,TR,BR,BL as dragged; read()
	 * finds the real orientation). Allowed in PlaceCorners and ShowResult
	 * (going back to PlaceCorners) */
	void setQuad(const ptzcolor::Quad &quad);
	/* Chart page id (ptzcolor::charts()); default "spyder24". The live
	 * search then only looks for this chart */
	void setChart(const std::string &chart_id);
	/* The live search tries every chart; chartId() becomes the one found.
	 * Takes effect at start() (which picks the shot's last chart for manual
	 * corners) */
	void setChartAutomatic();
	bool chartKnown() const { return m_chartKnown; }
	/* Default ptzcolor::FitMode::Full */
	void setMode(ptzcolor::FitMode mode);
	/* Optional: the camera's white balance in Kelvin, for advice wording.
	 * read(), startSuggestions() and every re-measure set it themselves from
	 * the camera's color_temp metadata when the camera reports its white
	 * balance mode (nullopt when that mode is not colour temperature); a
	 * value set here is kept only for cameras that report no white balance */
	void setCurrentKelvin(std::optional<double> kelvin);
	/* Samples (readRegion), fits, evaluates, advises (with the camera's
	 * Kelvin and the OBS output frame rate). -> Reading -> ShowResult */
	bool read();
	/* Saves the model for the shot picked in start() (not allowed for
	 * AllShots: use saveAsDefault). -> Saving -> ShowResult */
	bool saveForShot();
	/* Saves the model as the camera's default (device key) */
	bool saveAsDefault();
	/* Takes a fresh frame, samples it with the oriented quad and evaluates
	 * the CURRENT model on it in software (the filter's picture is not
	 * read back). -> Verifying -> ShowResult with verification() set */
	bool verify();
	/* Drops any work in flight and goes back to Idle (target kept) */
	void cancel();

	/* ------------------------------------------------ automatic chart finding */
	/* Starts looking for the chart in live frames. Allowed in Idle,
	 * PlaceCorners and ShowResult (a retake). -> Detecting. Errors (no
	 * source, filter off, no picture) end it like capture() does.
	 * settle_ms: frames asked for before then never make the card
	 * "steady" (the camera was just sent to the shot) */
	bool startDetecting(int settle_ms = 0);
	/* Stops/restarts the frame timer without leaving Detecting (the dock
	 * is hidden). Resuming restarts the "slow" clock */
	void setDetectPaused(bool paused);
	/* Detecting/Idle -> PlaceCorners on the newest frame with the last
	 * found corners (else the saved/centred ones); captures a frame first
	 * when there is none yet */
	bool placeCornersManually();
	/* ShowResult -> PlaceCorners with the corners that produced the result */
	bool adjustCorners();

	/* Live search state for the views (valid in Detecting) */
	QImage detectImage() const { return m_detectImage; }       /* newest searched frame */
	bool detectFound() const { return m_detectFound; }         /* the newest frame had the chart */
	ptzcolor::Quad detectQuad() const { return m_detectQuad; } /* its corners (image px) */
	std::string detectChartId() const { return m_detectChartId; }
	bool detectSlow() const { return m_detectSlow; } /* ~12 s without a steady chart */
	DetectHint detectHint() const { return m_detectHint; }
	bool detectEverFound() const { return m_lastGoodFraction.has_value(); }

	/* ------------------------------------------------ results */
	std::shared_ptr<CapturedFrame> frame() const { return m_frame; }
	QImage frameImage() const { return m_image; } /* QImage view of frame() (deep copy) */
	ptzcolor::Quad quad() const { return m_quad; }
	std::string chartId() const { return m_chartId; }
	ptzcolor::FitMode mode() const { return m_mode; }
	const ptzcolor::ReadResult &reading() const { return m_reading; }
	const ptzcolor::Model &model() const { return m_model; }
	const ptzcolor::Evaluation &evaluation() const { return m_evaluation; }
	const ptzcolor::Advice &advice() const { return m_advice; }
	bool cameraIsClose() const { return m_close; } /* ptzcolor::isClose(advice().facts) */
	ptzcolor::Accuracy accuracy() const;           /* from evaluation().deAfterMean */
	ptzcolor::Accuracy accuracyBefore() const;     /* from evaluation().deBeforeMean */
	bool hasResult() const { return m_hasResult; }
	bool isSaved() const { return m_saved; }
	QString lastLutPath() const { return m_lutPath; }
	/* Set after verify(): the saved model evaluated on the fresh frame */
	const std::optional<ptzcolor::Evaluation> &verification() const { return m_verification; }

	/* ------------------------------------------------ persistence helpers
	 * Static so PTZDevice / the filter integration can use them too */
	/* The model JSON that applies to a shot: the preset's own, else ""
	 * when the preset has a .cube picked for it (legacy "lut_path", applied
	 * by the Apply LUT filter), else the device default, else "" (identity).
	 * PTZDevice::applyPresetLut uses this to pick exactly one correction */
	static QString modelJsonForShot(PTZDevice *ptz, int preset_id);
	static QString presetModelJson(PTZDevice *ptz, int preset_id);
	static QString presetCalibJson(PTZDevice *ptz, int preset_id);
	/* Quad in fractions of the frame (see chart_quad_json above); nullopt if none */
	static std::optional<ptzcolor::Quad> savedQuad(PTZDevice *ptz, int preset_id);
	/* Removes the shot's own correction (the default applies again) */
	static void clearShot(PTZDevice *ptz, int preset_id);

	/* ------------------------------------------------ additions (Phase 1 UI) */
	/* True when start() picked a real preset, so saveForShot() is allowed */
	bool canSaveForShot() const; /* and that preset still exists */
	/* How many enabled stock "Apply LUT" filters hold a LUT picked by hand
	 * (PTZDevice::handPickedLutFilters: one that applies to every shot, not
	 * a per-shot or default LUT this plugin manages). The dock asks before
	 * saving when > 0 */
	static int olderCorrectionCount(PTZDevice *ptz);
	/* Turns those filters off so two corrections are never stacked. LUTs
	 * this plugin loads per shot are left alone: recall already swaps them
	 * for the Camera colour fix shot by shot. Returns how many */
	int replaceOlderCorrection();
	/* A centred upright quad with the chart's shape, about half the frame
	 * height (the same as ChartView::defaultQuad) */
	static ptzcolor::Quad centredQuad(int width, int height, const ptzcolor::ChartDef &chart);
	/* The preset id exists on the device (presetProperty() would otherwise
	 * create an empty entry) */
	static bool presetExists(PTZDevice *ptz, int preset_id);
	/* The pool the worker jobs run on. waitForWorkers() blocks until every
	 * job has finished; obs_module_unload calls it so no job runs plugin
	 * code after the module is unloaded */
	static QThreadPool *workerPool();
	static void waitForWorkers();

	/* ------------------------------------------------ camera suggestions (Phase 3)
	 *
	 * Suggest, the operator confirms, then re-measure. Nothing is sent to
	 * the camera unless the operator pressed Apply / Undo / Undo all.
	 *
	 * startSuggestions(): ShowResult only (needs hasResult()). Takes the
	 * CalibLease (false + error "PTZ.Colour.Error.CameraBusy" when another
	 * session holds it), calls PTZDevice::refreshPicture() and waits for the
	 * next pictureRefreshed epoch (max ~3 s), then sets the Kelvin from
	 * color_temp metadata when wb_mode is in its colour-temperature role,
	 * re-advises (cameraAdvice with Kelvin and the OBS output fps) and builds
	 * suggestions() -> Suggesting. The lease is kept until cancel(), start(),
	 * endSuggestions(), leaveCameraSteps(), continueToColour() finishing,
	 * giveCameraBack(), about 5 minutes without anything happening, the
	 * device going away or ~ColorSession. The snapshot for Undo all is the
	 * lease's (taken after the refresh; controls the camera did not answer
	 * are left out of it and of the cards).
	 *
	 * Measuring lease: while the card is being found, captured, read or
	 * verified (Detecting, Capturing, Reading, Verifying) the session also
	 * holds a lease, so scene moves and autosave can't move the camera off
	 * the card mid-reading. It is given back in Idle, PlaceCorners,
	 * ShowResult and Saving (outside the camera steps).
	 *
	 * Whenever the lease is given back with camera changes kept, the changed
	 * settings (confirmed values that differ from the snapshot, with their
	 * modes) are written into the picture the camera is expected to have:
	 * the shot's remembered picture when it remembers one, else the hall
	 * profile when there is one. So a later recall or the stream-start
	 * check does not put the old settings back under the colour fix.
	 *
	 * suggestions(): ranked cards (ptzcolor::suggestCameraChanges), rebuilt
	 * after every re-measure, skip and failed Apply. The UI shows [0] only;
	 * empty = nothing left to change (then offer continueToColour()).
	 *
	 * applySuggestion(i, on_air_confirmed): Suggesting, card applicable.
	 * While cameraIsLive() it does nothing and returns false unless
	 * on_air_confirmed (the dock asks "PTZ.Colour.Suggest.OnAirConfirm"
	 * first). -> Applying: for each ControlChange in order, re-checks it is
	 * allowed by the control's declared values and an advisor key, marks the
	 * key touched on the lease, sends it with
	 * PTZDevice::setPictureValueConfirmed (onePushFirst cards: one-push
	 * mode, triggerWhiteBalanceOnePush, ~2 s, refresh, manual mode keeping
	 * the read gains). All confirmed -> wait ~800 ms -> Remeasuring.
	 * One not confirmed (or read back different) -> the values this Apply
	 * already changed are put back (confirmed too, best effort), the key is
	 * marked not adjustable on the lease, applyFailed(control label) is
	 * emitted, and suggestions are rebuilt (that card comes back
	 * instruction-only) -> Suggesting.
	 *
	 * Remeasuring: fresh pre-correction frames from the filter; the chart is
	 * found again with ptzcolor::detectChart hinted with quad() (corners
	 * placed by hand: readRegion(quad()), refused when its score is much
	 * worse than the starting reading's); read/advice on workerPool(). Frames
	 * are taken about 300 ms apart until two in a row agree (the picture
	 * stopped changing), for at most about 4 s. Not found ->
	 * error("PTZ.Colour.Error.ChartLost"), still changing ->
	 * error("PTZ.Colour.Suggest.StillChanging"), and back to Suggesting
	 * with the old cards. Found -> reading()/advice()/evaluation() replaced,
	 * lastOutcome() = ptzcolor::judgeOutcome(applied card, facts before,
	 * facts now) when it followed an Apply, suggestions rebuilt,
	 * outcomeReady() -> Suggesting.
	 *
	 * skipSuggestion(i): leaves that card's id out until the session ends.
	 * remeasure(): after doing an instruction card by hand ("Done, check
	 *   again"); the card shown is judged like an applied one
	 *   (lastOutcomeByHand() true, nothing to undo).
	 * undoLast(on_air_confirmed): puts back the values of the most recent
	 *   successful Apply (confirmed) -> Remeasuring. That card is left out
	 *   until another change is applied or Undo all is used, so the same
	 *   card does not come straight back.
	 * undoAll(on_air_confirmed): CalibLease::restoreSnapshot() ->
	 *   undoAllFinished(ok, labels of failed controls) -> Remeasuring.
	 * continueToColour(): Suggesting; uses the newest re-measured reading
	 *   and fits FitMode::Colour on it when the camera is in range
	 *   (cameraSettled or cameraIsClose), else FitMode::Full (camera issues
	 *   were skipped or left: the touch-up fixes brightness too)
	 *   -> Reading -> ShowResult. Gives the lease back.
	 *   Allowed whether or not suggestions() is empty.
	 * endSuggestions(): Suggesting -> ShowResult, lease given back, camera
	 *   keeps its current settings.
	 * Whenever the lease is lost (device deleted, unload) in a Phase 3
	 * state: work is dropped and the state goes to Idle with
	 * error("PTZ.Colour.Error.CameraGone"). */
	bool startSuggestions();
	const std::vector<ptzcolor::Suggestion> &suggestions() const { return m_suggestions; }
	bool applySuggestion(int index, bool on_air_confirmed = false);
	bool skipSuggestion(int index);
	bool remeasure();
	bool undoLast(bool on_air_confirmed = false);
	bool undoAll(bool on_air_confirmed = false);
	bool continueToColour();
	bool endSuggestions();
	/* Ends the camera steps from any of their states (the dock's close,
	 * Start over, another calibration). Keep: the camera keeps its changes;
	 * a change or Undo all being sent is finished first, then the steps end.
	 * PutBack: the lease restores the snapshot on its own (it outlives the
	 * steps and is given back when the restore finishes; a failure is
	 * reported with error()) and the steps end now. Either way the state
	 * ends Idle (reading out of date) or ShowResult. No-op outside the
	 * camera steps */
	enum class CameraLeave { Keep, PutBack };
	void leaveCameraSteps(CameraLeave how);
	/* The camera steps changed the camera (canRestore) or a change is being
	 * sent: leaving should ask whether to put it back */
	bool cameraChangesMade() const;
	/* Gives the camera back now, keeping any changes (leaveCameraSteps Keep
	 * in the camera steps, else the measuring lease is dropped until the
	 * next step), and reports error(locale_key) if anything was held. Used
	 * after a long time without anything happening, and by the dock when
	 * streaming or recording starts while nobody can see it */
	void giveCameraBack(const char *locale_key);
	/* The dock's Cancel on the busy page during the camera steps:
	 * Remeasuring -> Suggesting (cards unchanged, nothing judged);
	 * Applying while reading the camera's settings -> ShowResult (lease
	 * given back). While a change or Undo all is being sent it does nothing
	 * and returns false (it can't be stopped halfway; the dock hides Cancel).
	 * Any other state: cancel() */
	bool cancelStep();

	/* The result of the last re-measure after an Apply or a by-hand change
	 * ("Done, check again" on an instruction card); nullopt after a skip,
	 * an undo, or before any of those */
	std::optional<ptzcolor::OutcomeDetail> lastOutcome() const { return m_lastOutcome; }
	/* The card that lastOutcome() judges */
	std::optional<ptzcolor::Suggestion> lastApplied() const;
	/* lastOutcome() judges a change made by hand: there is nothing to undo */
	bool lastOutcomeByHand() const { return m_outcomeByHand; }
	bool canUndoLast() const; /* Suggesting and an Apply is on the undo stack */
	bool canUndoAll() const;  /* Suggesting and the lease canRestore() */
	/* A camera change now could be seen: Apply/Undo need on_air_confirmed.
	 * True while the camera is in the program scene (cameraIsLive()) and,
	 * per the product rule "while streaming/recording", whenever OBS is
	 * streaming or recording (the operator may cut to this camera) */
	bool changesNeedOnAirConfirmation() const;
	/* The camera can take Apply at all (PTZDevice::supportsPictureApply) */
	bool cameraCanApply() const;
	/* The camera is in range (ptzcolor::cameraSettled on advice().facts, or
	 * cameraIsClose()) or no card is left */
	bool suggestionsSettled() const;
	/* The lease is held by this session */
	bool holdsLease() const;
	/* Control keys found not adjustable during this calibration */
	QSet<QString> notAdjustable() const;
	/* Additions for the views (Phase 3 dock) */
	/* Applying: startSuggestions() is reading the camera's settings (no
	 * change is being sent; cancel() is safe) */
	bool readingCameraSettings() const { return m_busy == Busy::ReadingCamera; }
	/* Applying: undoAll() is putting the snapshot back */
	bool undoingAll() const { return m_busy == Busy::UndoingAll; }
	/* The last re-measure could not find the card, or the picture kept
	 * changing (offer remeasure()); the locale key says which */
	bool lastRemeasureFailed() const { return m_remeasureFailed; }
	const char *lastRemeasureFailKey() const { return m_remeasureFailKey; }
	/* The camera was changed after the newest reading (a re-measure failed
	 * after Apply/Undo): suggestions() and advice() are out of date, so
	 * applySuggestion() and continueToColour() refuse until remeasure()
	 * succeeds */
	bool readingOutOfDate() const { return m_readingStale; }
	/* "Step n of m": things (card ids, information-only cards left out)
	 * dealt with since startSuggestions() and not back in suggestions(),
	 * plus the ones still in suggestions(). A step-wise card (exposure,
	 * capped at about a stop per Apply) keeps its number while it comes
	 * back. first = n, second = m */
	std::pair<int, int> stepPosition() const;

	/* The advisor's view of a camera: every picture control that is an
	 * advisor key or "flicker", confirmed values only
	 * (PTZDevice::confirmedPictureValue), numbers/roles/unit from the
	 * control metadata, active from ptz_picture_control_active on the
	 * confirmed values, adjustable = readable && !not_adjustable.contains,
	 * canApply = supportsPictureApply(), fps from obs_get_video_info,
	 * mainsHz from the flicker control's number (0 when off/unknown) */
	static ptzcolor::CameraState cameraState(PTZDevice *ptz, const QSet<QString> &not_adjustable = {});
	/* Card sentence: obs_module_text(textKey) with %1.. = textArgs */
	static QString suggestionText(const ptzcolor::Suggestion &s);
	/* Step-by-step lines for doing the card by hand: instructionKey's
	 * sentence, then one "PTZ.Colour.Suggest.Do.Change" line per change
	 * (control label from the device, else the key) */
	static QStringList suggestionInstructions(const ptzcolor::Suggestion &s, PTZDevice *ptz);

signals:
	void stateChanged(ColorSession::State state);
	void started();
	void frameReady(const QImage &image);
	void quadChanged(const ptzcolor::Quad &quad);
	void resultReady();
	void saved(bool for_shot);
	void verified();
	/* Phase 3 */
	void suggestionsChanged();                /* suggestions() rebuilt */
	void outcomeReady();                      /* lastOutcome() set after a re-measure */
	void applyFailed(const QString &control); /* translated control label; value was put back */
	void undoAllFinished(bool ok, const QStringList &failed_controls);
	void leaseChanged(bool held);
	/* The live search has a new frame and/or result (detect* accessors) */
	void detectionUpdated();
	/* Plain-language, already translated (obs_module_text "PTZ.Colour.Error.*").
	 * After an error the state is the last stable one (Idle, PlaceCorners or
	 * ShowResult) */
	void error(const QString &message);

private:
	void setState(State s);
	bool beginCapture(bool for_verify);
	void onCaptured(std::shared_ptr<CapturedFrame> frame, bool for_verify);
	void fail(const char *locale_key);
	bool save(bool for_shot);
	void finishSave(bool for_shot, bool file_ok, const QString &path);
	void detectTick();
	void onDetectFrame(std::shared_ptr<CapturedFrame> frame);
	void onDetectResult(const ptzcolor::DetectResult &result, std::shared_ptr<CapturedFrame> frame,
			    const QImage &image);
	void resetDetect();
	/* m_quad (and the result's corners) follow a frame of another size */
	void rescaleQuads(int from_w, int from_h, int to_w, int to_h);
	/* Fractions <-> pixels of a w x h frame */
	static ptzcolor::Quad toFraction(const ptzcolor::Quad &q, int w, int h);
	static ptzcolor::Quad fromFraction(const ptzcolor::Quad &q, int w, int h);

	/* Lets worker threads post results back only while this object lives
	 * (defined below the class: color-session-suggest.cpp uses it too) */
	struct Life;
	std::shared_ptr<Life> m_life;
	template<class F> static void postBack(const std::shared_ptr<Life> &life, F &&fn);
	/* QImage (deep copy) of a captured frame; null when unusable */
	static QImage imageFromFrame(const CapturedFrame &frame);
	/* The last stable state, returned to after an error */
	State m_stable = State::Idle;
	/* Saved corners (fractions of the frame), applied to the first frame */
	std::optional<ptzcolor::Quad> m_quadFraction;

	State m_state = State::Idle;
	quint64 m_generation = 0;
	QPointer<PTZDevice> m_device;
	int m_presetId = AllShots;
	std::shared_ptr<CapturedFrame> m_frame;
	QImage m_image;
	ptzcolor::Quad m_quad{};
	std::string m_chartId = "spyder24";
	ptzcolor::FitMode m_mode = ptzcolor::FitMode::Full;
	std::optional<double> m_kelvin;
	ptzcolor::ReadResult m_reading;
	ptzcolor::Model m_model;
	ptzcolor::Evaluation m_evaluation;
	ptzcolor::Advice m_advice;
	bool m_close = false;
	bool m_hasResult = false;
	bool m_saved = false;
	QString m_lutPath;
	std::optional<ptzcolor::Evaluation> m_verification;

	/* Automatic chart finding */
	bool m_chartKnown = true;
	QTimer *m_detectTimer = nullptr;
	bool m_detectPaused = false;
	QElapsedTimer m_detectClock;
	bool m_detectCaptureBusy = false; /* a capture request is out (any generation) */
	int m_detectJobs = 0;             /* searches running (any generation) */
	int m_detectNoFrame = 0;          /* consecutive captures without a picture */
	ptzcolor::QuadTracker m_tracker;
	QImage m_detectImage;
	bool m_detectFound = false;
	ptzcolor::Quad m_detectQuad{};
	std::string m_detectChartId;
	bool m_detectSlow = false;
	DetectHint m_detectHint = DetectHint::None;
	/* The frame of the last found chart, and that chart's corners as
	 * fractions (kept across retakes; the next search starts there) */
	std::shared_ptr<CapturedFrame> m_foundFrame;
	QImage m_foundImage;
	std::optional<ptzcolor::Quad> m_lastGoodFraction;
	/* The newest searched frame, for manual corners (this search only) */
	std::shared_ptr<CapturedFrame> m_liveFrame;
	/* The steady detection m_frame and m_quad came from: read() uses its
	 * patches while the corners are unchanged */
	std::optional<ptzcolor::DetectResult> m_detected;
	/* Settling after a recall: frames asked for before m_detectSettleMs on
	 * m_detectSettleClock do not count towards "steady" */
	QElapsedTimer m_detectSettleClock;
	qint64 m_detectSettleMs = 0;
	bool m_detectAskedSettled = true; /* the frame in flight was asked for after settling */

	/* Camera suggestions (Phase 3, color-session-suggest.cpp) */
	std::unique_ptr<CalibLease> m_lease;
	std::vector<ptzcolor::Suggestion> m_suggestions;
	std::set<std::string> m_skipped;
	struct AppliedStep {
		ptzcolor::Suggestion card;
		ptzcolor::Facts before;      /* facts the card was made from */
		QMap<QString, int> previous; /* key -> confirmed value before Apply */
	};
	std::vector<AppliedStep> m_applied; /* undo stack, newest last */
	std::optional<ptzcolor::OutcomeDetail> m_lastOutcome;
	/* The coming re-measure judges this card (after an Apply, or a change
	 * made by hand); the judged card and whether it was by hand */
	std::optional<AppliedStep> m_judging;
	bool m_judgingByHand = false;
	std::optional<ptzcolor::Suggestion> m_lastJudged;
	bool m_outcomeByHand = false;
	/* Card ids undone: left out until another change is applied or Undo all */
	std::set<std::string> m_undone;
	/* Card ids applied, skipped or checked by hand ("Step n of m") */
	std::set<std::string> m_doneIds;
	enum class Busy { None, ReadingCamera, Changing, UndoingAll };
	Busy m_busy = Busy::None;
	bool m_remeasureFailed = false;
	const char *m_remeasureFailKey = "PTZ.Colour.Error.ChartLost";
	/* A re-measure is accepted only when two frames in a row agree (the
	 * picture stopped changing): the previous frame's facts, and how long
	 * this re-measure has been trying */
	std::optional<ptzcolor::Facts> m_remeasurePrev;
	QElapsedTimer m_remeasureClock;
	/* Score of the reading the camera steps started from, for corners
	 * placed by hand (lower is better) */
	double m_startScore = 0.0;
	/* leaveCameraSteps(Keep) while a change is being sent */
	bool m_leavePending = false;
	/* Gives the camera back after a long time without anything happening */
	QTimer *m_idleTimer = nullptr;
	bool m_readFromDetector = false;       /* the reading came from the detector, not hand-placed corners */
	bool m_readingStale = false;           /* see readingOutOfDate() */
	std::optional<AppliedStep> m_inFlight; /* the Apply being sent */
	QMetaObject::Connection m_leaseLostConnection;
	void rebuildSuggestions();
	void releaseLease();
	/* Drops every Phase 3 value (lease included) */
	void resetSuggestions();
	/* The camera's white balance in Kelvin from color_temp metadata, when
	 * white balance is in its colour-temperature mode */
	static std::optional<double> kelvinFromCamera(PTZDevice *ptz);
	static std::optional<double> outputFps();
	QString controlLabel(const QString &key) const;
	bool isModeControl(const QString &key) const;
	/* refreshPicture() and wait for the next epoch (or timeout_ms); `then`
	 * runs on the UI thread only while gen is current */
	void waitForPicture(quint64 gen, int timeout_ms, std::function<void()> then);
	/* Sends ops one by one with PTZDevice::setPictureValueConfirmed, each
	 * re-checked against the control's declared values; stops at the first
	 * failure (done(false, key)) unless best_effort (then failures are
	 * collected and done(failed.isEmpty(), first failed key)) */
	using PictureOps = QList<QPair<QString, int>>;
	void runOps(quint64 gen, std::shared_ptr<PictureOps> ops, int index, bool best_effort,
		    std::shared_ptr<QStringList> failed, std::function<void(bool, const QString &)> done);
	void finishStartSuggestions(quint64 gen);
	void applyChanges(quint64 gen, const ptzcolor::Suggestion &card);
	void onApplyDone(quint64 gen, bool ok, const QString &failed_key);
	/* Puts back values for keys in `previous` that differ (every key when
	 * force: the cache can't be trusted after a change was not confirmed),
	 * values before modes; best effort */
	PictureOps restoreOps(const QMap<QString, int> &previous, bool force = false) const;
	/* -> Remeasuring; after delay_ms a fresh frame is read (refresh_first:
	 * the camera's picture settings are read again before that) */
	void beginRemeasure(quint64 gen, int delay_ms, bool refresh_first = false);
	void onRemeasureFrame(quint64 gen, std::shared_ptr<CapturedFrame> frame);
	void remeasureFailed(const char *locale_key);
	void onLeaseLost();
	/* Applying (one-push card): one-push mode, trigger, wait, read gains */
	void runOnePush(quint64 gen, const ptzcolor::Suggestion &card);
	/* Takes the lease after the picture was read (startSuggestions), or the
	 * measuring lease (updateMeasureLease) */
	bool takeLease();
	/* setState hook: takes / gives back the measuring lease */
	void updateMeasureLease(State s);
	/* The state is one of the camera steps */
	bool inCameraSteps() const;
	/* Ends the camera steps now (Idle when the reading is out of date,
	 * else ShowResult); the lease is given back */
	void endCameraSteps(bool reading_out_of_date);
	void finishPendingLeave();
	/* Hands the lease to a restore that outlives the session's hold */
	void putBackDetached();
	/* Writes kept camera changes into the expected picture (see above) */
	void rememberCameraPicture();
	void restartIdle();
	void onIdleTimeout();
	/* Remeasuring: asks the filter for the next frame */
	void requestRemeasureFrame(quint64 gen);
};

struct ColorSession::Life {
	std::mutex mutex;
	ColorSession *self = nullptr;
};

/* Posts `fn` to the session's thread while it is alive. Called from worker
 * threads; the lock makes the liveness check and the post atomic with
 * respect to the destructor. Qt drops events posted to a deleted object */
template<class F> void ColorSession::postBack(const std::shared_ptr<Life> &life, F &&fn)
{
	std::lock_guard<std::mutex> lock(life->mutex);
	if (life->self)
		QMetaObject::invokeMethod(life->self, std::forward<F>(fn), Qt::QueuedConnection);
}
