/* Camera colour calibration - camera suggestions step of ColorSession
 *
 * SPDX-License-Identifier: GPLv2
 *
 * The camera suggestions step (Phase 3): read the camera, show one card at
 * a time, send a change only when the operator pressed Apply, wait for the
 * camera to confirm it, then measure the card again and judge the result.
 * See color-session.hpp for the contract of every method.
 *
 * Safety rules kept here (the camera model is not known in advance):
 *  - every value sent is re-checked against the control's declared values
 *    and the advisor's key list right before it is sent (runOps), so focus,
 *    zoom, pan/tilt and presets are never touched;
 *  - a change the camera does not confirm (or reads back differently) is
 *    put back and that control is "not adjustable" for this calibration,
 *    so its card turns into step-by-step instructions;
 *  - after a change, nothing else can be applied until a fresh reading
 *    has been taken (readingOutOfDate()), so a fix is never doubled up.
 */
#include "color-session.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs.h>
#include <obs.hpp>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>
#include "calib-lease.hpp"
#include "color-filter.hpp"
#include "ptz-device.hpp"
#include "ptz-picture.hpp"

namespace {

ptzcolor::ControlUnit to_unit(PTZPictureUnit u)
{
	switch (u) {
	case PTZPictureUnit::Kelvin:
		return ptzcolor::ControlUnit::Kelvin;
	case PTZPictureUnit::FNumber:
		return ptzcolor::ControlUnit::FNumber;
	case PTZPictureUnit::ShutterSeconds:
		return ptzcolor::ControlUnit::ShutterSeconds;
	case PTZPictureUnit::Decibel:
		return ptzcolor::ControlUnit::Decibel;
	case PTZPictureUnit::Percent:
		return ptzcolor::ControlUnit::Percent;
	case PTZPictureUnit::Hertz:
		return ptzcolor::ControlUnit::Hertz;
	case PTZPictureUnit::None:
		break;
	}
	return ptzcolor::ControlUnit::None;
}

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* Waits: picture read-back, after a change before measuring again (longer
 * after a mode switch or one-push: the camera then settles on its own
 * values), and after the one-push white balance trigger (its end is not
 * reported) */
constexpr int kPictureWaitMs = 3000;
constexpr int kSettleAfterChangeMs = 800;
constexpr int kSettleAfterModeMs = 1500;
constexpr int kOnePushWaitMs = 2000;
/* Re-measure: frames this far apart until two in a row agree, for at most
 * this long; "agree" = within these amounts */
constexpr int kRemeasureGapMs = 300;
constexpr qint64 kRemeasureMaxMs = 4000;
constexpr double kAgreeStops = 0.1;
constexpr double kAgreeMired = 2.0;
constexpr double kAgreeTint = 1.0;
/* Corners placed by hand: a re-read is refused when its score is worse
 * than max(start * this, start + kScoreSlack) (lower is better) */
constexpr double kScoreFactor = 2.0;
constexpr double kScoreSlack = 8.0;
/* The camera is given back after this long without anything happening */
constexpr int kIdleMs = 5 * 60 * 1000;

const QString kWbMode = QString::fromUtf8(ptzcolor::kKeyWbMode);
const QString kRedGain = QString::fromUtf8(ptzcolor::kKeyRedGain);
const QString kBlueGain = QString::fromUtf8(ptzcolor::kKeyBlueGain);
const QString kColourTemp = QString::fromUtf8(ptzcolor::kKeyColourTemp);

/* Result of a re-measure on workerPool() */
struct RemeasureJob {
	bool ok = false;
	bool fromDetector = false;
	ptzcolor::DetectResult detected;
	ptzcolor::ReadResult reading;
	ptzcolor::Model model;
	ptzcolor::Evaluation evaluation;
	ptzcolor::Advice advice;
	bool close = false;
};

/* One refreshPicture() wait (see ColorSession::waitForPicture) */
struct PictureWait {
	bool done = false;
	QMetaObject::Connection connection;
};

/* Two readings of the same card agree: the picture stopped changing */
bool facts_agree(const ptzcolor::Facts &a, const ptzcolor::Facts &b)
{
	auto close = [](const std::optional<double> &x, const std::optional<double> &y, double tol) {
		if (x.has_value() != y.has_value())
			return false;
		return !x || std::fabs(*x - *y) < tol;
	};
	return a.clippedWhite == b.clippedWhite && close(a.exposureStops, b.exposureStops, kAgreeStops) &&
	       close(a.miredShift, b.miredShift, kAgreeMired) && close(a.tintPercent, b.tintPercent, kAgreeTint);
}

bool is_mode_card(const ptzcolor::Suggestion &s)
{
	return s.kind == ptzcolor::SuggestionKind::ManualExposureMode ||
	       s.kind == ptzcolor::SuggestionKind::ManualColourMode || s.onePushFirst;
}

/* An instruction card done by hand is judged like the applied card it
 * stands for (judgeOutcome has no metric for instruction kinds) */
ptzcolor::Suggestion judged_as(ptzcolor::Suggestion s)
{
	using K = ptzcolor::SuggestionKind;
	using I = ptzcolor::Issue;
	if (s.kind == K::ExposureInstruction)
		s.kind = K::ExposureIris;
	else if (s.kind == K::WhiteBalanceInstruction)
		s.kind = (s.issue == I::TooWarm || s.issue == I::TooCool) ? K::WhiteBalanceKelvin
									  : K::WhiteBalanceGains;
	return s;
}

QString fill_args(const std::string &key, const std::vector<std::string> &args)
{
	if (key.empty())
		return QString();
	QString text = QString::fromUtf8(obs_module_text(key.c_str()));
	for (const auto &a : args)
		text = text.arg(QString::fromStdString(a));
	return text;
}

} // namespace

ptzcolor::CameraState ColorSession::cameraState(PTZDevice *ptz, const QSet<QString> &not_adjustable)
{
	ptzcolor::CameraState cam;
	if (!ptz)
		return cam;
	cam.canApply = ptz->supportsPictureApply();
	obs_video_info ovi = {};
	if (obs_get_video_info(&ovi) && ovi.fps_den > 0)
		cam.fps = (double)ovi.fps_num / (double)ovi.fps_den;

	const auto controls = ptz->pictureControls();
	/* A control the camera did not answer in the last refresh may hold an
	 * old value: unknown, so no card is built from it */
	const QStringList unanswered = ptz->pictureUnanswered();
	QVariantMap confirmed;
	for (const auto &c : controls) {
		if (unanswered.contains(c.key))
			continue;
		auto v = ptz->confirmedPictureValue(c.key);
		if (v)
			confirmed[c.key] = *v;
	}
	for (const auto &c : controls) {
		std::string key = c.key.toStdString();
		if (!ptzcolor::isAdvisorKey(key) && key != ptzcolor::kKeyFlicker)
			continue;
		ptzcolor::ControlState s;
		s.key = key;
		s.label = c.label.toStdString();
		if (confirmed.contains(c.key))
			s.value = confirmed[c.key].toInt();
		s.min = c.min;
		s.max = c.max;
		s.step = c.step;
		s.unit = to_unit(c.unit);
		for (const auto &o : c.options) {
			ptzcolor::ControlOption opt;
			opt.value = o.first;
			opt.label = o.second.toStdString();
			opt.number = c.number(o.first);
			opt.role = c.role(o.first).toStdString();
			s.options.push_back(opt);
		}
		if (c.options.isEmpty())
			for (auto it = c.numbers.cbegin(); it != c.numbers.cend(); ++it)
				s.rangeNumbers[it.key()] = it.value();
		s.active = ptz_picture_control_active(controls, c, confirmed);
		s.adjustable = c.readable && !not_adjustable.contains(c.key);
		cam.controls[key] = s;
	}
	if (auto f = cam.find(ptzcolor::kKeyFlicker); f && f->value) {
		auto hz = f->number(*f->value);
		if (hz && (*hz == 50.0 || *hz == 60.0))
			cam.mainsHz = (int)*hz;
	}
	return cam;
}

QString ColorSession::suggestionText(const ptzcolor::Suggestion &s)
{
	return fill_args(s.textKey, s.textArgs);
}

QStringList ColorSession::suggestionInstructions(const ptzcolor::Suggestion &s, PTZDevice *ptz)
{
	QStringList lines;
	/* Cameras the plugin can't set (USB and others): say where their
	 * settings are first */
	if (!s.applicable && s.kind != ptzcolor::SuggestionKind::BlackLevelInfo && ptz && !ptz->supportsPictureApply())
		lines << text("PTZ.Colour.Suggest.Do.Where");
	QString first = fill_args(s.instructionKey, s.instructionArgs);
	if (!first.isEmpty())
		lines << first;
	if (s.applicable)
		return lines;
	QList<PTZPictureControl> controls;
	if (ptz)
		controls = ptz->pictureControls();
	for (const auto &ch : s.changes) {
		QString key = QString::fromStdString(ch.key);
		QString label = key;
		for (const auto &c : controls)
			if (c.key == key)
				label = c.label;
		lines << QString::fromUtf8(obs_module_text("PTZ.Colour.Suggest.Do.Change"))
				 .arg(label, QString::fromStdString(ch.fromLabel), QString::fromStdString(ch.toLabel));
	}
	return lines;
}

std::optional<ptzcolor::Suggestion> ColorSession::lastApplied() const
{
	return m_lastJudged;
}

std::pair<int, int> ColorSession::stepPosition() const
{
	std::set<std::string> current;
	for (const auto &c : m_suggestions)
		if (c.kind != ptzcolor::SuggestionKind::BlackLevelInfo)
			current.insert(c.id);
	int finished = 0;
	for (const auto &id : m_doneIds)
		if (!current.count(id))
			finished++;
	return {finished + 1, finished + (int)current.size()};
}

bool ColorSession::canUndoLast() const
{
	return m_state == State::Suggesting && !m_applied.empty() && holdsLease();
}

bool ColorSession::canUndoAll() const
{
	return m_state == State::Suggesting && holdsLease() && m_lease->canRestore();
}

bool ColorSession::cameraCanApply() const
{
	return m_device && m_device->supportsPictureApply();
}

bool ColorSession::suggestionsSettled() const
{
	/* In range, not merely out of cards (they may all have been skipped) */
	return m_close || ptzcolor::cameraSettled(m_advice.facts);
}

bool ColorSession::inCameraSteps() const
{
	return m_state == State::Suggesting || m_state == State::Applying || m_state == State::Remeasuring ||
	       (m_state == State::Reading && m_stable == State::Suggesting);
}

bool ColorSession::cameraChangesMade() const
{
	if (!inCameraSteps() || !holdsLease())
		return false;
	if (m_state == State::Applying && (m_busy == Busy::Changing || m_busy == Busy::UndoingAll))
		return true;
	return m_lease->canRestore();
}

bool ColorSession::holdsLease() const
{
	return m_lease && m_lease->isActive();
}

QSet<QString> ColorSession::notAdjustable() const
{
	return m_lease ? m_lease->notAdjustable() : QSet<QString>();
}

/* ------------------------------------------------ helpers */

std::optional<double> ColorSession::kelvinFromCamera(PTZDevice *ptz)
{
	if (!ptz)
		return std::nullopt;
	const auto controls = ptz->pictureControls();
	const PTZPictureControl *wb = nullptr;
	const PTZPictureControl *ct = nullptr;
	for (const auto &c : controls) {
		if (c.key == kWbMode)
			wb = &c;
		else if (c.key == kColourTemp)
			ct = &c;
	}
	if (!wb || !ct)
		return std::nullopt;
	auto mode = ptz->confirmedPictureValue(wb->key);
	if (!mode || wb->role(*mode) != QString::fromUtf8(PTZPictureRole::ColourTemp))
		return std::nullopt;
	auto code = ptz->confirmedPictureValue(ct->key);
	if (!code)
		return std::nullopt;
	auto kelvin = ct->number(*code);
	/* Only plausible colour temperatures reach the advice wording */
	if (!kelvin || !(*kelvin >= 1500.0 && *kelvin <= 15000.0))
		return std::nullopt;
	return kelvin;
}

std::optional<double> ColorSession::outputFps()
{
	obs_video_info ovi = {};
	if (obs_get_video_info(&ovi) && ovi.fps_num > 0 && ovi.fps_den > 0)
		return (double)ovi.fps_num / (double)ovi.fps_den;
	return std::nullopt;
}

QString ColorSession::controlLabel(const QString &key) const
{
	if (m_device)
		for (const auto &c : m_device->pictureControls())
			if (c.key == key)
				return c.label;
	return key;
}

bool ColorSession::isModeControl(const QString &key) const
{
	if (!m_device)
		return false;
	for (const auto &c : m_device->pictureControls())
		if (c.dependsOn == key)
			return true;
	return false;
}

bool ColorSession::changesNeedOnAirConfirmation() const
{
	return cameraIsLive() || obs_frontend_streaming_active() || obs_frontend_recording_active();
}

void ColorSession::resetSuggestions()
{
	m_suggestions.clear();
	m_skipped.clear();
	m_undone.clear();
	m_doneIds.clear();
	m_applied.clear();
	m_lastOutcome.reset();
	m_judging.reset();
	m_judgingByHand = false;
	m_lastJudged.reset();
	m_outcomeByHand = false;
	m_busy = Busy::None;
	m_remeasureFailed = false;
	m_remeasurePrev.reset();
	m_readingStale = false;
	m_inFlight.reset();
	m_leavePending = false;
	releaseLease();
}

bool ColorSession::takeLease()
{
	if (holdsLease())
		return true;
	releaseLease();
	m_lease = CalibLease::acquire(m_device);
	if (!m_lease)
		return false;
	/* Queued: lost() can come while the device is being torn down */
	m_leaseLostConnection =
		connect(m_lease.get(), &CalibLease::lost, this, &ColorSession::onLeaseLost, Qt::QueuedConnection);
	restartIdle();
	emit leaseChanged(true);
	return true;
}

void ColorSession::updateMeasureLease(State s)
{
	/* The camera steps manage their own lease */
	const bool steps = s == State::Suggesting || s == State::Applying || s == State::Remeasuring ||
			   (s == State::Reading && m_stable == State::Suggesting);
	if (steps)
		return;
	switch (s) {
	case State::Detecting:
	case State::Capturing:
	case State::Reading:
	case State::Verifying:
		if (!holdsLease() && m_device && !takeLease())
			blog(LOG_INFO, "[%s] camera colour: measuring without pausing automatic moves (camera busy)",
			     QT_TO_UTF8(m_device->objectName()));
		break;
	case State::Idle:
	case State::PlaceCorners:
	case State::ShowResult:
	case State::Saving:
		if (m_lease)
			releaseLease();
		break;
	default:
		break;
	}
}

void ColorSession::restartIdle()
{
	if (!m_idleTimer) {
		m_idleTimer = new QTimer(this);
		m_idleTimer->setSingleShot(true);
		connect(m_idleTimer, &QTimer::timeout, this, &ColorSession::onIdleTimeout);
	}
	m_idleTimer->start(kIdleMs);
}

void ColorSession::onIdleTimeout()
{
	if (!holdsLease())
		return;
	/* A change or a reading in progress always ends on its own */
	if (m_state == State::Applying || m_state == State::Remeasuring || m_state == State::Reading ||
	    m_state == State::Capturing || m_state == State::Verifying) {
		restartIdle();
		return;
	}
	giveCameraBack("PTZ.Colour.Suggest.TimedOut");
}

void ColorSession::giveCameraBack(const char *locale_key)
{
	if (!holdsLease() && !(inCameraSteps() && m_lease))
		return;
	if (inCameraSteps()) {
		leaveCameraSteps(CameraLeave::Keep);
	} else {
		/* The measuring lease: retaken at the next step */
		releaseLease();
	}
	if (locale_key)
		emit error(text(locale_key));
}

void ColorSession::leaveCameraSteps(CameraLeave how)
{
	if (!inCameraSteps())
		return;
	if (m_state == State::Applying && m_busy == Busy::ReadingCamera) {
		/* Nothing was changed yet */
		cancelStep();
		return;
	}
	if (how == CameraLeave::Keep) {
		if (m_state == State::Applying || m_state == State::Reading) {
			/* A change (or its put-back) is never cut halfway: end the
			 * steps once it is done */
			m_leavePending = true;
			return;
		}
		endCameraSteps(m_readingStale);
		return;
	}
	/* Put back: the restore runs on its own and also covers a change that
	 * was still being sent (its keys are uncertain) */
	const bool restoring = holdsLease() && m_lease->canRestore();
	if (restoring)
		putBackDetached();
	endCameraSteps(m_readingStale || restoring);
}

void ColorSession::endCameraSteps(bool reading_out_of_date)
{
	m_generation++;
	resetSuggestions();
	if (reading_out_of_date) {
		/* The camera changed after the newest reading: that result no
		 * longer describes it, so the card has to be read again */
		m_hasResult = false;
		m_stable = State::Idle;
		setState(State::Idle);
	} else {
		m_stable = State::ShowResult;
		setState(State::ShowResult);
	}
}

void ColorSession::finishPendingLeave()
{
	if (!m_leavePending)
		return;
	m_leavePending = false;
	if (!inCameraSteps())
		return;
	if (m_state == State::Applying || m_state == State::Reading) {
		m_leavePending = true; /* still busy */
		return;
	}
	endCameraSteps(m_readingStale || m_state == State::Remeasuring);
}

void ColorSession::putBackDetached()
{
	if (!holdsLease())
		return;
	if (m_leaseLostConnection)
		disconnect(m_leaseLostConnection);
	m_leaseLostConnection = QMetaObject::Connection();
	/* The lease now owns itself: it keeps automatic moves paused until the
	 * camera is back, then gives the camera back */
	CalibLease *lease = m_lease.release();
	emit leaseChanged(false);
	QPointer<ColorSession> self(this);
	PTZDevice *ptz = lease->device();
	connect(lease, &CalibLease::restoreFinished, lease, [lease, self, ptz](bool ok, const QStringList &failed) {
		if (!ok && self) {
			QStringList labels;
			for (const auto &key : failed) {
				QString label = key;
				if (ptz)
					for (const auto &c : ptz->pictureControls())
						if (c.key == key)
							label = c.label;
				labels << label;
			}
			emit self->error(QString::fromUtf8(obs_module_text("PTZ.Colour.Suggest.UndoAllFailed"))
						 .arg(labels.join(QStringLiteral(", "))));
		}
		lease->deleteLater();
	});
	connect(lease, &CalibLease::lost, lease, [lease]() { lease->deleteLater(); });
	if (!lease->restoreSnapshot())
		lease->deleteLater();
}

void ColorSession::rememberCameraPicture()
{
	PTZDevice *ptz = m_device;
	if (!ptz || !m_lease || !m_lease->isActive() || m_lease->touched().isEmpty())
		return;
	const auto controls = ptz->pictureControls();
	/* Touched keys and the modes above them */
	QSet<QString> keys = m_lease->touched();
	bool grew = true;
	while (grew) {
		grew = false;
		for (const auto &c : controls)
			if (keys.contains(c.key) && !c.dependsOn.isEmpty() && !keys.contains(c.dependsOn)) {
				keys.insert(c.dependsOn);
				grew = true;
			}
	}
	const QVariantMap snapshot = m_lease->snapshot();
	const QSet<QString> uncertain = m_lease->uncertain();
	QVariantMap changed;
	for (const auto &c : controls) {
		if (!keys.contains(c.key) || uncertain.contains(c.key))
			continue;
		auto v = ptz->confirmedPictureValue(c.key);
		if (!v || (snapshot.contains(c.key) && snapshot[c.key].toInt() == *v))
			continue;
		changed[c.key] = *v;
	}
	if (changed.isEmpty())
		return;

	const int preset = m_presetId >= 0 ? m_presetId : ptz->lastRecalledPreset();
	if (preset >= 0 && presetExists(ptz, preset) && ptz->presetRemembersPicture(preset)) {
		QVariantMap pic =
			ptz_picture_from_json(ptz->presets()->presetProperty(preset, "picture_json").toString());
		for (auto it = changed.cbegin(); it != changed.cend(); ++it)
			pic[it.key()] = it.value();
		QVariantMap m;
		m["picture_json"] = ptz_picture_to_json(pic);
		ptz->presets()->updatePreset(preset, m);
		blog(LOG_INFO, "[%s] camera colour: shot %d now remembers the corrected %s",
		     QT_TO_UTF8(ptz->objectName()), preset, QT_TO_UTF8(QStringList(changed.keys()).join(", ")));
	} else if (!ptz->hallProfile().isEmpty()) {
		QVariantMap profile = ptz->hallProfile();
		for (auto it = changed.cbegin(); it != changed.cend(); ++it)
			profile[it.key()] = it.value();
		ptz->setHallProfile(profile);
		blog(LOG_INFO, "[%s] camera colour: hall profile now has the corrected %s",
		     QT_TO_UTF8(ptz->objectName()), QT_TO_UTF8(QStringList(changed.keys()).join(", ")));
	} else {
		return;
	}
	obs_frontend_save(); /* writes the plugin config too */
}

void ColorSession::waitForPicture(quint64 gen, int timeout_ms, std::function<void()> then)
{
	PTZDevice *ptz = m_device;
	if (!ptz || ptz->pictureControls().isEmpty()) {
		QTimer::singleShot(0, this, [this, gen, then]() {
			if (gen == m_generation)
				then();
		});
		return;
	}
	auto wait = std::make_shared<PictureWait>();
	auto finish = [this, gen, wait, then]() {
		if (wait->done)
			return;
		wait->done = true;
		disconnect(wait->connection);
		if (gen == m_generation)
			then();
	};
	wait->connection = connect(ptz, &PTZDevice::pictureRefreshed, this, [finish](quint64) { finish(); });
	QTimer::singleShot(timeout_ms, this, finish);
	ptz->refreshPicture();
}

void ColorSession::runOps(quint64 gen, std::shared_ptr<PictureOps> ops, int index, bool best_effort,
			  std::shared_ptr<QStringList> failed, std::function<void(bool, const QString &)> done)
{
	if (gen != m_generation)
		return;
	if (index >= ops->size()) {
		done(failed->isEmpty(), failed->isEmpty() ? QString() : failed->first());
		return;
	}
	const QString key = ops->at(index).first;
	const int value = ops->at(index).second;
	PTZDevice *ptz = m_device;

	/* Last check before anything goes to the camera: an advisor key, and a
	 * value the control itself declares */
	bool allowed = false;
	if (ptz && ptzcolor::isAdvisorKey(key.toStdString())) {
		for (const auto &c : ptz->pictureControls()) {
			if (c.key == key) {
				allowed = c.readable && c.allows(value);
				break;
			}
		}
	}
	if (!allowed) {
		failed->append(key);
		if (!best_effort) {
			done(false, key);
			return;
		}
		runOps(gen, ops, index + 1, best_effort, failed, done);
		return;
	}
	if (m_lease) {
		m_lease->markTouched(key);
		m_lease->markUncertain(key); /* until the camera confirms it */
	}
	ptz->setPictureValueConfirmed(
		key, value, this, [this, gen, ops, index, best_effort, failed, done, key](bool ok, std::optional<int>) {
			if (ok && m_lease)
				m_lease->clearUncertain(key);
			if (gen != m_generation)
				return;
			if (!ok) {
				failed->append(key);
				if (!best_effort) {
					done(false, key);
					return;
				}
			}
			runOps(gen, ops, index + 1, best_effort, failed, done);
		});
}

ColorSession::PictureOps ColorSession::restoreOps(const QMap<QString, int> &previous, bool force) const
{
	PictureOps values;
	PictureOps modes;
	if (!m_device)
		return values;
	const QSet<QString> uncertain = m_lease ? m_lease->uncertain() : QSet<QString>();
	for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
		auto now = m_device->confirmedPictureValue(it.key());
		/* Sending a value the camera already has is harmless; skipping one
		 * it does not have (the cache is old) is not */
		if (!force && !uncertain.contains(it.key()) && now && *now == it.value())
			continue;
		(isModeControl(it.key()) ? modes : values).append(qMakePair(it.key(), it.value()));
	}
	/* Values first, while the mode they belong to still applies */
	return values + modes;
}

/* ------------------------------------------------ the state machine */

bool ColorSession::startSuggestions()
{
	if (m_state != State::ShowResult || !m_hasResult)
		return false;
	PTZDevice *ptz = m_device;
	if (!ptz) {
		emit error(text("PTZ.Colour.Error.CameraGone"));
		return false;
	}
	resetSuggestions();
	/* Another window is setting this camera up */
	if (CalibLease::leaseFor(ptz) || ptz->calibrationLeased()) {
		emit error(text("PTZ.Colour.Error.CameraBusy"));
		return false;
	}
	m_stable = State::ShowResult;
	quint64 gen = ++m_generation;
	m_busy = Busy::ReadingCamera;
	setState(State::Applying);
	/* Read the camera first, so the cards and the snapshot for Undo all
	 * use the values it really has */
	waitForPicture(gen, kPictureWaitMs, [this, gen]() { finishStartSuggestions(gen); });
	return true;
}

void ColorSession::finishStartSuggestions(quint64 gen)
{
	if (gen != m_generation || m_state != State::Applying)
		return;
	if (!m_device) {
		m_busy = Busy::None;
		m_stable = State::Idle;
		setState(State::Idle);
		emit error(text("PTZ.Colour.Error.CameraGone"));
		return;
	}
	if (!takeLease()) {
		m_busy = Busy::None;
		setState(State::ShowResult);
		emit error(text("PTZ.Colour.Error.CameraBusy"));
		return;
	}
	if (m_device->confirmedPictureValue(kWbMode) && !m_device->pictureUnanswered().contains(kWbMode))
		m_kelvin = kelvinFromCamera(m_device);
	m_startScore = m_reading.score;
	auto life = m_life;
	ptzcolor::Measured measured = m_reading.measured;
	std::optional<double> kelvin = m_kelvin;
	std::optional<double> fps = outputFps();
	workerPool()->start([life, gen, measured, kelvin, fps]() {
		auto advice = std::make_shared<ptzcolor::Advice>();
		bool close = false;
		try {
			*advice = ptzcolor::cameraAdvice(measured, kelvin, fps);
			close = ptzcolor::isClose(advice->facts);
		} catch (...) {
			*advice = ptzcolor::Advice();
		}
		postBack(life, [life, gen, advice, close]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen || self->m_state != State::Applying)
				return;
			if (!self->holdsLease()) {
				self->onLeaseLost();
				return;
			}
			self->m_advice = *advice;
			self->m_close = close;
			self->m_busy = Busy::None;
			self->m_stable = State::Suggesting;
			self->setState(State::Suggesting);
			self->rebuildSuggestions();
		});
	});
}

bool ColorSession::applySuggestion(int index, bool on_air_confirmed)
{
	if (m_state != State::Suggesting || !holdsLease() || m_readingStale || !m_device)
		return false;
	if (index < 0 || index >= (int)m_suggestions.size())
		return false;
	const ptzcolor::Suggestion card = m_suggestions[(size_t)index];
	if (!card.applicable || (card.changes.empty() && !card.onePushFirst))
		return false;
	if (changesNeedOnAirConfirmation() && !on_air_confirmed)
		return false;
	if (!m_device->supportsPictureApply())
		return false;

	/* The camera must still be where the card started from, and every
	 * target a declared value of an adjustable control */
	const auto cam = cameraState(m_device, notAdjustable());
	AppliedStep step;
	step.card = card;
	step.before = m_advice.facts;
	for (const auto &ch : card.changes) {
		const ptzcolor::ControlState *c = cam.find(ch.key);
		if (!ptzcolor::isAdvisorKey(ch.key) || !c || !c->adjustable || !c->allows(ch.to) || !c->value ||
		    *c->value != ch.from) {
			rebuildSuggestions();
			return false;
		}
		step.previous[QString::fromStdString(ch.key)] = *c->value;
	}
	if (card.onePushFirst) {
		/* One-push changes the gains (and maybe the mode) too */
		for (const char *key : {ptzcolor::kKeyWbMode, ptzcolor::kKeyRedGain, ptzcolor::kKeyBlueGain}) {
			const ptzcolor::ControlState *c = cam.find(key);
			if (c && c->value)
				step.previous[QString::fromUtf8(key)] = *c->value;
			else if (c) {
				/* Not known: it could not be put back */
				rebuildSuggestions();
				return false;
			}
		}
	}
	/* Everything this Apply may change must be possible to put back */
	for (auto it = step.previous.cbegin(); it != step.previous.cend(); ++it) {
		const ptzcolor::ControlState *c = cam.find(it.key().toStdString());
		if (!c || !c->allows(it.value())) {
			rebuildSuggestions();
			return false;
		}
	}

	quint64 gen = ++m_generation;
	m_inFlight = step;
	m_lastOutcome.reset();
	m_lastJudged.reset();
	m_remeasureFailed = false;
	m_busy = Busy::Changing;
	m_stable = State::Suggesting;
	setState(State::Applying);
	applyChanges(gen, card);
	return true;
}

void ColorSession::applyChanges(quint64 gen, const ptzcolor::Suggestion &card)
{
	/* From here the camera may differ from the newest reading */
	m_readingStale = true;
	if (card.onePushFirst) {
		runOnePush(gen, card);
		return;
	}
	auto ops = std::make_shared<PictureOps>();
	for (const auto &ch : card.changes)
		ops->append(qMakePair(QString::fromStdString(ch.key), ch.to));
	runOps(gen, ops, 0, false, std::make_shared<QStringList>(),
	       [this, gen](bool ok, const QString &key) { onApplyDone(gen, ok, key); });
}

void ColorSession::runOnePush(quint64 gen, const ptzcolor::Suggestion &card)
{
	PTZDevice *ptz = m_device;
	if (!ptz) {
		onApplyDone(gen, false, kWbMode);
		return;
	}
	std::optional<int> onepush;
	for (const auto &c : ptz->pictureControls())
		if (c.key == kWbMode)
			onepush = c.valueForRole(QString::fromUtf8(PTZPictureRole::OnePush));

	/* 2. trigger, wait, read the gains it found; 3. the card's changes
	 * (white balance to manual); 4. keep the found gains if the mode switch
	 * moved them */
	auto after_mode = [this, gen, card]() {
		if (gen != m_generation)
			return;
		if (!m_device) {
			onApplyDone(gen, false, kWbMode);
			return;
		}
		if (m_lease) {
			m_lease->markTouched(kRedGain);
			m_lease->markTouched(kBlueGain);
		}
		if (!m_device->triggerWhiteBalanceOnePush()) {
			onApplyDone(gen, false, kWbMode);
			return;
		}
		QTimer::singleShot(kOnePushWaitMs, this, [this, gen, card]() {
			if (gen != m_generation)
				return;
			waitForPicture(gen, kPictureWaitMs, [this, gen, card]() {
				if (!m_device) {
					onApplyDone(gen, false, kWbMode);
					return;
				}
				std::optional<int> r = m_device->confirmedPictureValue(kRedGain);
				std::optional<int> b = m_device->confirmedPictureValue(kBlueGain);
				auto ops = std::make_shared<PictureOps>();
				for (const auto &ch : card.changes)
					ops->append(qMakePair(QString::fromStdString(ch.key), ch.to));
				runOps(gen, ops, 0, false, std::make_shared<QStringList>(),
				       [this, gen, r, b](bool ok, const QString &key) {
					       if (!ok || !m_device) {
						       onApplyDone(gen, false, key.isEmpty() ? kWbMode : key);
						       return;
					       }
					       auto keep = std::make_shared<PictureOps>();
					       if (r && m_device->confirmedPictureValue(kRedGain) != r)
						       keep->append(qMakePair(kRedGain, *r));
					       if (b && m_device->confirmedPictureValue(kBlueGain) != b)
						       keep->append(qMakePair(kBlueGain, *b));
					       runOps(gen, keep, 0, false, std::make_shared<QStringList>(),
						      [this, gen](bool ok2, const QString &key2) {
							      onApplyDone(gen, ok2, key2);
						      });
				       });
			});
		});
	};

	/* 1. white balance to its one-push mode, when the camera has one */
	if (onepush && ptz->confirmedPictureValue(kWbMode) != onepush) {
		auto ops = std::make_shared<PictureOps>();
		ops->append(qMakePair(kWbMode, *onepush));
		runOps(gen, ops, 0, false, std::make_shared<QStringList>(),
		       [this, gen, after_mode](bool ok, const QString &key) {
			       if (!ok) {
				       onApplyDone(gen, false, key);
				       return;
			       }
			       after_mode();
		       });
		return;
	}
	after_mode();
}

void ColorSession::onApplyDone(quint64 gen, bool ok, const QString &failed_key)
{
	if (gen != m_generation || m_state != State::Applying || !m_inFlight)
		return;
	if (ok) {
		m_applied.push_back(*m_inFlight);
		m_doneIds.insert(m_inFlight->card.id);
		m_judging = *m_inFlight;
		m_judgingByHand = false;
		const bool mode = is_mode_card(m_inFlight->card);
		m_inFlight.reset();
		/* Another change went in: undone cards may help again */
		m_undone.clear();
		beginRemeasure(gen, mode ? kSettleAfterModeMs : kSettleAfterChangeMs);
		return;
	}

	/* Not confirmed: put back what this Apply changed, then that control
	 * is done by hand for the rest of this calibration. Every value is
	 * sent again, even one the cache says the camera still has: a camera
	 * that did not answer may have applied the change all the same */
	AppliedStep step = *m_inFlight;
	m_inFlight.reset();
	const QString key = failed_key;
	auto ops = std::make_shared<PictureOps>(restoreOps(step.previous, true));
	auto failed = std::make_shared<QStringList>();
	runOps(gen, ops, 0, true, failed, [this, gen, key, failed](bool restored, const QString &) {
		if (gen != m_generation)
			return;
		if (m_lease && !key.isEmpty())
			m_lease->markNotAdjustable(key);
		/* Everything confirmed back as it was read: the reading still
		 * holds. Otherwise the camera may differ from it */
		m_readingStale = !restored;
		m_busy = Busy::None;
		if (!holdsLease()) {
			onLeaseLost();
			return;
		}
		setState(State::Suggesting);
		if (m_device && !m_device->isConnected())
			emit error(text("PTZ.Colour.Error.NoAnswer"));
		emit applyFailed(controlLabel(key));
		if (!failed->isEmpty()) {
			/* Say so: the camera may still have the change */
			QStringList labels;
			for (const auto &k : *failed)
				labels << controlLabel(k);
			labels.removeDuplicates();
			emit error(QString::fromUtf8(obs_module_text("PTZ.Colour.Suggest.UndoAllFailed"))
					   .arg(labels.join(QStringLiteral(", "))));
		}
		rebuildSuggestions();
	});
}

bool ColorSession::skipSuggestion(int index)
{
	if (m_state != State::Suggesting || index < 0 || index >= (int)m_suggestions.size())
		return false;
	m_skipped.insert(m_suggestions[(size_t)index].id);
	m_doneIds.insert(m_suggestions[(size_t)index].id);
	m_lastOutcome.reset();
	m_lastJudged.reset();
	restartIdle();
	rebuildSuggestions();
	return true;
}

bool ColorSession::remeasure()
{
	if (m_state != State::Suggesting || !m_device)
		return false;
	quint64 gen = ++m_generation;
	m_lastOutcome.reset();
	m_lastJudged.reset();
	if (!m_readingStale) {
		/* "Done, check again" on a card done by hand: judge that card */
		m_judging.reset();
		if (!m_suggestions.empty()) {
			const ptzcolor::Suggestion &card = m_suggestions.front();
			if (!card.applicable && card.kind != ptzcolor::SuggestionKind::BlackLevelInfo) {
				AppliedStep step;
				step.card = judged_as(card);
				step.before = m_advice.facts;
				m_judging = step;
				m_judgingByHand = true;
				m_doneIds.insert(card.id);
			}
		}
	}
	/* Otherwise an Apply whose re-measure failed is still judged. The
	 * operator may have changed the camera by hand: read it again */
	beginRemeasure(gen, 0, true);
	return true;
}

bool ColorSession::undoLast(bool on_air_confirmed)
{
	if (!canUndoLast() || !m_device)
		return false;
	if (changesNeedOnAirConfirmation() && !on_air_confirmed)
		return false;
	AppliedStep step = m_applied.back();
	m_applied.pop_back();
	/* Don't offer the same card straight back */
	m_undone.insert(step.card.id);
	quint64 gen = ++m_generation;
	m_lastOutcome.reset();
	m_lastJudged.reset();
	m_judging.reset();
	m_remeasureFailed = false;
	auto ops = std::make_shared<PictureOps>(restoreOps(step.previous));
	if (!ops->isEmpty())
		m_readingStale = true;
	m_busy = Busy::Changing;
	m_stable = State::Suggesting;
	setState(State::Applying);
	auto failed = std::make_shared<QStringList>();
	runOps(gen, ops, 0, true, failed, [this, gen, failed, step](bool ok, const QString &) {
		if (!ok) {
			QStringList labels;
			for (const auto &key : *failed)
				labels << controlLabel(key);
			emit error(QString::fromUtf8(obs_module_text("PTZ.Colour.Suggest.UndoAllFailed"))
					   .arg(labels.join(QStringLiteral(", "))));
		}
		beginRemeasure(gen, is_mode_card(step.card) ? kSettleAfterModeMs : kSettleAfterChangeMs);
	});
	return true;
}

bool ColorSession::undoAll(bool on_air_confirmed)
{
	if (!canUndoAll())
		return false;
	if (changesNeedOnAirConfirmation() && !on_air_confirmed)
		return false;
	quint64 gen = ++m_generation;
	m_lastOutcome.reset();
	m_lastJudged.reset();
	m_judging.reset();
	m_remeasureFailed = false;
	m_busy = Busy::UndoingAll;
	m_stable = State::Suggesting;
	setState(State::Applying);
	auto connection = std::make_shared<QMetaObject::Connection>();
	*connection = connect(m_lease.get(), &CalibLease::restoreFinished, this,
			      [this, gen, connection](bool ok, const QStringList &failed) {
				      disconnect(*connection);
				      if (gen != m_generation)
					      return;
				      QStringList labels;
				      for (const auto &key : failed)
					      labels << controlLabel(key);
				      /* Back to the start: every card may come back */
				      m_applied.clear();
				      m_skipped.clear();
				      m_undone.clear();
				      m_doneIds.clear();
				      m_readingStale = true;
				      emit undoAllFinished(ok, labels);
				      beginRemeasure(gen, kSettleAfterModeMs);
			      });
	if (!m_lease->restoreSnapshot()) {
		disconnect(*connection);
		m_busy = Busy::None;
		setState(State::Suggesting);
		return false;
	}
	return true;
}

bool ColorSession::continueToColour()
{
	if (m_state != State::Suggesting || !m_hasResult || m_readingStale || m_reading.measured.empty())
		return false;
	/* A camera in range only needs a colour touch-up on top, keeping its
	 * brightness and contrast. One with issues left (skipped, or not
	 * changeable) gets the full fix, brightness included */
	const ptzcolor::FitMode mode = suggestionsSettled() ? ptzcolor::FitMode::Colour : ptzcolor::FitMode::Full;
	m_mode = mode;
	m_stable = State::Suggesting;
	quint64 gen = ++m_generation;
	setState(State::Reading);
	auto life = m_life;
	ptzcolor::Measured measured = m_reading.measured;
	workerPool()->start([life, gen, measured, mode]() {
		auto model = std::make_shared<ptzcolor::Model>();
		auto evaluation = std::make_shared<ptzcolor::Evaluation>();
		bool ok = true;
		try {
			*model = ptzcolor::fit(measured, mode);
			*evaluation = ptzcolor::evaluate(measured, *model);
		} catch (...) {
			ok = false;
		}
		postBack(life, [life, gen, model, evaluation, ok]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen || self->m_state != State::Reading)
				return;
			if (!ok) {
				self->fail("PTZ.Colour.Error.Outside");
				return;
			}
			self->m_model = *model;
			self->m_evaluation = *evaluation;
			self->m_hasResult = true;
			self->m_saved = false;
			self->m_lutPath.clear();
			self->m_verification.reset();
			/* The camera steps are over: autosave and automatic moves resume */
			self->resetSuggestions();
			self->m_stable = State::ShowResult;
			self->setState(State::ShowResult);
			emit self->resultReady();
		});
	});
	return true;
}

bool ColorSession::endSuggestions()
{
	if (m_state != State::Suggesting)
		return false;
	endCameraSteps(m_readingStale);
	return true;
}

bool ColorSession::cancelStep()
{
	switch (m_state) {
	case State::Remeasuring:
		m_generation++;
		m_busy = Busy::None;
		setState(holdsLease() ? State::Suggesting : State::ShowResult);
		emit suggestionsChanged();
		return true;
	case State::Applying:
		if (m_busy != Busy::ReadingCamera)
			return false;
		m_generation++;
		resetSuggestions();
		m_stable = State::ShowResult;
		setState(State::ShowResult);
		return true;
	default:
		break;
	}
	cancel();
	return true;
}

void ColorSession::beginRemeasure(quint64 gen, int delay_ms, bool refresh_first)
{
	m_busy = Busy::None;
	m_remeasureFailed = false;
	m_remeasurePrev.reset();
	m_stable = State::Suggesting;
	setState(State::Remeasuring);
	const int delay = std::max(0, delay_ms);
	auto capture = [this, gen]() {
		m_remeasureClock.start();
		requestRemeasureFrame(gen);
	};
	if (refresh_first) {
		waitForPicture(gen, kPictureWaitMs,
			       [this, delay, capture]() { QTimer::singleShot(delay, this, capture); });
		return;
	}
	QTimer::singleShot(delay, this, capture);
}

void ColorSession::requestRemeasureFrame(quint64 gen)
{
	if (gen != m_generation || m_state != State::Remeasuring)
		return;
	PTZDevice *ptz = m_device;
	if (!ptz) {
		onLeaseLost();
		return;
	}
	OBSSourceAutoRelease source(obs_get_source_by_name(ptz->objectName().toUtf8().constData()));
	if (!source) {
		remeasureFailed("PTZ.Colour.Error.NoSource");
		return;
	}
	OBSSourceAutoRelease filter = ptz_color_filter_ensure_first(source);
	if (!filter) {
		remeasureFailed("PTZ.Colour.Error.NoFrame");
		return;
	}
	if (!obs_source_enabled(filter)) {
		remeasureFailed("PTZ.Colour.Error.FilterOff");
		return;
	}
	QPointer<ColorSession> self(this);
	ptz_color_filter_request_capture(filter, [self, gen](std::shared_ptr<CapturedFrame> frame) {
		if (!self || self->m_generation != gen)
			return;
		self->onRemeasureFrame(gen, std::move(frame));
	});
}

void ColorSession::onRemeasureFrame(quint64 gen, std::shared_ptr<CapturedFrame> frame)
{
	if (gen != m_generation || m_state != State::Remeasuring)
		return;
	QImage image = frame ? imageFromFrame(*frame) : QImage();
	if (!frame || image.isNull()) {
		remeasureFailed("PTZ.Colour.Error.NoFrame");
		return;
	}
	/* The stored corners follow a frame of another size. The frame of that
	 * size becomes the reference at once, so the next frame of this
	 * re-measure does not scale them again */
	if (m_frame && (m_frame->width != frame->width || m_frame->height != frame->height)) {
		rescaleQuads(m_frame->width, m_frame->height, frame->width, frame->height);
		m_frame = frame;
		m_image = image;
	}
	const ptzcolor::ChartDef *chart = ptzcolor::findChart(m_chartId);
	if (!chart)
		chart = &ptzcolor::defaultChart();
	ptzcolor::Quad quad = m_reading.quad;
	/* Corners placed by hand may be a card the search can't find: read
	 * them as they are, but only while they still look like the card (the
	 * score of the first reading is the yardstick). Found corners must be
	 * found again */
	const bool allow_region = !m_readFromDetector;
	const double max_score = std::max(m_startScore * kScoreFactor, m_startScore + kScoreSlack);
	if (m_device && m_device->confirmedPictureValue(kWbMode))
		m_kelvin = kelvinFromCamera(m_device);
	std::optional<double> kelvin = m_kelvin;
	std::optional<double> fps = outputFps();
	ptzcolor::FitMode mode = m_mode;
	auto life = m_life;
	workerPool()->start([life, gen, frame, image, chart, quad, allow_region, max_score, kelvin, fps, mode]() {
		auto job = std::make_shared<RemeasureJob>();
		try {
			ptzcolor::DetectOptions opt;
			opt.chartIds = {chart->id};
			ptzcolor::Quad hint = quad;
			opt.hint = &hint;
			ptzcolor::DetectResult r = ptzcolor::detectChart(frame->view(), opt);
			if (r.found && r.chartId == chart->id && !r.measured.empty()) {
				job->ok = true;
				job->fromDetector = true;
				job->detected = r;
				job->reading.ok = true;
				job->reading.measured = r.measured;
				job->reading.spots = ptzcolor::samplePatches(frame->view(), r.quad, *chart).spots;
				job->reading.quad = r.quad;
				job->reading.order = r.order;
				job->reading.score = r.score;
			} else if (allow_region) {
				job->reading = ptzcolor::readRegion(frame->view(), quad, *chart);
				job->ok = job->reading.ok && !job->reading.measured.empty() &&
					  job->reading.score <= max_score;
			}
			if (job->ok) {
				job->model = ptzcolor::fit(job->reading.measured, mode);
				job->evaluation = ptzcolor::evaluate(job->reading.measured, job->model);
				job->advice = ptzcolor::cameraAdvice(job->reading.measured, kelvin, fps);
				job->close = ptzcolor::isClose(job->advice.facts);
			}
		} catch (...) {
			/* Always report back, or the wizard would wait for ever */
			job->ok = false;
		}
		postBack(life, [life, gen, job, frame, image]() {
			ColorSession *self = life->self;
			if (!self || self->m_generation != gen || self->m_state != State::Remeasuring)
				return;
			if (!job->ok) {
				self->remeasureFailed("PTZ.Colour.Error.ChartLost");
				return;
			}
			/* Only a picture that stopped changing counts: an iris, a
			 * white balance or a video link may still be catching up */
			const bool steady = self->m_remeasurePrev &&
					    facts_agree(*self->m_remeasurePrev, job->advice.facts);
			if (!steady) {
				if (self->m_remeasurePrev && self->m_remeasureClock.elapsed() > kRemeasureMaxMs) {
					self->remeasureFailed("PTZ.Colour.Suggest.StillChanging");
					return;
				}
				self->m_remeasurePrev = job->advice.facts;
				QTimer::singleShot(kRemeasureGapMs, self,
						   [self, gen]() { self->requestRemeasureFrame(gen); });
				return;
			}
			self->m_remeasurePrev.reset();
			self->m_frame = frame;
			self->m_image = image;
			self->m_reading = job->reading;
			self->m_quad = job->reading.quad;
			self->m_model = job->model;
			self->m_evaluation = job->evaluation;
			self->m_advice = job->advice;
			self->m_close = job->close;
			self->m_hasResult = true;
			self->m_saved = false;
			self->m_lutPath.clear();
			self->m_verification.reset();
			self->m_readFromDetector = job->fromDetector;
			if (job->fromDetector)
				self->m_detected = job->detected;
			else
				self->m_detected.reset();
			self->m_lastGoodFraction = toFraction(self->m_quad, frame->width, frame->height);
			self->m_readingStale = false;
			self->m_remeasureFailed = false;
			if (self->m_judging) {
				self->m_lastOutcome = ptzcolor::judgeOutcome(
					self->m_judging->card, self->m_judging->before, self->m_advice.facts);
				self->m_lastJudged = self->m_judging->card;
				self->m_outcomeByHand = self->m_judgingByHand;
			}
			self->m_judging.reset();
			self->setState(State::Suggesting);
			emit self->frameReady(self->m_image);
			emit self->quadChanged(self->m_quad);
			self->rebuildSuggestions();
			emit self->outcomeReady();
		});
	});
}

void ColorSession::remeasureFailed(const char *locale_key)
{
	m_remeasureFailed = true;
	m_remeasureFailKey = locale_key;
	m_remeasurePrev.reset();
	m_busy = Busy::None;
	if (!holdsLease()) {
		onLeaseLost();
		return;
	}
	setState(State::Suggesting);
	emit error(text(locale_key));
	emit suggestionsChanged();
}

void ColorSession::onLeaseLost()
{
	/* Queued: a lost() from an earlier lease can arrive after a new one */
	if (holdsLease())
		return;
	const bool camera_steps = m_state == State::Suggesting || m_state == State::Applying ||
				  m_state == State::Remeasuring ||
				  (m_state == State::Reading && m_stable == State::Suggesting);
	resetSuggestions();
	if (!camera_steps)
		return;
	m_generation++;
	m_stable = State::Idle;
	setState(State::Idle);
	emit error(text("PTZ.Colour.Error.CameraGone"));
}

void ColorSession::rebuildSuggestions()
{
	auto cam = cameraState(m_device, notAdjustable());
	ptzcolor::AdvisorOptions opt;
	opt.skipped = m_skipped;
	opt.skipped.insert(m_undone.begin(), m_undone.end());
	m_suggestions = ptzcolor::suggestCameraChanges(m_advice, ptzcolor::grayBalance(m_reading.measured), cam, opt);
	emit suggestionsChanged();
}

void ColorSession::releaseLease()
{
	if (m_leaseLostConnection)
		disconnect(m_leaseLostConnection);
	m_leaseLostConnection = QMetaObject::Connection();
	if (!m_lease)
		return;
	/* Changes kept: the camera's expected picture follows them, so a
	 * recall or the stream-start check does not undo them */
	rememberCameraPicture();
	m_lease.reset();
	if (m_idleTimer)
		m_idleTimer->stop();
	emit leaseChanged(false);
}
