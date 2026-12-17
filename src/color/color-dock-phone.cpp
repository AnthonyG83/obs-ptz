/* Camera colour calibration - the dock's side of the phone page (Phase 4)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See color-dock.hpp ("Phase 4") and docs/phone-api.md. The phone sees the
 * page through the same widgets the dock shows, and presses the same
 * buttons, so the two can never disagree about what a step does.
 */
#include "color-dock.hpp"

#include <obs-module.h>
#include <QApplication>
#include <QComboBox>
#include <QJsonArray>
#include <QLabel>
#include <QPushButton>
#include <QStackedWidget>
#include "phone/phone-bridge.hpp"
#include "phone/phone-dialog.hpp"
#include "ptz-device.hpp"

namespace {

QString tr_text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* Button text without mnemonics */
QString plain(const QString &text)
{
	QString t = text;
	t.replace(QStringLiteral("&&"), QStringLiteral("\x01"));
	t.remove(QLatin1Char('&'));
	t.replace(QStringLiteral("\x01"), QStringLiteral("&"));
	return t;
}

const char *page_name(int page)
{
	switch (page) {
	case ColorDock::PagePick:
		return "pick";
	case ColorDock::PageHoldChart:
		return "hold";
	case ColorDock::PageCorners:
		return "corners";
	case ColorDock::PageWorking:
		return "working";
	case ColorDock::PageResult:
		return "result";
	case ColorDock::PageSaved:
		return "saved";
	case ColorDock::PageSuggest:
		return "suggest";
	default:
		return "none";
	}
}

const char *grade_key(ptzcolor::Accuracy a)
{
	switch (a) {
	case ptzcolor::Accuracy::Excellent:
		return "excellent";
	case ptzcolor::Accuracy::Good:
		return "good";
	case ptzcolor::Accuracy::NeedsWork:
		break;
	}
	return "needs_work";
}

QJsonObject fail(const char *code, const char *key)
{
	return QJsonObject{{QStringLiteral("ok"), false},
			   {QStringLiteral("error"), QString::fromUtf8(code)},
			   {QStringLiteral("message"), tr_text(key)}};
}

} // namespace

/* ------------------------------------------------------------------ helpers */

bool ColorDock::shownOnPage(const QWidget *w) const
{
	/* QStackedWidget hides the pages that are not current */
	for (const QWidget *p = w; p; p = p->parentWidget()) {
		if (p == m_stack)
			return true;
		if (p->isHidden())
			return false;
	}
	return false;
}

QList<ColorDock::PhoneButton> ColorDock::phoneButtons() const
{
	/* Display order, as on the dock. Manual corners stay on the computer */
	return {
		{PagePick, "start", m_startButton},           {PageHoldChart, "retry", m_holdRetry},
		{PageHoldChart, "back", m_holdBack},          {PageCorners, "retry", m_cornersRetake},
		{PageCorners, "back", m_cornersBack},         {PageWorking, "cancel", m_workingCancel},
		{PageResult, "next", m_adviceNext},           {PageResult, "fix_camera", m_cameraFixButton},
		{PageResult, "fix_colour", m_fixButton},      {PageResult, "save_shot", m_saveShotButton},
		{PageResult, "save_all", m_saveAllButton},    {PageResult, "retry", m_resultRetake},
		{PageResult, "back", m_resultOver},           {PageSaved, "verify", m_savedCheck},
		{PageSaved, "back", m_savedAnother},          {PageSuggest, "undo", m_outcomeUndo},
		{PageSuggest, "apply", m_applyButton},        {PageSuggest, "check_again", m_checkAgainButton},
		{PageSuggest, "skip", m_skipButton},          {PageSuggest, "continue_colour", m_continueButton},
		{PageSuggest, "leave_camera", m_leaveButton}, {PageSuggest, "undo_all", m_undoAllButton},
		{PageSuggest, "back", m_suggestOver},
	};
}

bool ColorDock::phoneKeepsSearching() const
{
	return m_phone && m_phone->phoneActive();
}

void ColorDock::updatePhoneButton()
{
	if (!m_phoneButton || !m_phone)
		return;
	const bool on = m_phone->running();
	const int n = m_phone->phoneCount();
	m_phoneButton->setText(tr_text(on && n > 0 ? "PTZ.Phone.ButtonConnected"
				       : on        ? "PTZ.Phone.ButtonOn"
						   : "PTZ.Phone.Button"));
}

void ColorDock::phoneClicked()
{
	if (!m_phone)
		return;
	if (!m_phone->running())
		m_phone->start(); /* the window explains a failure */
	if (!m_phoneDialog) {
		m_phoneDialog = new PhoneDialog(m_phone, this);
		m_phoneDialog->setAttribute(Qt::WA_DeleteOnClose);
	}
	m_phoneDialog->refresh();
	m_phoneDialog->show();
	m_phoneDialog->raise();
	m_phoneDialog->activateWindow();
}

/* ------------------------------------------------------------------ state */

QJsonObject ColorDock::phoneState() const
{
	QJsonObject o;
	const int page = m_stack ? m_stack->currentIndex() : -1;
	using State = ColorSession::State;
	const State st = m_session->state();
	auto shown_text = [this](const QLabel *l) {
		return l && shownOnPage(l) ? l->text() : QString();
	};

	o.insert(QStringLiteral("page"), QString::fromUtf8(page_name(page)));
	const bool picking = page == PagePick;
	o.insert(QStringLiteral("camera"),
		 picking ? (m_device ? m_device->objectName() : QString()) : m_session->cameraName());
	o.insert(QStringLiteral("shot"), picking ? m_shotCombo->currentText() : m_session->shotName());
	o.insert(QStringLiteral("title"), picking ? QString() : wizardTitle());

	const bool banner = !m_liveBanner->isHidden();
	o.insert(QStringLiteral("onAir"), banner);
	o.insert(QStringLiteral("live"), banner ? m_liveBanner->text() : QString());
	o.insert(QStringLiteral("error"), m_errorLabel->isHidden() ? QString() : m_errorLabel->text());

	QString heading, message, hint, notice, summary;
	QString detect = QStringLiteral("none"), detect_text;
	QJsonValue tip = QJsonValue::Null, card = QJsonValue::Null, outcome = QJsonValue::Null,
		   progress = QJsonValue::Null;
	QString grade, grade_key_s, grade_text;
	QJsonArray cameras, shots;

	switch (page) {
	case PagePick:
		heading = m_cameraLabel->text();
		message = shown_text(m_noCameraLabel);
		for (int i = 0; i < m_cameraCombo->count(); i++)
			cameras.append(QJsonObject{{QStringLiteral("name"), m_cameraCombo->itemText(i)},
						   {QStringLiteral("selected"), i == m_cameraCombo->currentIndex()}});
		for (int i = 0; i < m_shotCombo->count(); i++)
			shots.append(QJsonObject{{QStringLiteral("id"), m_shotCombo->itemData(i).toInt()},
						 {QStringLiteral("name"), m_shotCombo->itemText(i)},
						 {QStringLiteral("selected"), i == m_shotCombo->currentIndex()}});
		break;
	case PageHoldChart: {
		heading = tr_text("PTZ.Colour.Hold.Title");
		message = shown_text(m_holdStatus);
		hint = shown_text(m_holdHint);
		/* Manual corners are offered on the computer only */
		if (shownOnPage(m_holdManual)) {
			const QString pc = tr_text("PTZ.Phone.Page.CornersOnPc");
			hint = hint.isEmpty() ? pc : hint + QLatin1Char('\n') + pc;
		}
		if (st == State::Detecting) {
			if (m_session->detectFound()) {
				detect = QStringLiteral("found");
				detect_text = tr_text("PTZ.Colour.Hold.Found");
			} else if (m_session->detectHint() == ColorSession::DetectHint::HoldStill) {
				detect = QStringLiteral("hold_still");
				detect_text = tr_text("PTZ.Colour.Hold.Hint.HoldStill");
			} else {
				detect = QStringLiteral("looking");
				detect_text = tr_text("PTZ.Colour.Hold.Looking");
			}
		}
		break;
	}
	case PageCorners:
		/* The page adds texts.cornersOnPc ("drag the corners on the computer") */
		heading = tr_text("PTZ.Colour.Corners.Text");
		break;
	case PageWorking:
		heading = m_workingLabel->text();
		message = heading;
		break;
	case PageResult: {
		heading = m_accuracyLabel->text();
		summary = m_summaryLabel->text();
		message = heading;
		const ptzcolor::Accuracy a = m_fixShown ? m_session->accuracy() : m_session->accuracyBefore();
		if (m_session->hasResult()) {
			grade = accuracyText(a);
			grade_key_s = QString::fromUtf8(grade_key(a));
			grade_text = heading;
		}
		hint = shown_text(m_afterHint);
		if (shownOnPage(m_adviceCard))
			tip = QJsonObject{{QStringLiteral("text"), m_adviceLabel->text()},
					  {QStringLiteral("count"), shown_text(m_adviceCount)}};
		break;
	}
	case PageSaved: {
		heading = m_savedLabel->text();
		message = shown_text(m_verifyLabel);
		if (message.isEmpty())
			message = tr_text("PTZ.Colour.Result.CheckHint");
		const auto &v = m_session->verification();
		const ptzcolor::Accuracy a = v ? ptzcolor::accuracyFromDeltaE(v->deAfterMean) : m_session->accuracy();
		if (m_session->hasResult()) {
			grade = accuracyText(a);
			grade_key_s = QString::fromUtf8(grade_key(a));
			grade_text = QString(obs_module_text("PTZ.Colour.Result.After")).arg(grade);
		}
		break;
	}
	case PageSuggest: {
		heading = tr_text("PTZ.Colour.Suggest.Title");
		message = shown_text(m_suggestCount);
		hint = shown_text(m_suggestPaused);
		notice = shown_text(m_noticeLabel);
		summary = shown_text(m_settledLabel);
		if (shownOnPage(m_suggestCount)) {
			const auto pos = m_session->stepPosition();
			progress =
				QJsonObject{{QStringLiteral("step"), pos.first}, {QStringLiteral("total"), pos.second}};
		}
		if (shownOnPage(m_outcomeRow) && !m_outcomeLabel->text().isEmpty()) {
			QString tone = QStringLiteral("neutral");
			if (auto oc = m_session->lastOutcome()) {
				if (oc->outcome == ptzcolor::Outcome::Better)
					tone = QStringLiteral("better");
				else if (oc->outcome == ptzcolor::Outcome::Worse)
					tone = QStringLiteral("worse");
			}
			outcome = QJsonObject{{QStringLiteral("text"), m_outcomeLabel->text()},
					      {QStringLiteral("tone"), tone}};
		}
		if (shownOnPage(m_cardFrame)) {
			QJsonArray steps;
			if (shownOnPage(m_cardSteps))
				for (const QString &line :
				     m_cardSteps->text().split(QLatin1Char('\n'), Qt::SkipEmptyParts))
					steps.append(line);
			card = QJsonObject{{QStringLiteral("text"), m_cardText->text()},
					   {QStringLiteral("change"), shown_text(m_cardChange)},
					   {QStringLiteral("steps"), steps},
					   {QStringLiteral("byHand"), shown_text(m_cardByHand)},
					   {QStringLiteral("canApply"), shownOnPage(m_applyButton)}};
		}
		break;
	}
	default:
		break;
	}

	o.insert(QStringLiteral("heading"), heading);
	o.insert(QStringLiteral("message"), message);
	o.insert(QStringLiteral("hint"), hint);
	o.insert(QStringLiteral("notice"), notice);
	o.insert(QStringLiteral("summary"), summary);
	o.insert(QStringLiteral("busy"), page == PageWorking);
	o.insert(QStringLiteral("grade"), grade);
	o.insert(QStringLiteral("gradeKey"), grade_key_s);
	o.insert(QStringLiteral("gradeText"), grade_text);
	o.insert(QStringLiteral("tip"), tip);
	o.insert(QStringLiteral("card"), card);
	o.insert(QStringLiteral("outcome"), outcome);
	o.insert(QStringLiteral("detect"), detect);
	o.insert(QStringLiteral("detectText"), detect_text);
	o.insert(QStringLiteral("progress"), progress);
	o.insert(QStringLiteral("needsLiveConfirm"), page == PageSuggest && m_session->changesNeedOnAirConfirmation());
	o.insert(QStringLiteral("cameras"), cameras);
	o.insert(QStringLiteral("shots"), shots);

	QJsonObject buttons, labels;
	QJsonArray order;
	QString primary;
	for (const PhoneButton &b : phoneButtons()) {
		if (b.page != page || !b.button || !shownOnPage(b.button))
			continue;
		const QString name = QString::fromUtf8(b.action);
		buttons.insert(name, b.button->isEnabled());
		labels.insert(name, plain(b.button->text()));
		order.append(name);
		if (primary.isEmpty() && b.button->isDefault() && b.button->isEnabled())
			primary = name;
	}
	o.insert(QStringLiteral("buttons"), buttons);
	o.insert(QStringLiteral("labels"), labels);
	o.insert(QStringLiteral("order"), order);
	o.insert(QStringLiteral("primary"), primary);
	return o;
}

bool ColorDock::phonePreviewSource(QImage *image, ptzcolor::Quad *quad, bool *outline) const
{
	const int page = m_stack ? m_stack->currentIndex() : -1;
	*outline = false;
	if (page == PageHoldChart) {
		*image = m_session->detectImage();
		if (m_session->state() == ColorSession::State::Detecting && m_session->detectFound()) {
			*quad = m_session->detectQuad();
			*outline = true;
		}
		return !image->isNull();
	}
	if (page == PageCorners || page == PageResult || page == PageSuggest) {
		*image = m_session->frameImage();
		*quad = m_session->quad();
		*outline = !image->isNull();
		return !image->isNull();
	}
	return false;
}

/* ------------------------------------------------------------------ actions */

QJsonObject ColorDock::phoneAction(const QJsonObject &request)
{
	const QString action = request.value(QStringLiteral("action")).toString();
	const int page = m_stack ? m_stack->currentIndex() : -1;
	if (action.isEmpty())
		return fail("bad_request", "PTZ.Phone.Error.Unknown");
	/* A question is open on the computer (its own event loop runs this):
	 * pressing another button now would act behind the operator's back.
	 * Also refuses a phone action nested inside another one */
	if (m_phoneAnswers || QApplication::activeModalWidget())
		return fail("answer_on_pc", "PTZ.Phone.Error.AnswerOnPc");

	if (action == QLatin1String("choose_camera")) {
		if (page != PagePick || m_inWizard || m_session->isBusy())
			return fail("not_now", "PTZ.Phone.Error.NotNow");
		const QString camera = request.value(QStringLiteral("camera")).toString();
		if (!camera.isEmpty()) {
			const int idx = m_cameraCombo->findData(camera);
			if (idx < 0)
				return fail("not_now", "PTZ.Phone.Error.NotNow");
			m_cameraCombo->setCurrentIndex(idx); /* refreshes the shots */
		}
		if (request.contains(QStringLiteral("shot"))) {
			const int idx = m_shotCombo->findData(request.value(QStringLiteral("shot")).toInt());
			if (idx < 0)
				return fail("not_now", "PTZ.Phone.Error.NotNow");
			m_shotCombo->setCurrentIndex(idx);
		}
		return QJsonObject{{QStringLiteral("ok"), true}};
	}

	QPushButton *target = nullptr;
	bool known = false;
	for (const PhoneButton &b : phoneButtons()) {
		if (action != QLatin1String(b.action))
			continue;
		known = true;
		if (b.page == page && b.button && shownOnPage(b.button) && b.button->isEnabled())
			target = b.button;
	}
	if (!known)
		return fail("unknown_action", "PTZ.Phone.Error.Unknown");
	if (!target)
		return fail("not_now", "PTZ.Phone.Error.NotNow");

	/* Press it exactly as the operator would; questions go to the phone */
	const QJsonObject answers = request.value(QStringLiteral("confirm")).toObject();
	m_phoneAnswers = &answers;
	m_phoneQuestion = QJsonObject();
	target->click();
	m_phoneAnswers = nullptr;
	if (!m_phoneQuestion.isEmpty()) {
		QJsonObject reply = fail("confirm", "PTZ.Phone.Page.ConfirmTitle");
		reply.insert(QStringLiteral("message"), m_phoneQuestion.value(QStringLiteral("text")));
		reply.insert(QStringLiteral("confirm"), m_phoneQuestion);
		m_phoneQuestion = QJsonObject();
		return reply;
	}
	return QJsonObject{{QStringLiteral("ok"), true}};
}
