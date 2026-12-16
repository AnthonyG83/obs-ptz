/* Camera colour calibration - the "Camera colour" dock
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Registered in ptz_load_controls() as OBS dock "ptz-hall-colour-dock",
 * title obs_module_text("PTZ.Colour.Dock.Name") = "Camera colour".
 *
 * A wizard in a QStackedWidget, one page per step (see Page). It follows
 * the camera selected in the PTZ Controls dock: it connects to
 * PTZControls::currentDeviceChanged(PTZDevice *) and reads
 * PTZControls::getInstance()->currentDevice() at start-up. Changing camera
 * while a calibration is running asks to abandon it (or is ignored while
 * busy and applied when the session returns to Idle).
 *
 * Operator text rules: plain language only, all strings from
 * obs_module_text("PTZ.Colour.*"). Never show "LUT", "deltaE"/"dE",
 * "VISCA", "homography" or "matrix". Accuracy shows as Excellent / Good /
 * Needs work (ptzcolor::Accuracy); numbers (dE per patch, stops, mired,
 * score) only inside the collapsed "Details" section of the result page.
 * Camera advice (ptzcolor::Advice items) is SHOWN as plain sentences
 * ("PTZ.Colour.Advice.*"), one card at a time with Next; nothing is
 * applied to the camera in Phase 1 (no Apply button).
 * When the camera is live an on-air banner ("PTZ.Colour.OnAir") is shown on
 * every page; calibrating is still allowed.
 *
 * Owns one ColorSession; never does heavy work itself.
 *
 * Phase 2: the card is found automatically. The hold page shows a live
 * read-only preview (frames about every 1.2 s, ColorSession::startDetecting)
 * with the found outline, "Looking for the colour card…" / "Found it – hold
 * it still", and goes on to read the card by itself once it is held steady
 * (no corners page). If that takes long (ColorSession::detectSlow) a gentle
 * hint from ColorSession::detectHint and "Place the corners myself" appear;
 * that button opens the corners page with the last found corners. The
 * result page offers "Corners look wrong? Adjust them". Searching pauses
 * while the dock is hidden (show/hide events) and stops when the wizard
 * leaves the hold page (the session leaves Detecting).
 *
 * Phase 1 additions: a PageSaved page ("Done ... now uses this colour fix",
 * Check it, Calibrate another), ColorDock::instance() and calibrate() so the
 * PTZ dock's "Calibrate..." actions open this dock on a camera and shot.
 */
#pragma once

#include <QFrame>
#include <QList>
#include <QMetaObject>
#include <QPointer>
#include "color-session.hpp"

class QStackedWidget;
class QLabel;
class QPushButton;
class QComboBox;
class QCheckBox;
class QToolButton;
class QTimer;
class QWidget;
class ChartView;
class ColorSwatchGrid;
class PTZDevice;

class ColorDock : public QFrame {
	Q_OBJECT

public:
	/* Wizard pages, in QStackedWidget index order */
	enum Page {
		PagePick = 0,  /* camera name, shot picker (presets + "All shots"), Start */
		PageHoldChart, /* "Hold the colour card...", live preview with the found outline, status,
				  hint + "Place the corners myself" when slow, Look again after an error */
		PageCorners,   /* ChartView editable, "Drag the four corners onto the card", Read colours, Retake */
		PageWorking,   /* busy text for Capturing / Reading / Saving / Verifying */
		PageResult,    /* accuracy word before -> after, advice cards, Details, Save for this shot /
				  Save for all shots, Take a new picture, Start over, Adjust corners */
		PageSaved,     /* "Done. <camera> - <shot> now uses this colour fix", Check it, Calibrate another */
		PageCount
	};

	explicit ColorDock(QWidget *parent = nullptr);
	~ColorDock() override;

	ColorSession *session() const { return m_session; }
	PTZDevice *device() const; /* defined out of line: PTZDevice is incomplete here */

	/* The dock created by ptz_load_controls(), or nullptr */
	static ColorDock *instance() { return s_instance; }

public slots:
	/* The camera picked in the PTZ dock changed (nullptr: none) */
	void setDevice(PTZDevice *ptz);
	/* Shows and raises the dock with `ptz` and `preset_id` (or
	 * ColorSession::AllShots) picked on the first page. While a
	 * calibration is busy only the dock is raised; past the first page the
	 * operator is asked before the current calibration is dropped */
	void calibrate(PTZDevice *ptz, int preset_id);

private slots:
	void onSessionState(ColorSession::State state);
	void onFrameReady(const QImage &image);
	void onResultReady();
	void onSaved(bool for_shot);
	void onVerified();
	void onError(const QString &message);
	void onDetectionUpdated();
	void updateLiveBanner();

protected:
	/* Pause the live search while nobody can see it */
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;

private:
	void buildUi();
	QWidget *buildPickPage();
	QWidget *buildHoldPage();
	QWidget *buildCornersPage();
	QWidget *buildWorkingPage();
	QWidget *buildResultPage();
	QWidget *buildSavedPage();
	void showPage(Page page);
	void showPageForState();
	void updateHoldPage();
	/* session search, paused straight away if hidden; settle_ms after
	 * sending the camera to the shot (ColorSession::startDetecting) */
	void startDetecting(int settle_ms = 0);
	void updateCornersGrid(); /* grid of the session's chart on the corners page */
	QString detectHintText(ColorSession::DetectHint hint) const;
	void refreshCameraList();
	void refreshShotList();
	void selectCamera(PTZDevice *ptz);
	void selectShot(int preset_id);
	void updatePickTitle();
	void populateResult();
	void showAdvice();
	QString detailsText() const;
	QString wizardTitle() const; /* "<camera> - <shot>" of the running session */
	void clearError();
	void startClicked();
	void saveClicked(bool for_shot);
	void backToPick();
	void raiseDock();
	/* The session's camera or shot was deleted: leave the wizard (camera)
	 * or explain that only "all shots" can be saved (shot) */
	void checkSessionTarget();
	QString adviceText(const ptzcolor::AdviceItem &item) const; /* plain sentence */
	QString accuracyText(ptzcolor::Accuracy accuracy) const;

	static ColorDock *s_instance;

	ColorSession *m_session = nullptr;
	QPointer<PTZDevice> m_device;
	/* A camera picked in the PTZ dock while a calibration was running;
	 * applied when the dock is back on the first page */
	QPointer<PTZDevice> m_pendingDevice;
	bool m_hasPendingDevice = false;
	QList<QMetaObject::Connection> m_presetConnections;
	/* Watch the running session's camera and its shots */
	QList<QMetaObject::Connection> m_sessionConnections;
	bool m_shotGoneShown = false;
	QPointer<PTZDevice> m_shotListDevice; /* camera the shot list was built for */
	bool m_inWizard = false;              /* past the first page */
	bool m_fixShown = false;              /* result page: "Fix the colour" pressed */
	bool m_refreshing = false;
	QTimer *m_liveTimer = nullptr;

	QStackedWidget *m_stack = nullptr;
	QLabel *m_liveBanner = nullptr;
	QLabel *m_errorLabel = nullptr;

	/* PagePick */
	QLabel *m_cameraLabel = nullptr; /* "Calibrate <camera> - <shot>" */
	QLabel *m_noCameraLabel = nullptr;
	QComboBox *m_cameraCombo = nullptr;
	QComboBox *m_shotCombo = nullptr;
	QComboBox *m_chartCombo = nullptr;
	QPushButton *m_startButton = nullptr;

	/* PageHoldChart */
	QLabel *m_holdTitle = nullptr;
	ChartView *m_holdView = nullptr; /* read-only live preview */
	QLabel *m_holdStatus = nullptr;
	QLabel *m_holdHint = nullptr;
	QPushButton *m_holdRetry = nullptr;
	QPushButton *m_holdManual = nullptr;

	/* PageCorners */
	ChartView *m_chartView = nullptr;

	/* PageWorking */
	QLabel *m_workingLabel = nullptr;

	/* PageResult */
	QLabel *m_resultTitle = nullptr;
	QLabel *m_accuracyLabel = nullptr;
	QLabel *m_summaryLabel = nullptr;
	ColorSwatchGrid *m_swatches = nullptr;
	QLabel *m_swatchLegend = nullptr;
	QWidget *m_adviceCard = nullptr;
	QLabel *m_adviceCount = nullptr;
	QLabel *m_adviceLabel = nullptr;
	QPushButton *m_adviceNext = nullptr;
	QPushButton *m_fixButton = nullptr;
	QLabel *m_afterHint = nullptr;
	QPushButton *m_saveShotButton = nullptr;
	QPushButton *m_saveAllButton = nullptr;
	QPushButton *m_adjustButton = nullptr;
	QToolButton *m_detailsToggle = nullptr;
	QWidget *m_details = nullptr;
	QLabel *m_detailsLabel = nullptr;
	QCheckBox *m_colourOnly = nullptr;
	int m_adviceIndex = 0;

	/* PageSaved */
	QLabel *m_savedLabel = nullptr;
	QLabel *m_verifyLabel = nullptr;
};
