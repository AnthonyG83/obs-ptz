/* Camera colour calibration - calibration lease, snapshot and Undo all
 *
 * SPDX-License-Identifier: GPLv2
 *
 * While the colour wizard may change a camera's picture settings it holds a
 * CalibLease on that PTZDevice. Holding it:
 *  - pauses autosave, automatic preset moves (scene-driven / PTZ Action /
 *    websocket) and the stream-start drift check for that device
 *    (PTZDevice::calibrationLeased(); hooks listed in ptz-device.hpp),
 *  - keeps a snapshot of every readable picture control's CONFIRMED value
 *    taken at acquire() (the caller refreshes the picture first and waits
 *    for the epoch), which restoreSnapshot() ("Undo all") puts back,
 *  - remembers which advisor keys this calibration changed (markTouched) and
 *    which controls turned out "not adjustable on this camera"
 *    (markNotAdjustable) for the rest of this calibration.
 *
 * Ownership and lifetime (UI thread only):
 *  - acquire() returns a std::unique_ptr owned by ColorSession (m_lease).
 *    Destroying it gives the lease back (the camera keeps its current
 *    settings: releasing never restores anything by itself).
 *  - At most one lease per device: acquire() returns nullptr when the device
 *    is already leased (another session) or is null.
 *  - Released on: session end (ColorSession::cancel(), start() on another
 *    camera/shot, ~ColorSession), dock close (the dock cancels its session),
 *    plugin unload (CalibLease::releaseAll() from obs_module_unload, before
 *    ColorSession::waitForWorkers()), device deletion (the lease watches
 *    QObject::destroyed, becomes inert and emits lost()).
 *  - releaseAll() also makes every live lease inert and emits lost(); the
 *    unique_ptrs stay valid and can be destroyed later safely.
 *
 * Undo all order (restoreSnapshot): only touched() keys are restored, with
 * their mode controls, each value through
 * PTZDevice::setPictureValueConfirmed, one at a time:
 *   1. touched value controls (not modes) that are ACTIVE under the current
 *      modes and whose snapshot value is not active under the snapshot
 *      modes (they must be set before their mode goes back to Auto),
 *   2. mode controls (any control another control dependsOn: ae_mode,
 *      wb_mode, ...) that are touched or whose dependants are touched,
 *      parents before children,
 *   3. the remaining touched value controls that are active under the
 *      snapshot modes,
 *   skipping any whose confirmed value already equals the snapshot (unless
 *   the key is uncertain, see markUncertain) and any key without a snapshot
 *   value. A failed key is recorded and the restore goes on. Then
 *   restoreFinished(ok, failed_keys).
 *
 * Controls the camera did not answer in the last picture refresh
 * (PTZDevice::pictureUnanswered()) are left out of the snapshot: their
 * cached value may be old, and putting an old value back is a change.
 */
#pragma once

#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QVariantMap>
#include <memory>

class PTZDevice;

class CalibLease : public QObject {
	Q_OBJECT

public:
	/* Takes the lease (PTZDevice::setCalibrationLeased(true)) and snapshots
	 * confirmedPictureValue() of every readable control. nullptr when ptz is
	 * null or already leased */
	static std::unique_ptr<CalibLease> acquire(PTZDevice *ptz);
	/* The live lease on ptz, or nullptr (not owning) */
	static CalibLease *leaseFor(const PTZDevice *ptz);
	/* Plugin unload: every lease gives its device back and goes inert */
	static void releaseAll();

	~CalibLease() override; /* gives the lease back unless already inert */

	PTZDevice *device() const; /* nullptr once inert (device deleted / releaseAll) */
	bool isActive() const { return !m_inert && m_device; }

	/* key -> confirmed raw value at acquire(); controls with no confirmed
	 * value are absent and listed in unconfirmedAtStart() */
	QVariantMap snapshot() const { return m_snapshot; }
	QStringList unconfirmedAtStart() const { return m_unconfirmed; }

	/* Advisor keys this calibration has sent (Apply, one-push, undo) */
	void markTouched(const QString &key) { m_touched.insert(key); }
	QSet<QString> touched() const { return m_touched; }
	/* A value was sent for this key and the camera has not confirmed what it
	 * has now (the set or its put-back was not confirmed, or is still on its
	 * way): the cached value can't be trusted, so canRestore() counts it and
	 * restoreSnapshot() sends the snapshot value even when the cache already
	 * equals it. clearUncertain() once the camera confirmed a value */
	void markUncertain(const QString &key) { m_uncertain.insert(key); }
	void clearUncertain(const QString &key) { m_uncertain.remove(key); }
	QSet<QString> uncertain() const { return m_uncertain; }
	/* Some touched key's confirmed value differs from the snapshot, or is
	 * uncertain */
	bool canRestore() const;

	/* Apply was not confirmed on this control: the wizard treats it as
	 * "not adjustable on this camera" until the lease ends */
	void markNotAdjustable(const QString &key) { m_notAdjustable.insert(key); }
	QSet<QString> notAdjustable() const { return m_notAdjustable; }

	/* "Undo all": puts touched keys back to the snapshot in the safe order
	 * described above. Returns false (and does nothing) if inert or a
	 * restore is already running. Emits restoreFinished when done */
	bool restoreSnapshot();
	bool isRestoring() const { return m_restoring; }

signals:
	/* failed = keys the camera did not confirm (empty when ok) */
	void restoreFinished(bool ok, const QStringList &failed);
	/* The device was deleted or the plugin is unloading; the lease is inert */
	void lost();

private:
	explicit CalibLease(PTZDevice *ptz);
	/* device_gone: don't touch the device (it is being deleted).
	 * notify: emit lost() (not on an ordinary release by the owner) */
	void goInert(bool device_gone, bool notify);
	void restoreNext();

	QPointer<PTZDevice> m_device;
	bool m_inert = false;
	QVariantMap m_snapshot;
	QStringList m_unconfirmed;
	QSet<QString> m_touched;
	QSet<QString> m_notAdjustable;
	QSet<QString> m_uncertain;
	bool m_restoring = false;
	QStringList m_restoreQueue; /* keys still to restore, in order */
	QStringList m_restoreFailed;
};
