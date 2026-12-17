/* Pan Tilt Zoom Controls - PTZDevice additions for camera suggestions
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Phase 3 (Camera colour): confirmed-only picture values, setting a picture
 * value and waiting for the camera to confirm it, and the calibration lease
 * flag. See ptz-device.hpp for the contract of each method.
 */
#include <QPointer>
#include <QTimer>
#include <algorithm>
#include "ptz-device.hpp"

std::optional<int> PTZDevice::confirmedPictureValue(const QString &key) const
{
	QByteArray name = ("pic_" + key).toUtf8();
	if (!obs_data_has_user_value(settings, name.constData()))
		return std::nullopt;
	return (int)obs_data_get_int(settings, name.constData());
}

void PTZDevice::setCalibrationLeased(bool leased)
{
	if (calib_leased == leased)
		return;
	calib_leased = leased;
	if (leased) {
		autosave_timer.stop();
		autosave_nudged = false;
		if (delayed_recall_timer.isActive()) {
			ptz_info("scene move to preset %i dropped: camera colour is being set up",
				 delayed_recall_preset);
			delayed_recall_timer.stop();
			delayed_recall_preset = -1;
		}
	}
	ptz_info("camera colour set-up %s", leased ? "started: autosave and automatic moves paused"
						   : "finished: autosave and automatic moves resumed");
	emit calibrationLeaseChanged(leased);
}

namespace {

/* After the value stops being pending and reads as requested (usually the
 * set command completing, which only echoes the value that was sent), wait
 * up to this long for the camera's own read-back. A second report of the
 * requested value ends the wait at once. If none comes in time (a slow
 * link, or inquiries queued behind a mode change) the whole picture is read
 * again and that refresh decides: the echo alone never counts as confirmed,
 * so a camera that accepted the command but kept or clamped the value is
 * caught */
const int kSettleMs = 1000;

/* One setPictureValueConfirmed() call. A child of the device, so it goes
 * when the device goes; finishes exactly once (see finish()) */
class PictureSetWaiter : public QObject {
public:
	PictureSetWaiter(PTZDevice *ptz, const QString &key, int value, QObject *context,
			 PTZDevice::PictureSetCallback callback, int timeout_ms)
		: QObject(ptz),
		  m_ptz(ptz),
		  m_key(key),
		  m_name(("pic_" + key).toUtf8()),
		  m_value(value),
		  m_context(context),
		  m_callback(std::move(callback)),
		  m_timeoutMs(std::max(timeout_ms, 100))
	{
		m_timer.setSingleShot(true);
		m_settle.setSingleShot(true);
		connect(&m_timer, &QTimer::timeout, this, [this]() { onTimeout(); });
		connect(&m_settle, &QTimer::timeout, this, [this]() { onSettled(); });
		/* No one left to tell: stop waiting quietly */
		connect(context, &QObject::destroyed, this, [this]() {
			m_done = true;
			deleteLater();
		});
	}

	~PictureSetWaiter() override
	{
		/* The device is being deleted while we wait: the caller still
		 * hears about it once. The device is not touched here */
		if (!m_done) {
			m_done = true;
			post(false, std::nullopt);
		}
	}

	void start()
	{
		connect(m_ptz, &PTZDevice::settingsChanged, this, [this](OBSData changed) {
			if (obs_data_has_user_value(changed, m_name.constData()))
				evaluate();
		});
		connect(m_ptz, &PTZDevice::pictureRefreshed, this, [this](quint64 epoch) { onRefreshed(epoch); });
		m_timer.start(m_timeoutMs);
		m_ptz->setPictureValue(m_key, m_value);
		if (m_done)
			return;
		/* The driver keeps a value it sent as pending until confirmed. No
		 * pending value means it did not send it (the camera rejected
		 * this setting earlier) or confirmed it on the spot */
		auto pending = m_ptz->pendingPictureValue(m_key);
		if (!pending || *pending != m_value) {
			auto confirmed = m_ptz->confirmedPictureValue(m_key);
			finish(!pending && confirmed == m_value, confirmed);
		}
	}

	/* Superseded by a newer call for the same key, or refused */
	void finish(bool ok, std::optional<int> confirmed)
	{
		if (m_done)
			return;
		m_done = true;
		m_timer.stop();
		m_settle.stop();
		disconnect(m_ptz, nullptr, this, nullptr);
		if (!ok)
			blog(LOG_INFO, "[%s] picture setting %s=%d not confirmed by the camera (it reports %s)",
			     QT_TO_UTF8(m_ptz->objectName()), QT_TO_UTF8(m_key), m_value,
			     confirmed ? QT_TO_UTF8(QString::number(*confirmed)) : "nothing");
		post(ok, confirmed);
		deleteLater();
	}

private:
	/* The callback runs from the event loop, on the context's (UI)
	 * thread, and never if the context is gone by then */
	void post(bool ok, std::optional<int> confirmed)
	{
		if (!m_context || !m_callback)
			return;
		auto callback = m_callback;
		QTimer::singleShot(0, m_context.data(), [callback, ok, confirmed]() { callback(ok, confirmed); });
	}

	void evaluate()
	{
		if (m_done)
			return;
		auto pending = m_ptz->pendingPictureValue(m_key);
		if (pending && *pending == m_value) {
			/* Still on its way (an inquiry read before the camera
			 * applied it does not count) */
			m_settle.stop();
			return;
		}
		auto confirmed = m_ptz->confirmedPictureValue(m_key);
		if (pending) {
			/* Someone sent a different value for this control since */
			finish(false, confirmed);
			return;
		}
		if (confirmed == m_value) {
			/* The first report may be the set command completing;
			 * the next one is the camera reading it back */
			if (m_settle.isActive() && !m_refreshing) {
				finish(true, confirmed);
				return;
			}
			m_settle.start(kSettleMs);
		} else {
			/* Refused, or it read back something else. The camera may
			 * still be slow to apply it: the timeout and its refresh
			 * have the final say */
			m_settle.stop();
		}
	}

	void onSettled()
	{
		if (m_done || m_refreshing)
			return;
		/* No read-back yet: ask the camera for everything once */
		startRefresh();
	}

	void startRefresh()
	{
		m_refreshing = true;
		m_settle.stop();
		m_refreshEpoch = m_ptz->pictureEpoch() + 1;
		m_timer.start(m_timeoutMs);
		m_ptz->refreshPicture(); /* may finish (and call us back) at once */
	}

	void onTimeout()
	{
		auto confirmed = m_ptz->confirmedPictureValue(m_key);
		if (m_refreshing) {
			/* The refresh never finished */
			finish(false, confirmed);
			return;
		}
		/* Nothing conclusive yet (or only the completion echo): ask the
		 * camera for everything once */
		startRefresh();
	}

	void onRefreshed(quint64 epoch)
	{
		if (m_done || !m_refreshing || epoch < m_refreshEpoch)
			return;
		if (m_ptz->pictureUnanswered().contains(m_key)) {
			/* The camera did not answer for this control: unknown */
			finish(false, std::nullopt);
			return;
		}
		auto confirmed = m_ptz->confirmedPictureValue(m_key);
		auto pending = m_ptz->pendingPictureValue(m_key);
		finish(!pending && confirmed == m_value, confirmed);
	}

	PTZDevice *m_ptz;
	QString m_key;
	QByteArray m_name;
	int m_value;
	QPointer<QObject> m_context;
	PTZDevice::PictureSetCallback m_callback;
	int m_timeoutMs;
	QTimer m_timer;
	QTimer m_settle;
	bool m_done = false;
	bool m_refreshing = false;
	quint64 m_refreshEpoch = 0;
};

} // namespace

void PTZDevice::setPictureValueConfirmed(const QString &key, int value, QObject *context, PictureSetCallback callback,
					 int timeout_ms)
{
	if (!context)
		return; /* contract: context is required */

	/* A newer request for the same control ends the one still waiting */
	if (auto old = pic_set_waiters.value(key))
		static_cast<PictureSetWaiter *>(old.data())->finish(false, confirmedPictureValue(key));
	pic_set_waiters.remove(key);

	/* Only declared values of controls the camera can report back, so
	 * every change can be checked. Picture keys only: focus, zoom,
	 * pan/tilt and presets are not picture controls */
	const PTZPictureControl *control = nullptr;
	const auto controls = pictureControls();
	for (const auto &c : controls)
		if (c.key == key)
			control = &c;
	const char *refusal = nullptr;
	if (!supportsPictureApply())
		refusal = "this camera can't confirm picture settings";
	else if (!control)
		refusal = "unknown setting";
	else if (!control->readable)
		refusal = "the camera can't report this setting back";
	else if (!control->allows(value))
		refusal = "value outside the setting's range";
	if (refusal) {
		ptz_info("picture setting %s=%d refused: %s", QT_TO_UTF8(key), value, refusal);
		QPointer<QObject> guard(context);
		std::optional<int> current = confirmedPictureValue(key);
		QTimer::singleShot(0, context, [guard, callback, current]() {
			if (guard && callback)
				callback(false, current);
		});
		return;
	}

	ptz_debug("setting picture %s=%d and waiting for the camera to confirm it", QT_TO_UTF8(key), value);
	auto waiter = new PictureSetWaiter(this, key, value, context, std::move(callback), timeout_ms);
	pic_set_waiters[key] = waiter;
	waiter->start();
}
