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
 * Phase 3: camera suggestions. When the reading shows something to fix on
 * the camera, the result page offers "Fix the camera"
 * (ColorSession::startSuggestions). PageSuggest then shows ONE card at a
 * time: a plain sentence with the change in camera terms ("F4 → F2.8") and
 * Apply / Skip, or, when the camera can't take the change (USB cameras, a
 * control that didn't confirm), numbered steps to do it by hand with
 * "Done, check again" / Skip. After each change the card is measured again
 * and the page says "Better ✓", or offers Undo. "Undo all" is always on the
 * page. When the camera is in range (or the operator leaves it as it is)
 * "Camera is set. Now add a final colour touch-up?" fits the colour-only
 * fix on the corrected camera (ColorSession::continueToColour) and the
 * result page offers Save. While the camera is on air or OBS is streaming
 * or recording the banner says camera changes will be seen, and every
 * Apply / Undo asks once more. Closing the dock gives the camera back.
 *
 * Phase 4: the phone page. "Use my phone" (below the wizard) opens a
 * PhoneDialog with a QR code and starts the PhoneBridge (src/phone/). The
 * phone mirrors and drives THIS wizard: phoneState() describes the page
 * from the same widgets the dock shows (texts, which buttons are shown
 * and enabled), phoneAction() presses the same buttons. Questions that
 * pop up a message box on the computer (on air, older fix, keep or put
 * back camera changes, moving a live camera) go through ask(): during a
 * phone action they are returned to the phone instead, which answers by
 * sending the action again with the answers ("confirm"). While a phone
 * is connected the live search keeps going when the dock is hidden.
 *
 * Phase 1 additions: a PageSaved page ("Done ... now uses this colour fix",
 * Check it, Calibrate another), ColorDock::instance() and calibrate() so the
 * PTZ dock's "Calibrate..." actions open this dock on a camera and shot.
 */
#pragma once

#include <QFrame>
#include <QJsonObject>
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
class PhoneBridge;
class PhoneDialog;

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
		PageSuggest,   /* Phase 3: one camera suggestion card, outcome, Undo / Undo all, colour touch-up */
		PageCount
	};

	explicit ColorDock(QWidget *parent = nullptr);
	~ColorDock() override;

	ColorSession *session() const { return m_session; }
	PTZDevice *device() const; /* defined out of line: PTZDevice is incomplete here */

	/* The dock created by ptz_load_controls(), or nullptr */
	static ColorDock *instance() { return s_instance; }

	/* ------------------------------------------------ phone page (Phase 4,
	 * color-dock-phone.cpp; JSON shapes in docs/phone-api.md). UI thread */
	/* The page as the phone shows it */
	QJsonObject phoneState() const;
	/* Runs {"action": ..., "confirm": {...}}; returns {"ok": true} or
	 * {"ok": false, "error": ..., "message": ..., "confirm": {...}} */
	QJsonObject phoneAction(const QJsonObject &request);
	/* The picture for the phone's preview and, when outline is set, the
	 * card corners (in that picture's pixels) to draw on it */
	bool phonePreviewSource(QImage *image, ptzcolor::Quad *quad, bool *outline) const;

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
	/* Phase 3 */
	void onSuggestionsChanged();
	void onOutcomeReady();
	void onApplyFailed(const QString &control);
	void onUndoAllFinished(bool ok, const QStringList &failed_controls);

protected:
	/* Closing the dock (its QDockWidget) gives the camera back */
	bool eventFilter(QObject *watched, QEvent *event) override;
	/* Pause the live search while nobody can see it */
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;

private:
	/* A question for the operator. On the computer: a message box with one
	 * button per choice plus `cancel`; returns the chosen value, or empty
	 * for cancel. During phoneAction(): the phone's answer for `id` from the
	 * request, or (none yet) records the question for the phone and returns
	 * empty. role: QMessageBox::ButtonRole, icon: QMessageBox::Icon */
	struct Choice {
		QString value;
		QString label;
		int role;
	};
	QString ask(const char *id, int icon, const QString &title, const QString &text, const QList<Choice> &choices,
		    const QString &cancel, bool default_cancel);
	void phoneClicked();
	void updatePhoneButton();
	/* A phone is connected: keep the live search going while hidden */
	bool phoneKeepsSearching() const;
	/* The buttons the phone can press, per page, in display order */
	struct PhoneButton {
		Page page;
		const char *action;
		QPushButton *button;
	};
	QList<PhoneButton> phoneButtons() const;
	/* The button is on the current page and not hidden (the dock itself
	 * may be hidden behind another tab) */
	bool shownOnPage(const QWidget *w) const;

	void buildUi();
	QWidget *buildPickPage();
	QWidget *buildHoldPage();
	QWidget *buildCornersPage();
	QWidget *buildWorkingPage();
	QWidget *buildResultPage();
	QWidget *buildSavedPage();
	QWidget *buildSuggestPage();
	void populateSuggest();
	/* On air / streaming / recording: asks before a camera change. True
	 * when the change may go ahead */
	bool confirmCameraChange();
	/* Cards the camera would get, for the result page (info cards left out) */
	int cameraSuggestionCount() const;
	/* Camera steps done: the colour touch-up on the corrected camera */
	void continueToColour();
	/* Leaving the camera steps (close, Start over, another calibration):
	 * when the camera was changed, asks "Put the camera back / Keep the
	 * changes / Stay" and leaves accordingly. False: stay */
	bool leaveCameraStepsAsked();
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
	bool m_wasLive = false; /* streaming or recording at the last poll */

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

	/* PageWorking */
	QPushButton *m_workingCancel = nullptr;

	/* PageResult (Phase 3) */
	QPushButton *m_cameraFixButton = nullptr; /* "Fix the camera" */

	/* PageSuggest */
	QLabel *m_suggestTitle = nullptr;
	QLabel *m_suggestPaused = nullptr;
	QLabel *m_suggestCount = nullptr;
	QWidget *m_outcomeRow = nullptr;
	QLabel *m_outcomeLabel = nullptr;
	QPushButton *m_outcomeUndo = nullptr;
	QLabel *m_noticeLabel = nullptr;
	QWidget *m_cardFrame = nullptr;
	QLabel *m_cardText = nullptr;
	QLabel *m_cardChange = nullptr;
	QLabel *m_cardByHand = nullptr;
	QLabel *m_cardSteps = nullptr;
	QPushButton *m_applyButton = nullptr;
	QPushButton *m_checkAgainButton = nullptr;
	QPushButton *m_skipButton = nullptr;
	QWidget *m_settledFrame = nullptr;
	QLabel *m_settledLabel = nullptr;
	QPushButton *m_continueButton = nullptr;
	QPushButton *m_leaveButton = nullptr;
	QPushButton *m_undoAllButton = nullptr;
	QString m_notice;                /* Undo all result, shown until the next action */
	QString m_failedLabel;           /* control the camera didn't take (last Apply) */
	QPointer<QWidget> m_watchedDock; /* QDockWidget with the event filter */

	/* Buttons built as locals before Phase 4, kept for the phone page */
	QPushButton *m_holdBack = nullptr;
	QPushButton *m_cornersRetake = nullptr;
	QPushButton *m_cornersBack = nullptr;
	QPushButton *m_resultRetake = nullptr;
	QPushButton *m_resultOver = nullptr;
	QPushButton *m_savedCheck = nullptr;
	QPushButton *m_savedAnother = nullptr;
	QPushButton *m_suggestOver = nullptr;

	/* Phone page */
	QPushButton *m_phoneButton = nullptr;
	PhoneBridge *m_phone = nullptr;
	QPointer<PhoneDialog> m_phoneDialog;
	/* Set while phoneAction() runs: the phone's answers, and the question
	 * ask() could not answer from them */
	const QJsonObject *m_phoneAnswers = nullptr;
	QJsonObject m_phoneQuestion;
};
