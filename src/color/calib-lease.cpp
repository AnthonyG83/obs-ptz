/* Camera colour calibration - calibration lease, snapshot and Undo all
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Taking/giving back the lease, the registry, the snapshot and "Undo all"
 * (restoreSnapshot, in the order described in calib-lease.hpp).
 */
#include "calib-lease.hpp"

#include <QList>
#include <QTimer>
#include <algorithm>
#include <obs.h>
#include "ptz-device.hpp"

static QList<CalibLease *> &live_leases()
{
	static QList<CalibLease *> leases;
	return leases;
}

std::unique_ptr<CalibLease> CalibLease::acquire(PTZDevice *ptz)
{
	if (!ptz || ptz->calibrationLeased() || leaseFor(ptz))
		return nullptr;
	return std::unique_ptr<CalibLease>(new CalibLease(ptz));
}

CalibLease *CalibLease::leaseFor(const PTZDevice *ptz)
{
	if (!ptz)
		return nullptr;
	for (auto *l : live_leases())
		if (l->isActive() && l->m_device == ptz)
			return l;
	return nullptr;
}

void CalibLease::releaseAll()
{
	/* A lost() handler may delete a lease (its own or another): only
	 * touch leases that still exist */
	const auto leases = live_leases();
	for (auto *l : leases)
		if (live_leases().contains(l))
			l->goInert(false, true);
}

CalibLease::CalibLease(PTZDevice *ptz) : QObject(nullptr), m_device(ptz)
{
	live_leases().append(this);
	const QStringList unanswered = ptz->pictureUnanswered();
	for (const auto &c : ptz->pictureControls()) {
		if (!c.readable)
			continue;
		if (unanswered.contains(c.key)) {
			/* The cached value may be old: don't "restore" it later */
			m_unconfirmed << c.key;
			continue;
		}
		auto v = ptz->confirmedPictureValue(c.key);
		if (v)
			m_snapshot[c.key] = *v;
		else
			m_unconfirmed << c.key;
	}
	connect(ptz, &QObject::destroyed, this, [this]() { goInert(true, true); });
	ptz->setCalibrationLeased(true);
}

CalibLease::~CalibLease()
{
	/* An ordinary release: the owner knows, so no lost() */
	goInert(false, false);
	live_leases().removeAll(this);
}

PTZDevice *CalibLease::device() const
{
	return m_inert ? nullptr : m_device.data();
}

void CalibLease::goInert(bool device_gone, bool notify)
{
	if (m_inert)
		return;
	m_inert = true;
	m_restoring = false;
	m_restoreQueue.clear();
	if (!device_gone && m_device) {
		disconnect(m_device, nullptr, this, nullptr);
		m_device->setCalibrationLeased(false);
	}
	if (notify)
		emit lost();
}

bool CalibLease::canRestore() const
{
	if (!isActive())
		return false;
	for (const auto &key : m_touched) {
		if (!m_snapshot.contains(key))
			continue;
		if (m_uncertain.contains(key))
			return true;
		auto v = m_device->confirmedPictureValue(key);
		if (!v || *v != m_snapshot[key].toInt())
			return true;
	}
	return false;
}

/* Number of mode controls above c (0 for a top-level mode) */
static int mode_depth(const QList<PTZPictureControl> &controls, const PTZPictureControl &c)
{
	int depth = 0;
	QString parent = c.dependsOn;
	while (!parent.isEmpty() && depth < 8) {
		depth++;
		QString next;
		for (const auto &p : controls)
			if (p.key == parent)
				next = p.dependsOn;
		parent = next;
	}
	return depth;
}

bool CalibLease::restoreSnapshot()
{
	if (!isActive() || m_restoring)
		return false;
	PTZDevice *ptz = m_device.data();
	const auto controls = ptz->pictureControls();

	/* Mode controls: anything another control depends on */
	QSet<QString> modes;
	for (const auto &c : controls)
		if (!c.dependsOn.isEmpty())
			modes.insert(c.dependsOn);

	/* Values now (confirmed, for deciding what is active) and at the start */
	QVariantMap now;
	for (const auto &c : controls) {
		if (!c.readable)
			continue;
		if (auto v = ptz->confirmedPictureValue(c.key))
			now[c.key] = *v;
	}
	const QVariantMap &then = m_snapshot;

	/* Touched keys plus the modes above them */
	QSet<QString> wanted = m_touched;
	bool grew = true;
	while (grew) {
		grew = false;
		for (const auto &c : controls)
			if (wanted.contains(c.key) && !c.dependsOn.isEmpty() && !wanted.contains(c.dependsOn)) {
				wanted.insert(c.dependsOn);
				grew = true;
			}
	}

	QStringList first, modeKeys, last;
	QList<PTZPictureControl> modeControls;
	for (const auto &c : controls) {
		if (!wanted.contains(c.key) || !then.contains(c.key))
			continue;
		if (modes.contains(c.key)) {
			modeControls << c;
			continue;
		}
		bool activeNow = ptz_picture_control_active(controls, c, now);
		bool activeThen = ptz_picture_control_active(controls, c, then);
		if (activeNow && !activeThen)
			first << c.key; /* while its mode still lets it be set */
		else if (activeThen)
			last << c.key; /* once its mode is back */
				       /* Inactive both now and at the start: the camera ignores it
		 * (and its mode is restored anyway) */
	}
	std::stable_sort(modeControls.begin(), modeControls.end(),
			 [&controls](const PTZPictureControl &a, const PTZPictureControl &b) {
				 return mode_depth(controls, a) < mode_depth(controls, b);
			 });
	for (const auto &c : modeControls)
		modeKeys << c.key;

	m_restoreQueue = first + modeKeys + last;
	m_restoring = true;
	m_restoreFailed.clear();
	blog(LOG_INFO, "[%s] camera colour: putting back %s", QT_TO_UTF8(ptz->objectName()),
	     m_restoreQueue.isEmpty() ? "nothing" : QT_TO_UTF8(m_restoreQueue.join(", ")));
	/* Always finish from the event loop, never inside this call */
	QTimer::singleShot(0, this, [this]() { restoreNext(); });
	return true;
}

void CalibLease::restoreNext()
{
	if (!m_restoring)
		return; /* went inert meanwhile */
	PTZDevice *ptz = device();
	while (ptz && !m_restoreQueue.isEmpty()) {
		QString key = m_restoreQueue.takeFirst();
		if (!m_snapshot.contains(key))
			continue;
		int want = m_snapshot[key].toInt();
		auto have = ptz->confirmedPictureValue(key);
		if (have && *have == want && !m_uncertain.contains(key))
			continue;
		m_uncertain.insert(key);
		ptz->setPictureValueConfirmed(key, want, this, [this, key](bool ok, std::optional<int>) {
			if (!m_restoring)
				return;
			if (ok)
				m_uncertain.remove(key);
			else
				m_restoreFailed << key;
			restoreNext();
		});
		return; /* one at a time */
	}
	if (!ptz)
		return;
	m_restoring = false;
	if (!m_restoreFailed.isEmpty())
		blog(LOG_INFO, "[%s] camera colour: could not put back %s", QT_TO_UTF8(ptz->objectName()),
		     QT_TO_UTF8(m_restoreFailed.join(", ")));
	emit restoreFinished(m_restoreFailed.isEmpty(), m_restoreFailed);
}
