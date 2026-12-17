/* Camera colour calibration - the "Camera colour" dock
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See color-dock.hpp.
 */
#include "color-dock.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QCheckBox>
#include <QComboBox>
#include <QDockWidget>
#include <QEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QJsonArray>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include "chart-view.hpp"
#include "phone/phone-bridge.hpp"
#include "phone/phone-dialog.hpp"
#include "ptz-device.hpp"
#include "ptz-list-model.hpp"

/* ------------------------------------------------------------------ helpers */

namespace {

/* After sending the camera to the shot: frames asked for within this many
 * ms never make the card "held steady" (the move, then the shot's
 * exposure and white balance settling). The first read then comes at
 * least about 4 s after the recall */
constexpr int kRecallSettleMs = 3000;

QString tr_text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QString tr_text(const QString &key)
{
	return QString::fromUtf8(obs_module_text(key.toUtf8().constData()));
}

QPushButton *big_button(const char *key, bool primary, QWidget *parent)
{
	auto *b = new QPushButton(tr_text(key), parent);
	b->setMinimumHeight(primary ? 40 : 32);
	if (primary) {
		QFont f = b->font();
		f.setBold(true);
		b->setFont(f);
		b->setDefault(true);
	}
	return b;
}

QLabel *wrap_label(QWidget *parent, double scale = 1.0, bool bold = false)
{
	auto *l = new QLabel(parent);
	l->setWordWrap(true);
	l->setTextFormat(Qt::PlainText);
	if (scale != 1.0 || bold) {
		QFont f = l->font();
		if (scale != 1.0 && f.pointSizeF() > 0)
			f.setPointSizeF(f.pointSizeF() * scale);
		f.setBold(bold);
		l->setFont(f);
	}
	return l;
}

QColor to_qcolor(const ptzcolor::Vec3 &enc)
{
	auto c = [](double v) {
		return (int)std::lround(std::clamp(v, 0.0, 1.0) * 255.0);
	};
	return QColor(c(enc[0]), c(enc[1]), c(enc[2]));
}

QString signed_number(double v, int decimals)
{
	QString s = QString::number(v, 'f', decimals);
	if (v > 0)
		s.prepend(QLatin1Char('+'));
	return s;
}

const char *advice_key(ptzcolor::AdviceKind kind)
{
	switch (kind) {
	case ptzcolor::AdviceKind::NoGrays:
		return "PTZ.Colour.Advice.NoGrays";
	case ptzcolor::AdviceKind::WhiteClipped:
		return "PTZ.Colour.Advice.WhiteClipped";
	case ptzcolor::AdviceKind::TooDark:
		return "PTZ.Colour.Advice.TooDark";
	case ptzcolor::AdviceKind::TooBright:
		return "PTZ.Colour.Advice.TooBright";
	case ptzcolor::AdviceKind::TooWarm:
		return "PTZ.Colour.Advice.TooWarm";
	case ptzcolor::AdviceKind::TooCool:
		return "PTZ.Colour.Advice.TooCool";
	case ptzcolor::AdviceKind::TintGreen:
		return "PTZ.Colour.Advice.TintGreen";
	case ptzcolor::AdviceKind::TintMagenta:
		return "PTZ.Colour.Advice.TintMagenta";
	case ptzcolor::AdviceKind::BlacksLifted:
		return "PTZ.Colour.Advice.BlacksLifted";
	case ptzcolor::AdviceKind::BlacksCrushed:
		return "PTZ.Colour.Advice.BlacksCrushed";
	case ptzcolor::AdviceKind::ColoursMuted:
		return "PTZ.Colour.Advice.ColoursMuted";
	case ptzcolor::AdviceKind::ColoursStrong:
		return "PTZ.Colour.Advice.ColoursStrong";
	case ptzcolor::AdviceKind::AlreadyClose:
		break;
	}
	return "PTZ.Colour.Advice.AlreadyClose";
}

bool advice_is_change(ptzcolor::AdviceKind kind)
{
	return kind != ptzcolor::AdviceKind::AlreadyClose && kind != ptzcolor::AdviceKind::NoGrays;
}

} // namespace

/* ------------------------------------------------------------------ swatches */

/* The card as read: one cell per patch in chart layout, the top half the
 * camera's colour, the bottom half the reference. Painted only, no input */
class ColorSwatchGrid : public QWidget {
public:
	struct Cell {
		QColor top;
		QColor bottom;
		bool valid = false;
	};

	explicit ColorSwatchGrid(QWidget *parent) : QWidget(parent)
	{
		setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
		setMinimumHeight(120);
	}

	void setCells(int columns, int rows, std::vector<Cell> cells)
	{
		m_columns = std::max(1, columns);
		m_rows = std::max(1, rows);
		m_cells = std::move(cells);
		updateGeometry();
		update();
	}

	bool hasHeightForWidth() const override { return true; }
	int heightForWidth(int w) const override
	{
		/* Square cells, at most 44 px */
		int cell = std::min(44, std::max(12, w / m_columns));
		return cell * m_rows + 2;
	}
	QSize sizeHint() const override { return QSize(4 * 40, heightForWidth(4 * 40)); }

protected:
	void resizeEvent(QResizeEvent *event) override
	{
		QWidget::resizeEvent(event);
		int h = heightForWidth(width());
		if (minimumHeight() != h)
			setMinimumHeight(h);
	}

	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing, true);
		int cell = std::min(44, std::max(12, width() / m_columns));
		int x0 = (width() - cell * m_columns) / 2;
		for (int c = 0; c < m_columns; c++) {
			for (int r = 0; r < m_rows; r++) {
				size_t i = (size_t)(c * m_rows + r);
				QRectF rc(x0 + c * cell + 1, 1 + r * cell, cell - 2, cell - 2);
				if (i >= m_cells.size() || !m_cells[i].valid) {
					p.fillRect(rc, QColor(60, 60, 60));
					continue;
				}
				QRectF top(rc.left(), rc.top(), rc.width(), rc.height() / 2.0);
				QRectF bottom(rc.left(), rc.top() + rc.height() / 2.0, rc.width(), rc.height() / 2.0);
				p.fillRect(top, m_cells[i].top);
				p.fillRect(bottom, m_cells[i].bottom);
				p.setPen(QPen(QColor(0, 0, 0, 120), 1.0));
				p.drawRect(rc);
			}
		}
	}

private:
	int m_columns = 4;
	int m_rows = 6;
	std::vector<Cell> m_cells;
};

/* ------------------------------------------------------------------ dock */

ColorDock *ColorDock::s_instance = nullptr;

ColorDock::ColorDock(QWidget *parent) : QFrame(parent)
{
	m_session = new ColorSession(this);
	buildUi();

	connect(m_session, &ColorSession::stateChanged, this, &ColorDock::onSessionState);
	connect(m_session, &ColorSession::frameReady, this, &ColorDock::onFrameReady);
	connect(m_session, &ColorSession::quadChanged, this,
		[this](const ptzcolor::Quad &q) { m_chartView->setQuad(q); });
	connect(m_session, &ColorSession::resultReady, this, &ColorDock::onResultReady);
	connect(m_session, &ColorSession::saved, this, &ColorDock::onSaved);
	connect(m_session, &ColorSession::verified, this, &ColorDock::onVerified);
	connect(m_session, &ColorSession::error, this, &ColorDock::onError);
	connect(m_session, &ColorSession::detectionUpdated, this, &ColorDock::onDetectionUpdated);
	connect(m_session, &ColorSession::suggestionsChanged, this, &ColorDock::onSuggestionsChanged);
	connect(m_session, &ColorSession::outcomeReady, this, &ColorDock::onOutcomeReady);
	connect(m_session, &ColorSession::applyFailed, this, &ColorDock::onApplyFailed);
	connect(m_session, &ColorSession::undoAllFinished, this, &ColorDock::onUndoAllFinished);
	connect(m_session, &ColorSession::leaseChanged, this, [this](bool) {
		if (m_session->state() == ColorSession::State::Suggesting)
			populateSuggest();
	});
	connect(m_chartView, &ChartView::quadChanged, this, [this](const ptzcolor::Quad &q) {
		if (m_session->state() == ColorSession::State::PlaceCorners)
			m_session->setQuad(q);
	});

	/* Cameras come and go in PTZ Controls */
	connect(&ptzDeviceList, &QAbstractItemModel::rowsInserted, this, &ColorDock::refreshCameraList);
	connect(&ptzDeviceList, &QAbstractItemModel::rowsRemoved, this, &ColorDock::refreshCameraList);
	connect(&ptzDeviceList, &QAbstractItemModel::modelReset, this, &ColorDock::refreshCameraList);
	connect(&ptzDeviceList, &QAbstractItemModel::dataChanged, this, &ColorDock::refreshCameraList);

	/* On-air and streaming state has no single signal; a slow poll is
	 * cheap and always right */
	m_liveTimer = new QTimer(this);
	m_liveTimer->setInterval(1000);
	connect(m_liveTimer, &QTimer::timeout, this, &ColorDock::updateLiveBanner);
	m_liveTimer->start();

	refreshCameraList();
	showPage(PagePick);
	updateLiveBanner();
	s_instance = this;
}

ColorDock::~ColorDock()
{
	if (s_instance == this)
		s_instance = nullptr;
	/* The phone page's threads never outlive the dock */
	if (m_phone)
		m_phone->stop();
}

PTZDevice *ColorDock::device() const
{
	return m_device;
}

/* ------------------------------------------------------------------ building */

void ColorDock::buildUi()
{
	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(6, 6, 6, 6);

	m_liveBanner = wrap_label(this, 1.0, true);
	m_liveBanner->setStyleSheet("QLabel { background: #f2c94c; color: #222; border-radius: 4px; padding: 6px; }");
	m_liveBanner->hide();
	layout->addWidget(m_liveBanner);

	m_errorLabel = wrap_label(this);
	m_errorLabel->setStyleSheet("QLabel { background: #8a2b2b; color: white; border-radius: 4px; padding: 6px; }");
	m_errorLabel->hide();
	layout->addWidget(m_errorLabel);

	m_stack = new QStackedWidget(this);
	m_stack->addWidget(buildPickPage());
	m_stack->addWidget(buildHoldPage());
	m_stack->addWidget(buildCornersPage());
	m_stack->addWidget(buildWorkingPage());
	m_stack->addWidget(buildResultPage());
	m_stack->addWidget(buildSavedPage());
	m_stack->addWidget(buildSuggestPage());
	layout->addWidget(m_stack, 1);

	/* Phase 4: the person holding the card can do it all from a phone */
	m_phone = new PhoneBridge(this);
	m_phoneButton = new QPushButton(tr_text("PTZ.Phone.Button"), this);
	m_phoneButton->setMinimumHeight(28);
	layout->addWidget(m_phoneButton);
	connect(m_phoneButton, &QPushButton::clicked, this, &ColorDock::phoneClicked);
	connect(m_phone, &PhoneBridge::runningChanged, this, [this](bool running) {
		updatePhoneButton();
		/* The phone kept the search going while the dock was hidden */
		if (!running && !isVisible())
			m_session->setDetectPaused(true);
	});
	connect(m_phone, &PhoneBridge::pairingChanged, this, [this]() {
		updatePhoneButton();
		if (phoneKeepsSearching())
			m_session->setDetectPaused(false);
		else if (!isVisible())
			m_session->setDetectPaused(true);
	});
	connect(m_phone, &PhoneBridge::stoppedIdle, this, [this]() {
		m_errorLabel->setText(tr_text("PTZ.Phone.StoppedIdle"));
		m_errorLabel->show();
	});
}

QWidget *ColorDock::buildPickPage()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);

	m_cameraLabel = wrap_label(page, 1.3, true);
	v->addWidget(m_cameraLabel);

	m_noCameraLabel = wrap_label(page);
	m_noCameraLabel->setText(tr_text("PTZ.Colour.NoCamera"));
	v->addWidget(m_noCameraLabel);

	auto *form = new QFormLayout();
	m_cameraCombo = new QComboBox(page);
	m_shotCombo = new QComboBox(page);
	m_chartCombo = new QComboBox(page);
	/* Empty data: look for any card (the default) */
	m_chartCombo->addItem(tr_text("PTZ.Colour.Chart.Auto"), QString());
	for (const auto &chart : ptzcolor::charts())
		m_chartCombo->addItem(tr_text(QStringLiteral("PTZ.Colour.Chart.") + QString::fromStdString(chart.id)),
				      QString::fromStdString(chart.id));
	form->addRow(tr_text("PTZ.Colour.Pick.Camera"), m_cameraCombo);
	form->addRow(tr_text("PTZ.Colour.Pick.Shot"), m_shotCombo);
	form->addRow(tr_text("PTZ.Colour.Pick.Chart"), m_chartCombo);
	v->addLayout(form);

	m_startButton = big_button("PTZ.Colour.Pick.Start", true, page);
	v->addWidget(m_startButton);
	v->addStretch(1);

	connect(m_cameraCombo, &QComboBox::currentIndexChanged, this, [this]() {
		if (m_refreshing)
			return;
		m_device = ptzDeviceList.getDeviceByName(m_cameraCombo->currentData().toString());
		refreshShotList();
	});
	connect(m_shotCombo, &QComboBox::currentIndexChanged, this, [this]() {
		if (!m_refreshing)
			updatePickTitle();
	});
	connect(m_startButton, &QPushButton::clicked, this, &ColorDock::startClicked);
	return page;
}

QWidget *ColorDock::buildHoldPage()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);
	m_holdTitle = wrap_label(page);
	v->addWidget(m_holdTitle);
	auto *heading = wrap_label(page, 1.3, true);
	heading->setText(tr_text("PTZ.Colour.Hold.Title"));
	v->addWidget(heading);
	auto *text = wrap_label(page);
	text->setText(tr_text("PTZ.Colour.Hold.Text"));
	v->addWidget(text);

	/* Live picture, read-only; the outline appears when the card is found */
	m_holdView = new ChartView(page);
	m_holdView->setEditable(false);
	m_holdView->setQuadVisible(false);
	v->addWidget(m_holdView, 1);

	m_holdStatus = wrap_label(page, 1.1, true);
	v->addWidget(m_holdStatus);
	m_holdHint = wrap_label(page);
	m_holdHint->setStyleSheet("QLabel { background: rgba(242, 201, 76, 40); border-radius: 4px; padding: 6px; }");
	m_holdHint->hide();
	v->addWidget(m_holdHint);

	m_holdRetry = big_button("PTZ.Colour.Hold.Retry", true, page);
	m_holdRetry->hide();
	v->addWidget(m_holdRetry);
	m_holdManual = big_button("PTZ.Colour.Hold.Manual", false, page);
	m_holdManual->hide();
	v->addWidget(m_holdManual);
	auto *back = m_holdBack = big_button("PTZ.Colour.Back", false, page);
	v->addWidget(back);

	connect(m_holdRetry, &QPushButton::clicked, this, [this]() {
		clearError();
		startDetecting();
	});
	connect(m_holdManual, &QPushButton::clicked, this, [this]() {
		clearError();
		m_session->placeCornersManually();
	});
	connect(back, &QPushButton::clicked, this, &ColorDock::backToPick);
	return page;
}

QWidget *ColorDock::buildCornersPage()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);
	auto *text = wrap_label(page, 1.0, true);
	text->setText(tr_text("PTZ.Colour.Corners.Text"));
	v->addWidget(text);
	auto *hint = wrap_label(page);
	hint->setText(tr_text("PTZ.Colour.Corners.Hint"));
	v->addWidget(hint);
	m_chartView = new ChartView(page);
	v->addWidget(m_chartView, 1);
	auto *read = big_button("PTZ.Colour.Corners.Read", true, page);
	v->addWidget(read);
	auto *row = new QHBoxLayout();
	auto *retake = m_cornersRetake = big_button("PTZ.Colour.Corners.Retake", false, page);
	auto *back = m_cornersBack = big_button("PTZ.Colour.Back", false, page);
	row->addWidget(retake);
	row->addWidget(back);
	v->addLayout(row);

	connect(read, &QPushButton::clicked, this, [this]() {
		clearError();
		m_fixShown = false;
		m_session->setQuad(m_chartView->quad());
		m_session->read();
	});
	connect(retake, &QPushButton::clicked, this, [this]() {
		clearError();
		m_session->capture();
	});
	connect(back, &QPushButton::clicked, this, &ColorDock::backToPick);
	return page;
}

QWidget *ColorDock::buildWorkingPage()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);
	v->addStretch(1);
	m_workingLabel = wrap_label(page, 1.2, true);
	m_workingLabel->setAlignment(Qt::AlignCenter);
	v->addWidget(m_workingLabel);
	auto *busy = new QProgressBar(page);
	busy->setRange(0, 0); /* indeterminate */
	busy->setTextVisible(false);
	v->addWidget(busy);
	m_workingCancel = big_button("PTZ.Colour.Cancel", false, page);
	v->addWidget(m_workingCancel);
	v->addStretch(1);
	/* During the camera steps Cancel goes back to the card (or does
	 * nothing while a change is being sent: it is hidden then) */
	connect(m_workingCancel, &QPushButton::clicked, this, [this]() { m_session->cancelStep(); });
	return page;
}

QWidget *ColorDock::buildResultPage()
{
	auto *scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	auto *page = new QWidget(scroll);
	auto *v = new QVBoxLayout(page);

	m_resultTitle = wrap_label(page);
	v->addWidget(m_resultTitle);
	m_accuracyLabel = wrap_label(page, 1.4, true);
	v->addWidget(m_accuracyLabel);
	m_summaryLabel = wrap_label(page);
	v->addWidget(m_summaryLabel);

	m_swatches = new ColorSwatchGrid(page);
	v->addWidget(m_swatches);
	m_swatchLegend = wrap_label(page, 0.9);
	v->addWidget(m_swatchLegend);

	/* One camera tip at a time */
	m_adviceCard = new QFrame(page);
	static_cast<QFrame *>(m_adviceCard)->setFrameShape(QFrame::StyledPanel);
	auto *card = new QVBoxLayout(m_adviceCard);
	m_adviceCount = wrap_label(m_adviceCard, 0.9);
	card->addWidget(m_adviceCount);
	m_adviceLabel = wrap_label(m_adviceCard, 1.1);
	card->addWidget(m_adviceLabel);
	auto *note = wrap_label(m_adviceCard, 0.9);
	note->setText(tr_text("PTZ.Colour.Result.TipsNote"));
	card->addWidget(note);
	m_adviceNext = big_button("PTZ.Colour.Result.Next", false, m_adviceCard);
	card->addWidget(m_adviceNext);
	v->addWidget(m_adviceCard);

	/* Phase 3: fix the camera's own settings first, card by card */
	m_cameraFixButton = big_button("PTZ.Colour.Suggest.Start", true, page);
	m_cameraFixButton->hide();
	v->addWidget(m_cameraFixButton);
	m_fixButton = big_button("PTZ.Colour.Result.Fix", true, page);
	v->addWidget(m_fixButton);
	m_afterHint = wrap_label(page);
	v->addWidget(m_afterHint);
	m_saveShotButton = big_button("PTZ.Colour.Result.SaveShot", true, page);
	v->addWidget(m_saveShotButton);
	m_saveAllButton = big_button("PTZ.Colour.Result.SaveAll", false, page);
	v->addWidget(m_saveAllButton);

	auto *row = new QHBoxLayout();
	auto *retake = m_resultRetake = big_button("PTZ.Colour.Corners.Retake", false, page);
	auto *over = m_resultOver = big_button("PTZ.Colour.Result.StartOver", false, page);
	row->addWidget(retake);
	row->addWidget(over);
	v->addLayout(row);

	/* The card was found automatically; let the operator correct it */
	m_adjustButton = new QPushButton(tr_text("PTZ.Colour.Result.Adjust"), page);
	m_adjustButton->setFlat(true);
	m_adjustButton->setCursor(Qt::PointingHandCursor);
	v->addWidget(m_adjustButton, 0, Qt::AlignLeft);

	/* Numbers only in here, collapsed by default */
	m_detailsToggle = new QToolButton(page);
	m_detailsToggle->setText(tr_text("PTZ.Colour.Result.Details"));
	m_detailsToggle->setCheckable(true);
	m_detailsToggle->setChecked(false);
	m_detailsToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	m_detailsToggle->setArrowType(Qt::RightArrow);
	m_detailsToggle->setAutoRaise(true);
	v->addWidget(m_detailsToggle);
	m_details = new QWidget(page);
	auto *dv = new QVBoxLayout(m_details);
	dv->setContentsMargins(12, 0, 0, 0);
	m_detailsLabel = wrap_label(m_details, 0.9);
	m_detailsLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	dv->addWidget(m_detailsLabel);
	m_colourOnly = new QCheckBox(tr_text("PTZ.Colour.Details.ColourOnly"), m_details);
	dv->addWidget(m_colourOnly);
	m_details->hide();
	v->addWidget(m_details);
	v->addStretch(1);

	scroll->setWidget(page);

	connect(m_adviceNext, &QPushButton::clicked, this, [this]() {
		m_adviceIndex++;
		showAdvice();
	});
	connect(m_fixButton, &QPushButton::clicked, this, [this]() {
		m_fixShown = true;
		populateResult();
	});
	connect(m_cameraFixButton, &QPushButton::clicked, this, [this]() {
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		m_session->startSuggestions();
	});
	connect(m_saveShotButton, &QPushButton::clicked, this, [this]() { saveClicked(true); });
	connect(m_saveAllButton, &QPushButton::clicked, this, [this]() { saveClicked(false); });
	connect(retake, &QPushButton::clicked, this, [this]() {
		/* Find the card again in the live picture */
		clearError();
		m_fixShown = false;
		startDetecting();
	});
	connect(over, &QPushButton::clicked, this, &ColorDock::backToPick);
	connect(m_adjustButton, &QPushButton::clicked, this, [this]() {
		clearError();
		m_fixShown = false;
		m_session->adjustCorners();
	});
	connect(m_detailsToggle, &QToolButton::toggled, this, [this](bool on) {
		m_detailsToggle->setArrowType(on ? Qt::DownArrow : Qt::RightArrow);
		m_details->setVisible(on);
	});
	connect(m_colourOnly, &QCheckBox::toggled, this, [this](bool on) {
		m_session->setMode(on ? ptzcolor::FitMode::Colour : ptzcolor::FitMode::Full);
		if (m_session->state() == ColorSession::State::ShowResult && !m_session->isSaved()) {
			clearError();
			m_session->read();
		}
	});
	return scroll;
}

QWidget *ColorDock::buildSavedPage()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);
	m_savedLabel = wrap_label(page, 1.2, true);
	v->addWidget(m_savedLabel);
	auto *hint = wrap_label(page);
	hint->setText(tr_text("PTZ.Colour.Result.CheckHint"));
	v->addWidget(hint);
	m_verifyLabel = wrap_label(page, 1.1);
	m_verifyLabel->hide();
	v->addWidget(m_verifyLabel);
	auto *check = m_savedCheck = big_button("PTZ.Colour.Result.Verify", true, page);
	v->addWidget(check);
	auto *another = m_savedAnother = big_button("PTZ.Colour.Result.Another", false, page);
	v->addWidget(another);
	v->addStretch(1);

	connect(check, &QPushButton::clicked, this, [this]() {
		clearError();
		m_session->verify();
	});
	connect(another, &QPushButton::clicked, this, &ColorDock::backToPick);
	return page;
}

/* ------------------------------------------------------------------ camera and shot */

void ColorDock::setDevice(PTZDevice *ptz)
{
	if (m_inWizard || m_session->isBusy()) {
		/* Don't pull the camera away from a calibration in progress */
		m_pendingDevice = ptz;
		m_hasPendingDevice = true;
		return;
	}
	selectCamera(ptz);
}

void ColorDock::calibrate(PTZDevice *ptz, int preset_id)
{
	raiseDock();
	if (m_session->isBusy())
		return;
	if (m_inWizard && m_session->cameraChangesMade()) {
		/* The camera was changed: put it back, or keep the changes */
		if (!leaveCameraStepsAsked() || m_session->isBusy())
			return;
		backToPick();
	} else if (m_inWizard) {
		/* Don't throw away corners or an unsaved fix without asking */
		QMessageBox box(this);
		box.setIcon(QMessageBox::Question);
		box.setWindowTitle(tr_text("PTZ.Colour.Stop.Title"));
		box.setText(tr_text("PTZ.Colour.Stop.Text"));
		QPushButton *stop = box.addButton(tr_text("PTZ.Colour.Stop.Stop"), QMessageBox::AcceptRole);
		box.addButton(tr_text("PTZ.Colour.Stop.Keep"), QMessageBox::RejectRole);
		box.exec();
		if (box.clickedButton() != stop || m_session->isBusy())
			return;
		backToPick();
	}
	m_session->cancel();
	m_inWizard = false;
	m_hasPendingDevice = false;
	clearError();
	selectCamera(ptz);
	selectShot(preset_id);
	showPage(PagePick);
}

void ColorDock::raiseDock()
{
	for (QWidget *w = parentWidget(); w; w = w->parentWidget()) {
		if (auto *dock = qobject_cast<QDockWidget *>(w)) {
			dock->show();
			dock->raise();
			dock->activateWindow();
			return;
		}
	}
	show();
	raise();
}

void ColorDock::selectCamera(PTZDevice *ptz)
{
	if (!ptz) {
		updatePickTitle();
		return;
	}
	int idx = m_cameraCombo->findData(ptz->objectName());
	if (idx < 0) {
		refreshCameraList();
		idx = m_cameraCombo->findData(ptz->objectName());
	}
	if (idx >= 0 && idx != m_cameraCombo->currentIndex()) {
		m_cameraCombo->setCurrentIndex(idx); /* refreshes the shots */
	} else if (idx >= 0 && m_device != ptz) {
		m_device = ptz;
		refreshShotList();
	}
}

void ColorDock::selectShot(int preset_id)
{
	int idx = m_shotCombo->findData(preset_id);
	if (idx < 0)
		idx = m_shotCombo->findData(ColorSession::AllShots);
	if (idx >= 0)
		m_shotCombo->setCurrentIndex(idx);
	updatePickTitle();
}

void ColorDock::checkSessionTarget()
{
	if (!m_inWizard)
		return;
	PTZDevice *ptz = m_session->device();
	if (!ptz) {
		backToPick();
		m_errorLabel->setText(tr_text("PTZ.Colour.Error.CameraGone"));
		m_errorLabel->show();
		return;
	}
	int preset = m_session->presetId();
	if (preset >= 0 && !ColorSession::presetExists(ptz, preset)) {
		if (!m_shotGoneShown) {
			m_shotGoneShown = true;
			m_errorLabel->setText(tr_text("PTZ.Colour.Error.ShotGone"));
			m_errorLabel->show();
		}
		/* Hides "Save for this shot" */
		populateResult();
	}
}

void ColorDock::refreshCameraList()
{
	checkSessionTarget();
	QString current = m_device ? m_device->objectName() : m_cameraCombo->currentData().toString();
	QStringList names = ptzDeviceList.getDeviceNames();
	QStringList shown;
	for (int i = 0; i < m_cameraCombo->count(); i++)
		shown << m_cameraCombo->itemData(i).toString();
	if (names == shown && m_cameraCombo->count() > 0 && m_device) {
		/* Only a status change (live, connected): nothing to rebuild */
		updatePickTitle();
		return;
	}
	m_refreshing = true;
	m_cameraCombo->clear();
	for (const QString &name : names)
		m_cameraCombo->addItem(name, name);
	int idx = m_cameraCombo->findData(current);
	if (idx < 0 && m_cameraCombo->count() > 0)
		idx = 0;
	m_cameraCombo->setCurrentIndex(idx);
	m_refreshing = false;

	PTZDevice *ptz = idx >= 0 ? ptzDeviceList.getDeviceByName(m_cameraCombo->itemData(idx).toString()) : nullptr;
	bool any = m_cameraCombo->count() > 0;
	m_noCameraLabel->setVisible(!any);
	m_cameraCombo->setEnabled(any);
	if (ptz != m_device || m_shotCombo->count() == 0) {
		m_device = ptz;
		refreshShotList();
	} else {
		updatePickTitle();
	}
}

void ColorDock::refreshShotList()
{
	for (const auto &c : m_presetConnections)
		disconnect(c);
	m_presetConnections.clear();

	int previous = m_shotCombo->count() > 0 ? m_shotCombo->currentData().toInt() : -2;
	PTZDevice *ptz = m_device;
	m_refreshing = true;
	m_shotCombo->clear();
	if (ptz) {
		PTZPresetListModel *model = ptz->presets();
		for (int row = 0; row < model->rowCount(); row++) {
			int id = model->getPresetId(model->index(row, 0));
			if (id < 0)
				continue;
			QString name = ptz->presetName((size_t)id);
			if (name.isEmpty())
				name = QString(obs_module_text("PTZ.Colour.Shot.Numbered")).arg(id + 1);
			m_shotCombo->addItem(name, id);
		}
		auto refresh = [this]() {
			if (!m_inWizard)
				refreshShotList();
		};
		m_presetConnections << connect(model, &QAbstractItemModel::rowsInserted, this, refresh);
		m_presetConnections << connect(model, &QAbstractItemModel::rowsRemoved, this, refresh);
		m_presetConnections << connect(model, &QAbstractItemModel::rowsMoved, this, refresh);
		m_presetConnections << connect(model, &QAbstractItemModel::modelReset, this, refresh);
		m_presetConnections << connect(model, &QAbstractItemModel::dataChanged, this, refresh);
		m_presetConnections << connect(ptz, &PTZDevice::presetRecalled, this, [this](int id) {
			/* Follow the shot on the camera while choosing */
			if (!m_inWizard && !m_session->isBusy())
				selectShot(id);
		});
	}
	m_shotCombo->addItem(tr_text("PTZ.Colour.Shot.AllMain"), ColorSession::AllShots);
	m_refreshing = false;

	/* Same camera: keep what was picked. New camera: the shot it was last
	 * sent to (selectShot falls back to "All shots") */
	bool same_camera = ptz && m_shotListDevice == ptz;
	m_shotListDevice = ptz;
	int want = ColorSession::AllShots;
	if (same_camera && previous != -2 && m_shotCombo->findData(previous) >= 0)
		want = previous;
	else if (ptz)
		want = ptz->lastRecalledPreset();
	selectShot(want);
	m_startButton->setEnabled(ptz != nullptr);
}

void ColorDock::updatePickTitle()
{
	if (!m_device) {
		m_cameraLabel->clear();
		m_startButton->setEnabled(false);
		return;
	}
	m_cameraLabel->setText(QString(obs_module_text("PTZ.Colour.Pick.Title"))
				       .arg(m_device->objectName(), m_shotCombo->currentText()));
	m_startButton->setEnabled(true);
}

/* ------------------------------------------------------------------ actions */

void ColorDock::startClicked()
{
	clearError();
	PTZDevice *ptz = m_device;
	if (!ptz)
		return;
	int preset = m_shotCombo->currentData().toInt();

	/* The camera has to be at the shot being calibrated. Moving a camera
	 * that is on air is visible, so ask first */
	bool recalled = false;
	if (preset >= 0 && preset != ptz->lastRecalledPreset()) {
		if (ptz->isLive() &&
		    ask("move", QMessageBox::Question, tr_text("PTZ.Colour.Pick.MoveTitle"),
			QString(obs_module_text("PTZ.Colour.Pick.MoveLive")).arg(m_shotCombo->currentText()),
			{{QStringLiteral("yes"), tr_text("PTZ.Colour.Pick.Move"), QMessageBox::AcceptRole}},
			tr_text("PTZ.Colour.Cancel"), false) != QLatin1String("yes"))
			return;
		QMetaObject::invokeMethod(ptz, "presetRecallNow", Q_ARG(int, preset));
		recalled = true;
	}

	m_fixShown = false;
	QString chart_choice = m_chartCombo->currentData().toString();
	if (chart_choice.isEmpty())
		m_session->setChartAutomatic();
	else
		m_session->setChart(chart_choice.toStdString());
	m_session->setMode(m_colourOnly->isChecked() ? ptzcolor::FitMode::Colour : ptzcolor::FitMode::Full);
	m_chartView->clearSpots();
	m_chartView->setImage(QImage());
	m_holdView->setImage(QImage());
	m_holdView->setQuadVisible(false);
	if (!m_session->start(ptz, preset))
		return;      /* error() already shown */
	updateCornersGrid(); /* start() may pick the shot's last chart */
	m_inWizard = true;
	m_shotGoneShown = false;
	for (const auto &c : m_sessionConnections)
		disconnect(c);
	m_sessionConnections.clear();
	/* Deferred: during destroyed() the device is half torn down */
	m_sessionConnections << connect(ptz, &QObject::destroyed, this,
					[this]() { QTimer::singleShot(0, this, &ColorDock::checkSessionTarget); });
	PTZPresetListModel *presets = ptz->presets();
	m_sessionConnections
		<< connect(presets, &QAbstractItemModel::rowsRemoved, this, &ColorDock::checkSessionTarget);
	m_sessionConnections << connect(presets, &QAbstractItemModel::modelReset, this, &ColorDock::checkSessionTarget);
	m_holdTitle->setText(wizardTitle());
	showPage(PageHoldChart);
	updateLiveBanner();
	/* After a recall the camera moves, and may then restore the shot's
	 * exposure and white balance: give it time before a card counts as
	 * held steady */
	startDetecting(recalled ? kRecallSettleMs : 0);
	updateHoldPage();
}

void ColorDock::startDetecting(int settle_ms)
{
	if (!m_session->startDetecting(settle_ms))
		return;
	if (!isVisible() && !phoneKeepsSearching())
		m_session->setDetectPaused(true);
}

void ColorDock::updateCornersGrid()
{
	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_session->chartId());
	if (!chart)
		chart = &ptzcolor::defaultChart();
	m_chartView->setGrid(chart->columns(), chart->rows);
}

void ColorDock::saveClicked(bool for_shot)
{
	clearError();
	PTZDevice *ptz = m_session->device();
	if (!ptz) {
		checkSessionTarget();
		return;
	}
	if (for_shot && !m_session->canSaveForShot()) {
		m_errorLabel->setText(tr_text("PTZ.Colour.Error.ShotGone"));
		m_errorLabel->show();
		populateResult();
		return;
	}

	/* Saving the fix for the shot on air changes what viewers see. The
	 * default reaches it unless the shot has its own fix or picked .cube */
	int current = ptz->lastRecalledPreset();
	bool changes_picture = for_shot ? current == m_session->presetId()
					: ColorSession::presetModelJson(ptz, current).isEmpty() &&
						  (current < 0 || ptz->presetLut(current).isEmpty());
	if (changes_picture && ptz->isLive() &&
	    ask("save_onair", QMessageBox::Question, tr_text("PTZ.Colour.Save.OnAirTitle"),
		tr_text("PTZ.Colour.Save.OnAir"),
		{{QStringLiteral("yes"), tr_text("PTZ.Colour.Save.Save"), QMessageBox::AcceptRole}},
		tr_text("PTZ.Colour.Cancel"), false) != QLatin1String("yes"))
		return;

	/* Never stack two corrections: an enabled "Apply LUT" filter is an
	 * older fix */
	if (ColorSession::olderCorrectionCount(ptz) > 0) {
		if (ask("older", QMessageBox::Question, tr_text("PTZ.Colour.Save.OlderTitle"),
			tr_text(for_shot ? "PTZ.Colour.Save.Older" : "PTZ.Colour.Save.OlderAll"),
			{{QStringLiteral("yes"), tr_text("PTZ.Colour.Save.Replace"), QMessageBox::AcceptRole}},
			tr_text("PTZ.Colour.Cancel"), false) != QLatin1String("yes"))
			return;
		m_session->replaceOlderCorrection();
	}

	if (for_shot)
		m_session->saveForShot();
	else
		m_session->saveAsDefault();
}

void ColorDock::backToPick()
{
	/* Start over from the camera steps: the camera may have been changed */
	if (m_session->cameraChangesMade() && !leaveCameraStepsAsked())
		return;
	clearError();
	m_session->cancel();
	m_inWizard = false;
	m_fixShown = false;
	for (const auto &c : m_sessionConnections)
		disconnect(c);
	m_sessionConnections.clear();
	m_chartView->clearSpots();
	if (m_hasPendingDevice) {
		m_hasPendingDevice = false;
		selectCamera(m_pendingDevice);
	}
	refreshShotList();
	showPage(PagePick);
	updateLiveBanner();
}

/* ------------------------------------------------------------------ session signals */

void ColorDock::onSessionState(ColorSession::State)
{
	showPageForState();
	updateLiveBanner();
}

void ColorDock::showPageForState()
{
	using State = ColorSession::State;
	switch (m_session->state()) {
	case State::Idle:
		if (m_inWizard)
			updateHoldPage();
		showPage(m_inWizard ? PageHoldChart : PagePick);
		break;
	case State::Detecting:
		updateHoldPage();
		showPage(PageHoldChart);
		break;
	case State::Capturing:
		m_workingLabel->setText(tr_text("PTZ.Colour.Working.Capturing"));
		showPage(PageWorking);
		break;
	case State::Reading:
		m_workingLabel->setText(tr_text("PTZ.Colour.Working.Reading"));
		showPage(PageWorking);
		break;
	case State::Saving:
		m_workingLabel->setText(tr_text("PTZ.Colour.Working.Saving"));
		showPage(PageWorking);
		break;
	case State::Verifying:
		m_workingLabel->setText(tr_text("PTZ.Colour.Working.Verifying"));
		showPage(PageWorking);
		break;
	case State::PlaceCorners:
		updateCornersGrid();
		m_chartView->setEditable(true);
		m_chartView->clearSpots();
		showPage(PageCorners);
		break;
	case State::ShowResult:
		/* Back from the camera steps the reading may be a newer one */
		if (!m_session->isSaved())
			populateResult();
		showPage(m_session->isSaved() ? PageSaved : PageResult);
		break;
	case State::Suggesting:
		populateSuggest();
		showPage(PageSuggest);
		break;
	case State::Applying:
		m_workingLabel->setText(tr_text(m_session->readingCameraSettings() ? "PTZ.Colour.Suggest.Reading"
										   : "PTZ.Colour.Suggest.Applying"));
		showPage(PageWorking);
		break;
	case State::Remeasuring:
		m_workingLabel->setText(tr_text("PTZ.Colour.Suggest.Remeasuring"));
		showPage(PageWorking);
		break;
	}
	/* A change being sent can't be stopped halfway */
	m_workingCancel->setVisible(m_session->state() != State::Applying || m_session->readingCameraSettings());
}

void ColorDock::onFrameReady(const QImage &image)
{
	updateCornersGrid();
	m_chartView->setImage(image);
	m_chartView->setQuad(m_session->quad());
}

void ColorDock::onDetectionUpdated()
{
	if (m_session->state() == ColorSession::State::Detecting)
		updateHoldPage();
}

void ColorDock::updateHoldPage()
{
	bool detecting = m_session->state() == ColorSession::State::Detecting;
	bool found = detecting && m_session->detectFound();

	m_holdView->setImage(m_session->detectImage());
	if (found) {
		const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_session->detectChartId());
		if (chart)
			m_holdView->setGrid(chart->columns(), chart->rows);
		m_holdView->setQuad(m_session->detectQuad());
	}
	m_holdView->setQuadVisible(found);

	m_holdStatus->setVisible(detecting);
	m_holdStatus->setText(tr_text(found ? "PTZ.Colour.Hold.Found" : "PTZ.Colour.Hold.Looking"));

	/* Only after a while: most of the time the card is found quickly and
	 * there is nothing to explain */
	bool slow = detecting && m_session->detectSlow();
	QString hint = slow ? detectHintText(m_session->detectHint()) : QString();
	m_holdHint->setText(hint);
	m_holdHint->setVisible(!hint.isEmpty());

	/* Searching stopped (an error, or cancelled while reading): offer to
	 * look again; manual corners whenever searching isn't working out */
	m_holdRetry->setVisible(!detecting);
	m_holdManual->setVisible(!detecting || slow);
}

QString ColorDock::detectHintText(ColorSession::DetectHint hint) const
{
	using H = ColorSession::DetectHint;
	switch (hint) {
	case H::None:
		return QString();
	case H::NotFound:
		return tr_text("PTZ.Colour.Hold.Hint.NotFound");
	case H::PartlyOutside:
		return tr_text("PTZ.Colour.Hold.Hint.PartlyOutside");
	case H::TooSmall:
		return tr_text("PTZ.Colour.Hold.Hint.TooSmall");
	case H::Colours:
		return tr_text("PTZ.Colour.Hold.Hint.Colours");
	case H::WrongSide:
		return tr_text("PTZ.Colour.Hold.Hint.WrongSide");
	case H::HoldStill:
		return tr_text("PTZ.Colour.Hold.Hint.HoldStill");
	case H::NoPicture:
		return tr_text("PTZ.Colour.Hold.Hint.NoPicture");
	}
	return QString();
}

void ColorDock::showEvent(QShowEvent *event)
{
	QFrame::showEvent(event);
	m_session->setDetectPaused(false);
	/* Watch the dock window for being closed (hidden behind a tab is not
	 * closed: the camera steps go on) */
	if (!m_watchedDock) {
		for (QWidget *w = parentWidget(); w; w = w->parentWidget()) {
			if (auto *dock = qobject_cast<QDockWidget *>(w)) {
				m_watchedDock = dock;
				dock->installEventFilter(this);
				break;
			}
		}
	}
}

bool ColorDock::eventFilter(QObject *watched, QEvent *event)
{
	if (watched == m_watchedDock && event->type() == QEvent::Close) {
		/* Give the camera back: autosave and automatic moves resume. When
		 * the camera was changed, ask whether to put it back; a change
		 * being sent is finished first (never cut halfway) */
		if (m_session->cameraChangesMade() && m_watchedDock->isVisible()) {
			if (!leaveCameraStepsAsked()) {
				event->ignore();
				return true; /* stay */
			}
		} else {
			m_session->leaveCameraSteps(ColorSession::CameraLeave::Keep);
			/* Outside the camera steps: the measuring lease */
			m_session->giveCameraBack(nullptr);
		}
	}
	return QFrame::eventFilter(watched, event);
}

void ColorDock::hideEvent(QHideEvent *event)
{
	QFrame::hideEvent(event);
	/* The person at the card may be using the phone page */
	if (!phoneKeepsSearching())
		m_session->setDetectPaused(true);
}

void ColorDock::onResultReady()
{
	clearError();
	m_adviceIndex = 0;
	/* A re-read after "Fix colours only" keeps the fix shown */
	populateResult();
	showPageForState();
}

void ColorDock::onSaved(bool for_shot)
{
	PTZDevice *ptz = m_session->device();
	QString camera = ptz ? ptz->objectName() : QString();
	if (for_shot)
		m_savedLabel->setText(QString(obs_module_text("PTZ.Colour.Result.Saved")).arg(wizardTitle()));
	else
		m_savedLabel->setText(QString(obs_module_text("PTZ.Colour.Result.SavedDefault")).arg(camera));
	m_verifyLabel->hide();
	showPageForState();
}

void ColorDock::onVerified()
{
	const auto &v = m_session->verification();
	if (v) {
		ptzcolor::Accuracy a = ptzcolor::accuracyFromDeltaE(v->deAfterMean);
		QString t = QString(obs_module_text("PTZ.Colour.Result.Verified")).arg(accuracyText(a));
		if (a == ptzcolor::Accuracy::NeedsWork)
			t += QStringLiteral("\n") + tr_text("PTZ.Colour.Result.VerifiedPoor");
		m_verifyLabel->setText(t);
		m_verifyLabel->show();
	}
	m_detailsLabel->setText(detailsText());
	showPageForState();
}

void ColorDock::onError(const QString &message)
{
	m_errorLabel->setText(message);
	m_errorLabel->show();
	showPageForState();
}

void ColorDock::clearError()
{
	m_errorLabel->hide();
	m_errorLabel->clear();
}

void ColorDock::updateLiveBanner()
{
	PTZDevice *ptz = m_inWizard ? m_session->device() : m_device.data();
	bool on_air = ptz && ptz->isLive();
	bool live = obs_frontend_streaming_active() || obs_frontend_recording_active();
	/* The service started while nobody can see this dock: give the camera
	 * back so scene moves and autosave work on air (changes are kept) */
	if (live && !m_wasLive && !isVisible())
		m_session->giveCameraBack("PTZ.Colour.Suggest.EndedOnAir");
	m_wasLive = live;
	using State = ColorSession::State;
	State st = m_session->state();
	bool camera_steps = st == State::Suggesting || st == State::Applying || st == State::Remeasuring;
	if (camera_steps && m_session->changesNeedOnAirConfirmation()) {
		/* Measuring is still invisible, but camera changes are not */
		m_liveBanner->setText(tr_text("PTZ.Colour.Suggest.OnAirBanner"));
		m_liveBanner->show();
	} else if (on_air) {
		m_liveBanner->setText(tr_text("PTZ.Colour.OnAir"));
		m_liveBanner->show();
	} else if (live) {
		m_liveBanner->setText(tr_text("PTZ.Colour.Live"));
		m_liveBanner->show();
	} else {
		m_liveBanner->hide();
	}
}

/* ------------------------------------------------------------------ result page */

void ColorDock::populateResult()
{
	if (!m_session->hasResult())
		return;
	const ptzcolor::Evaluation &ev = m_session->evaluation();
	const ptzcolor::Advice &advice = m_session->advice();

	m_resultTitle->setText(wizardTitle());
	if (m_fixShown)
		m_accuracyLabel->setText(
			QString(obs_module_text("PTZ.Colour.Result.After")).arg(accuracyText(m_session->accuracy())));
	else
		m_accuracyLabel->setText(QString(obs_module_text("PTZ.Colour.Result.Before"))
						 .arg(accuracyText(m_session->accuracyBefore())));

	int changes = 0;
	for (const auto &item : advice.items)
		if (advice_is_change(item.kind))
			changes++;
	/* Phase 3: offer to fix the camera itself, card by card, before the
	 * colour fix (not after the colour touch-up, nor once saved) */
	const int camera_cards =
		(!m_fixShown && !m_session->isSaved() && m_session->device() && !ptzcolor::cameraSettled(advice.facts))
			? cameraSuggestionCount()
			: 0;
	const bool offer_camera = camera_cards > 0;
	if (offer_camera && camera_cards == 1)
		m_summaryLabel->setText(tr_text("PTZ.Colour.Suggest.FoundOne"));
	else if (offer_camera)
		m_summaryLabel->setText(QString(obs_module_text("PTZ.Colour.Suggest.Found")).arg(camera_cards));
	else if (m_session->cameraIsClose() || changes == 0)
		m_summaryLabel->setText(tr_text("PTZ.Colour.Result.Close"));
	else if (changes == 1)
		m_summaryLabel->setText(tr_text("PTZ.Colour.Result.SuggestionsOne"));
	else
		m_summaryLabel->setText(QString(obs_module_text("PTZ.Colour.Result.Suggestions")).arg(changes));

	/* Swatches in card layout: camera (or camera with the fix) over reference */
	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_session->chartId());
	if (!chart)
		chart = &ptzcolor::defaultChart();
	std::map<std::string, const ptzcolor::EvalRow *> rows;
	for (const auto &r : ev.rows)
		rows[r.id] = &r;
	std::vector<ColorSwatchGrid::Cell> cells(chart->patches.size());
	std::map<std::string, double> spot_de;
	for (size_t i = 0; i < chart->patches.size(); i++) {
		auto it = rows.find(chart->patches[i].id);
		if (it == rows.end())
			continue;
		cells[i].top = to_qcolor(m_fixShown ? it->second->corrected : it->second->measured);
		cells[i].bottom = to_qcolor(it->second->target);
		cells[i].valid = true;
		spot_de[it->first] = m_fixShown ? it->second->deAfter : it->second->deBefore;
	}
	m_swatches->setCells(chart->columns(), chart->rows, std::move(cells));
	m_swatchLegend->setText(tr_text(m_fixShown ? "PTZ.Colour.Result.LegendFixed" : "PTZ.Colour.Result.Legend"));
	m_chartView->setSpots(m_session->reading().spots, spot_de);

	showAdvice();
	/* The cards say the same things one at a time */
	if (offer_camera)
		m_adviceCard->hide();

	bool can_save = m_fixShown;
	m_cameraFixButton->setVisible(offer_camera);
	m_cameraFixButton->setDefault(offer_camera);
	m_fixButton->setVisible(!m_fixShown);
	m_fixButton->setDefault(!offer_camera);
	m_afterHint->setVisible(m_fixShown && m_session->accuracy() == ptzcolor::Accuracy::NeedsWork);
	m_afterHint->setText(tr_text("PTZ.Colour.Result.StillNeedsWork"));
	m_saveShotButton->setVisible(can_save && m_session->canSaveForShot());
	m_saveAllButton->setVisible(can_save);
	/* With no own shot the main save is the primary action */
	m_saveAllButton->setDefault(can_save && !m_session->canSaveForShot());
	m_adjustButton->setVisible(!m_session->isSaved());

	m_detailsLabel->setText(detailsText());
}

void ColorDock::showAdvice()
{
	const ptzcolor::Advice &advice = m_session->advice();
	QStringList tips;
	for (const auto &item : advice.items)
		tips << adviceText(item);
	if (advice.flickerHint)
		tips << tr_text("PTZ.Colour.Advice.Flicker");
	if (tips.isEmpty()) {
		m_adviceCard->hide();
		return;
	}
	m_adviceCard->show();
	if (m_adviceIndex >= tips.size() || m_adviceIndex < 0)
		m_adviceIndex = 0;
	m_adviceLabel->setText(tips[m_adviceIndex]);
	m_adviceCount->setVisible(tips.size() > 1);
	m_adviceCount->setText(
		QString(obs_module_text("PTZ.Colour.Result.TipCount")).arg(m_adviceIndex + 1).arg(tips.size()));
	m_adviceNext->setVisible(tips.size() > 1);
}

QString ColorDock::detailsText() const
{
	if (!m_session->hasResult())
		return QString();
	const ptzcolor::Evaluation &ev = m_session->evaluation();
	const ptzcolor::Facts &f = m_session->advice().facts;
	QStringList lines;
	lines << QString(obs_module_text("PTZ.Colour.Details.Average"))
			 .arg(QString::number(ev.deBeforeMean, 'f', 2), QString::number(ev.deAfterMean, 'f', 2));
	lines << QString(obs_module_text("PTZ.Colour.Details.Worst")).arg(QString::number(ev.deAfterMax, 'f', 2));
	lines << tr_text("PTZ.Colour.Details.Scale");
	if (f.exposureStops)
		lines << QString(obs_module_text("PTZ.Colour.Details.Exposure")).arg(signed_number(*f.exposureStops, 2));
	if (f.miredShift)
		lines << QString(obs_module_text("PTZ.Colour.Details.WhiteBalance"))
				 .arg(signed_number(*f.miredShift, 1));
	if (f.tintPercent)
		lines << QString(obs_module_text("PTZ.Colour.Details.Tint")).arg(signed_number(*f.tintPercent, 1));
	if (f.saturationRatio)
		lines << QString(obs_module_text("PTZ.Colour.Details.Saturation"))
				 .arg(QString::number(*f.saturationRatio, 'f', 2));
	auto rgb = [](const std::array<int, 3> &c) {
		return QStringLiteral("%1, %2, %3").arg(c[0]).arg(c[1]).arg(c[2]);
	};
	if (f.whitePatch)
		lines << QString(obs_module_text("PTZ.Colour.Details.White")).arg(rgb(*f.whitePatch));
	if (f.blackPatch)
		lines << QString(obs_module_text("PTZ.Colour.Details.Black")).arg(rgb(*f.blackPatch));
	lines << QString(obs_module_text("PTZ.Colour.Details.Score"))
			 .arg(QString::number(m_session->reading().score, 'f', 2));
	if (const auto &v = m_session->verification())
		lines << QString(obs_module_text("PTZ.Colour.Details.Verify"))
				 .arg(QString::number(v->deAfterMean, 'f', 2), QString::number(v->deAfterMax, 'f', 2));
	if (!m_session->lastLutPath().isEmpty())
		lines << QString(obs_module_text("PTZ.Colour.Details.File")).arg(m_session->lastLutPath());
	return lines.join(QLatin1Char('\n'));
}

QString ColorDock::wizardTitle() const
{
	QString camera = m_session->cameraName();
	if (camera.isEmpty())
		return QString();
	return QString(obs_module_text("PTZ.Colour.CameraShot")).arg(camera, m_session->shotName());
}

/* ------------------------------------------------------------------ camera suggestions (Phase 3) */

QWidget *ColorDock::buildSuggestPage()
{
	auto *scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	auto *page = new QWidget(scroll);
	auto *v = new QVBoxLayout(page);

	m_suggestTitle = wrap_label(page);
	v->addWidget(m_suggestTitle);
	auto *heading = wrap_label(page, 1.3, true);
	heading->setText(tr_text("PTZ.Colour.Suggest.Title"));
	v->addWidget(heading);
	m_suggestPaused = wrap_label(page, 0.9);
	m_suggestPaused->setText(tr_text("PTZ.Colour.Suggest.Paused"));
	v->addWidget(m_suggestPaused);
	m_suggestCount = wrap_label(page, 0.9);
	v->addWidget(m_suggestCount);

	/* What the last change did */
	m_outcomeRow = new QWidget(page);
	auto *orow = new QHBoxLayout(m_outcomeRow);
	orow->setContentsMargins(0, 0, 0, 0);
	m_outcomeLabel = wrap_label(m_outcomeRow, 1.1, true);
	orow->addWidget(m_outcomeLabel, 1);
	m_outcomeUndo = big_button("PTZ.Colour.Suggest.Undo", false, m_outcomeRow);
	orow->addWidget(m_outcomeUndo);
	m_outcomeRow->hide();
	v->addWidget(m_outcomeRow);

	m_noticeLabel = wrap_label(page);
	m_noticeLabel->setStyleSheet(
		"QLabel { background: rgba(242, 201, 76, 40); border-radius: 4px; padding: 6px; }");
	m_noticeLabel->hide();
	v->addWidget(m_noticeLabel);

	/* One card */
	auto *frame = new QFrame(page);
	frame->setFrameShape(QFrame::StyledPanel);
	m_cardFrame = frame;
	auto *card = new QVBoxLayout(m_cardFrame);
	m_cardText = wrap_label(m_cardFrame, 1.15);
	card->addWidget(m_cardText);
	m_cardChange = wrap_label(m_cardFrame, 1.15, true);
	card->addWidget(m_cardChange);
	m_cardByHand = wrap_label(m_cardFrame);
	card->addWidget(m_cardByHand);
	m_cardSteps = wrap_label(m_cardFrame);
	m_cardSteps->setContentsMargins(8, 0, 0, 0);
	card->addWidget(m_cardSteps);
	auto *buttons = new QHBoxLayout();
	m_applyButton = big_button("PTZ.Colour.Suggest.Apply", true, m_cardFrame);
	buttons->addWidget(m_applyButton, 1);
	m_checkAgainButton = big_button("PTZ.Colour.Suggest.CheckAgain", true, m_cardFrame);
	buttons->addWidget(m_checkAgainButton, 1);
	m_skipButton = big_button("PTZ.Colour.Suggest.Skip", false, m_cardFrame);
	buttons->addWidget(m_skipButton);
	card->addLayout(buttons);
	v->addWidget(m_cardFrame);

	/* Nothing left to change on the camera: the colour touch-up */
	m_settledFrame = new QWidget(page);
	auto *settled = new QVBoxLayout(m_settledFrame);
	settled->setContentsMargins(0, 0, 0, 0);
	m_settledLabel = wrap_label(m_settledFrame, 1.15, true);
	m_settledLabel->setText(tr_text("PTZ.Colour.Suggest.ContinueColour"));
	settled->addWidget(m_settledLabel);
	m_continueButton = big_button("PTZ.Colour.Suggest.ContinueColourButton", true, m_settledFrame);
	settled->addWidget(m_continueButton);
	v->addWidget(m_settledFrame);

	m_leaveButton = big_button("PTZ.Colour.Suggest.Leave", false, page);
	v->addWidget(m_leaveButton);
	m_undoAllButton = big_button("PTZ.Colour.Suggest.UndoAll", false, page);
	v->addWidget(m_undoAllButton);
	auto *over = m_suggestOver = big_button("PTZ.Colour.Result.StartOver", false, page);
	v->addWidget(over);
	v->addStretch(1);
	scroll->setWidget(page);

	connect(m_applyButton, &QPushButton::clicked, this, [this]() {
		if (!confirmCameraChange())
			return;
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		if (!m_session->applySuggestion(0, true))
			populateSuggest(); /* the camera moved on meanwhile: show the new card */
	});
	connect(m_skipButton, &QPushButton::clicked, this, [this]() {
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		m_session->skipSuggestion(0);
	});
	connect(m_checkAgainButton, &QPushButton::clicked, this, [this]() {
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		m_session->remeasure();
	});
	connect(m_outcomeUndo, &QPushButton::clicked, this, [this]() {
		if (!confirmCameraChange())
			return;
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		m_session->undoLast(true);
	});
	connect(m_undoAllButton, &QPushButton::clicked, this, [this]() {
		if (!confirmCameraChange())
			return;
		clearError();
		m_notice.clear();
		m_failedLabel.clear();
		m_session->undoAll(true);
	});
	connect(m_continueButton, &QPushButton::clicked, this, &ColorDock::continueToColour);
	connect(m_leaveButton, &QPushButton::clicked, this, [this]() {
		/* Leave the camera as it is and go on to the colour touch-up; if
		 * the newest reading is out of date, read the card again first */
		if (m_session->readingOutOfDate()) {
			clearError();
			m_session->endSuggestions();
			return;
		}
		continueToColour();
	});
	connect(over, &QPushButton::clicked, this, &ColorDock::backToPick);
	return scroll;
}

void ColorDock::continueToColour()
{
	clearError();
	m_notice.clear();
	m_failedLabel.clear();
	/* The result page then shows the camera with the touch-up, ready to save.
	 * The session picks the kind of fix for this run only (the Advanced
	 * "colour only" choice is left as the operator set it) */
	m_fixShown = true;
	if (!m_session->continueToColour()) {
		m_fixShown = false;
		populateSuggest();
	}
}

bool ColorDock::leaveCameraStepsAsked()
{
	if (!m_session->cameraChangesMade()) {
		m_session->leaveCameraSteps(ColorSession::CameraLeave::Keep);
		return true;
	}
	const QString choice =
		ask("leave", QMessageBox::Question, tr_text("PTZ.Colour.Leave.Title"), tr_text("PTZ.Colour.Leave.Text"),
		    {{QStringLiteral("put_back"), tr_text("PTZ.Colour.Leave.PutBack"), QMessageBox::AcceptRole},
		     {QStringLiteral("keep"), tr_text("PTZ.Colour.Leave.Keep"), QMessageBox::DestructiveRole}},
		    tr_text("PTZ.Colour.Leave.Stay"), true);
	if (choice == QLatin1String("put_back")) {
		/* Putting the camera back is a camera change too */
		if (m_session->changesNeedOnAirConfirmation() &&
		    ask("onair", QMessageBox::Warning, tr_text("PTZ.Colour.Suggest.OnAirConfirmTitle"),
			tr_text("PTZ.Colour.Suggest.OnAirConfirm"),
			{{QStringLiteral("yes"), tr_text("PTZ.Colour.Suggest.OnAirConfirmButton"),
			  QMessageBox::AcceptRole}},
			tr_text("PTZ.Colour.Cancel"), true) != QLatin1String("yes"))
			return false;
		clearError();
		m_notice.clear();
		m_session->leaveCameraSteps(ColorSession::CameraLeave::PutBack);
		return true;
	}
	if (choice == QLatin1String("keep")) {
		m_session->leaveCameraSteps(ColorSession::CameraLeave::Keep);
		return true;
	}
	return false;
}

bool ColorDock::confirmCameraChange()
{
	if (!m_session->changesNeedOnAirConfirmation())
		return true;
	const bool go = ask("onair", QMessageBox::Warning, tr_text("PTZ.Colour.Suggest.OnAirConfirmTitle"),
			    tr_text("PTZ.Colour.Suggest.OnAirConfirm"),
			    {{QStringLiteral("yes"), tr_text("PTZ.Colour.Suggest.OnAirConfirmButton"),
			      QMessageBox::AcceptRole}},
			    tr_text("PTZ.Colour.Cancel"), true) == QLatin1String("yes");
	/* The session may have moved on while the question was open */
	return go && m_session->state() == ColorSession::State::Suggesting;
}

QString ColorDock::ask(const char *id, int icon, const QString &title, const QString &text,
		       const QList<Choice> &choices, const QString &cancel, bool default_cancel)
{
	if (m_phoneAnswers) {
		/* A phone pressed the button: the phone answers */
		const QString answer = m_phoneAnswers->value(QString::fromUtf8(id)).toString();
		for (const Choice &c : choices)
			if (c.value == answer)
				return answer;
		QJsonArray list;
		for (int i = 0; i < choices.size(); i++)
			list.append(QJsonObject{{QStringLiteral("value"), choices[i].value},
						{QStringLiteral("label"), choices[i].label},
						{QStringLiteral("primary"), i == 0}});
		m_phoneQuestion = QJsonObject{{QStringLiteral("id"), QString::fromUtf8(id)},
					      {QStringLiteral("title"), title},
					      {QStringLiteral("text"), text},
					      {QStringLiteral("choices"), list},
					      {QStringLiteral("cancel"), cancel}};
		return QString();
	}
	QMessageBox box(this);
	box.setIcon((QMessageBox::Icon)icon);
	box.setWindowTitle(title);
	box.setText(text);
	QList<QPushButton *> buttons;
	for (const Choice &c : choices)
		buttons << box.addButton(c.label, (QMessageBox::ButtonRole)c.role);
	QPushButton *no = box.addButton(cancel, QMessageBox::RejectRole);
	if (default_cancel)
		box.setDefaultButton(no);
	box.exec();
	for (int i = 0; i < buttons.size(); i++)
		if (box.clickedButton() == buttons[i])
			return choices[i].value;
	return QString();
}

int ColorDock::cameraSuggestionCount() const
{
	PTZDevice *ptz = m_session->device();
	if (!ptz || !m_session->hasResult())
		return 0;
	const auto cards = ptzcolor::suggestCameraChanges(m_session->advice(),
							  ptzcolor::grayBalance(m_session->reading().measured),
							  ColorSession::cameraState(ptz));
	int n = 0;
	for (const auto &c : cards)
		if (c.kind != ptzcolor::SuggestionKind::BlackLevelInfo)
			n++;
	return n;
}

void ColorDock::populateSuggest()
{
	if (!m_suggestTitle)
		return;
	const auto &cards = m_session->suggestions();
	const bool stale = m_session->readingOutOfDate();
	const bool lost = m_session->lastRemeasureFailed();
	const bool in_range = !stale && m_session->suggestionsSettled();
	/* No card left although the camera is not in range: some were skipped
	 * or undone. The touch-up then fixes the rest (brightness included) */
	const bool partly = !stale && !in_range && cards.empty();
	const bool settled = in_range || partly;
	const bool busy = m_session->state() != ColorSession::State::Suggesting;

	m_suggestTitle->setText(wizardTitle());
	m_suggestPaused->setVisible(m_session->holdsLease());

	/* "Step n of m": things dealt with and things left (information-only
	 * cards and repeats of a step-wise card don't count) */
	bool real_card = false;
	for (const auto &c : cards)
		if (c.kind != ptzcolor::SuggestionKind::BlackLevelInfo)
			real_card = true;
	const auto position = m_session->stepPosition();
	m_suggestCount->setVisible(!stale && real_card && position.second > 1);
	m_suggestCount->setText(
		QString(obs_module_text("PTZ.Colour.Suggest.Count")).arg(position.first).arg(position.second));

	/* What the last change did */
	auto outcome = m_session->lastOutcome();
	auto judged = m_session->lastApplied();
	if (outcome && judged && !stale) {
		const bool by_hand = m_session->lastOutcomeByHand();
		const bool mode_switch = judged->kind == ptzcolor::SuggestionKind::ManualExposureMode ||
					 judged->kind == ptzcolor::SuggestionKind::ManualColourMode;
		const char *key = by_hand ? "PTZ.Colour.Suggest.NoChangeByHand" : "PTZ.Colour.Suggest.NoChange";
		QString style = QStringLiteral("QLabel { }");
		bool offer_undo = !by_hand && m_session->canUndoLast();
		if (outcome->outcome == ptzcolor::Outcome::Better) {
			key = "PTZ.Colour.Suggest.Better";
			style = QStringLiteral("QLabel { color: #3aa757; }");
			offer_undo = false;
		} else if (mode_switch && !by_hand) {
			/* After a switch to manual the camera uses its own stored
			 * values; the next card corrects them, so undoing it would
			 * only bring the same card back */
			key = "PTZ.Colour.Suggest.ModeSwitched";
			offer_undo = false;
		} else if (outcome->outcome == ptzcolor::Outcome::Worse) {
			key = by_hand ? "PTZ.Colour.Suggest.WorseByHand" : "PTZ.Colour.Suggest.Worse";
			style = QStringLiteral("QLabel { color: #e0a030; }");
		}
		m_outcomeLabel->setText(tr_text(key));
		m_outcomeLabel->setStyleSheet(style);
		m_outcomeUndo->setVisible(offer_undo);
		m_outcomeRow->show();
	} else if (stale && m_session->canUndoLast()) {
		/* The card wasn't found after a change: Undo is still offered */
		m_outcomeLabel->clear();
		m_outcomeUndo->show();
		m_outcomeRow->show();
	} else {
		m_outcomeRow->hide();
	}

	m_noticeLabel->setText(m_notice);
	m_noticeLabel->setVisible(!m_notice.isEmpty());

	/* The card */
	m_cardChange->hide();
	m_cardByHand->hide();
	m_cardSteps->hide();
	m_applyButton->hide();
	m_checkAgainButton->hide();
	m_skipButton->hide();
	if (stale) {
		/* The camera changed but the card couldn't be read since: read it
		 * again before anything else is changed */
		m_cardText->setText(
			tr_text(lost ? m_session->lastRemeasureFailKey() : "PTZ.Colour.Suggest.CheckFirst"));
		m_checkAgainButton->show();
		m_cardFrame->show();
	} else if (!cards.empty()) {
		const ptzcolor::Suggestion &card = cards.front();
		m_cardText->setText(ColorSession::suggestionText(card));
		/* Cards whose sentence has no values (mode switches, one-push)
		 * still show the change in camera terms */
		const bool mode_card = card.kind == ptzcolor::SuggestionKind::ManualExposureMode ||
				       card.kind == ptzcolor::SuggestionKind::ManualColourMode;
		if ((card.textArgs.empty() || mode_card) && !card.changes.empty() && card.applicable) {
			QStringList lines;
			PTZDevice *ptz = m_session->device();
			for (const auto &ch : card.changes) {
				QString label = QString::fromStdString(ch.key);
				if (ptz)
					for (const auto &c : ptz->pictureControls())
						if (c.key == label)
							label = c.label;
				lines << QStringLiteral("%1: %2 → %3")
						 .arg(label, QString::fromStdString(ch.fromLabel),
						      QString::fromStdString(ch.toLabel));
			}
			/* A switch to manual makes the camera use the values it has
			 * stored, which can be quite different: say so up front */
			if (mode_card)
				lines << tr_text("PTZ.Colour.Suggest.ModeJump");
			m_cardChange->setText(lines.join(QLatin1Char('\n')));
			m_cardChange->show();
		}
		if (card.applicable) {
			m_applyButton->show();
			m_applyButton->setEnabled(!busy);
			m_applyButton->setDefault(true);
		} else {
			const QStringList steps = ColorSession::suggestionInstructions(card, m_session->device());
			QStringList numbered;
			for (int i = 0; i < steps.size(); i++)
				numbered << QStringLiteral("%1. %2").arg(i + 1).arg(steps[i]);
			const bool is_info = card.kind == ptzcolor::SuggestionKind::BlackLevelInfo;
			if (!is_info) {
				m_cardByHand->setText(tr_text(m_failedLabel.isEmpty()
								      ? "PTZ.Colour.Suggest.ByHand"
								      : "PTZ.Colour.Suggest.NotAdjustable"));
				m_cardByHand->show();
			}
			m_cardSteps->setText(numbered.join(QLatin1Char('\n')));
			m_cardSteps->setVisible(!numbered.isEmpty());
			m_checkAgainButton->show();
			m_checkAgainButton->setDefault(true);
		}
		m_skipButton->show();
		m_cardFrame->show();
	} else {
		m_cardFrame->hide();
	}

	/* Done with the camera: the colour touch-up */
	m_settledLabel->setText(
		tr_text(in_range ? "PTZ.Colour.Suggest.ContinueColour" : "PTZ.Colour.Suggest.ContinueColourPartial"));
	m_settledFrame->setVisible(settled);
	m_continueButton->setDefault(settled && cards.empty());
	m_leaveButton->setVisible(!settled);
	m_undoAllButton->setEnabled(m_session->canUndoAll());
}

void ColorDock::onSuggestionsChanged()
{
	if (m_session->state() == ColorSession::State::Suggesting)
		populateSuggest();
}

void ColorDock::onOutcomeReady()
{
	if (m_session->state() == ColorSession::State::Suggesting)
		populateSuggest();
	/* The result page shows the newest reading too */
	populateResult();
}

void ColorDock::onApplyFailed(const QString &control)
{
	/* The card comes back as steps to do by hand (suggestionsChanged
	 * follows); say why */
	m_failedLabel = control;
	if (m_session->state() == ColorSession::State::Suggesting)
		populateSuggest();
}

void ColorDock::onUndoAllFinished(bool ok, const QStringList &failed_controls)
{
	m_failedLabel.clear();
	m_notice = ok ? tr_text("PTZ.Colour.Suggest.UndoAllDone")
		      : QString(obs_module_text("PTZ.Colour.Suggest.UndoAllFailed"))
				   .arg(failed_controls.join(QStringLiteral(", ")));
}

/* ------------------------------------------------------------------ misc */

void ColorDock::showPage(Page page)
{
	if (m_stack && page < m_stack->count())
		m_stack->setCurrentIndex(page);
}

QString ColorDock::adviceText(const ptzcolor::AdviceItem &item) const
{
	const char *key = advice_key(item.kind);
	if (item.kind == ptzcolor::AdviceKind::TooWarm || item.kind == ptzcolor::AdviceKind::TooCool) {
		/* Without the camera's real setting a Kelvin target would be a
		 * guess the operator might follow; give the direction only */
		if (!item.kelvinKnown || !item.fromKelvin || !item.suggestedKelvin)
			return tr_text(item.kind == ptzcolor::AdviceKind::TooWarm ? "PTZ.Colour.Advice.TooWarmNoValue"
										  : "PTZ.Colour.Advice.TooCoolNoValue");
		double from = item.fromKelvin.value_or(5600.0);
		double to = item.suggestedKelvin.value_or(from);
		return QString(obs_module_text(key))
			.arg(QString::number((long long)std::llround(from)),
			     QString::number((long long)std::llround(to)));
	}
	return tr_text(key);
}

QString ColorDock::accuracyText(ptzcolor::Accuracy accuracy) const
{
	switch (accuracy) {
	case ptzcolor::Accuracy::Excellent:
		return QString::fromUtf8(obs_module_text("PTZ.Colour.Accuracy.Excellent"));
	case ptzcolor::Accuracy::Good:
		return QString::fromUtf8(obs_module_text("PTZ.Colour.Accuracy.Good"));
	case ptzcolor::Accuracy::NeedsWork:
		break;
	}
	return QString::fromUtf8(obs_module_text("PTZ.Colour.Accuracy.NeedsWork"));
}
