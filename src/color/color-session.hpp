/* Camera colour calibration - one calibration of one camera and shot
 *
 * SPDX-License-Identifier: GPLv2
 *
 * A UI-thread state machine. The dock (and, in Phase 4, the phone page) are
 * views of it: they call the methods below and redraw on the signals.
 *
 *   Idle --start()--> Idle(target set) --capture()--> Capturing
 *   Capturing --frame--> PlaceCorners            (nullptr frame -> error, back to Idle/previous)
 *   PlaceCorners --setQuad()...read()--> Reading --done--> ShowResult
 *   ShowResult --saveForShot()/saveAsDefault()--> Saving --done--> ShowResult (isSaved() true)
 *   ShowResult --verify()--> Verifying --done--> ShowResult (verification() set)
 *   PlaceCorners/ShowResult --capture()--> Capturing  (retake)
 *   any --cancel()--> Idle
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

#include <QObject>
#include <QImage>
#include <QPointer>
#include <QString>
#include <memory>
#include <optional>
#include <string>
#include "color-math.hpp"

class PTZDevice;
class QThreadPool;
struct CapturedFrame;

class ColorSession : public QObject {
	Q_OBJECT

public:
	enum class State { Idle, Capturing, PlaceCorners, Reading, ShowResult, Saving, Verifying };
	Q_ENUM(State)

	/* preset_id meaning "the camera's default, used by every shot without
	 * its own correction" */
	static constexpr int AllShots = -1;

	explicit ColorSession(QObject *parent = nullptr);
	~ColorSession() override;

	/* ------------------------------------------------ state and target */
	State state() const { return m_state; }
	bool isBusy() const;       /* Capturing, Reading, Saving or Verifying */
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
	/* Chart page id (ptzcolor::charts()); default "spyder24" */
	void setChart(const std::string &chart_id);
	/* Default ptzcolor::FitMode::Full */
	void setMode(ptzcolor::FitMode mode);
	/* Optional: the camera's white balance in Kelvin, for advice wording
	 * (Phase 3 reads it from picture metadata) */
	void setCurrentKelvin(std::optional<double> kelvin);
	/* Samples (readRegion), fits, evaluates, advises. -> Reading -> ShowResult */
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

signals:
	void stateChanged(ColorSession::State state);
	void started();
	void frameReady(const QImage &image);
	void quadChanged(const ptzcolor::Quad &quad);
	void resultReady();
	void saved(bool for_shot);
	void verified();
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

	/* Lets worker threads post results back only while this object lives */
	struct Life;
	std::shared_ptr<Life> m_life;
	template<class F> static void postBack(const std::shared_ptr<Life> &life, F &&fn);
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
};
