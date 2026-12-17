/* Phone page - bridge between the HTTP server and the Camera colour dock
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Lives on the UI thread, owned by the ColorDock. While running it:
 * - publishes ColorDock::phoneState() (plus the preview revision) to the
 *   server about four times a second; the server bumps the revision only
 *   when the JSON changed, which answers the phones' long polls;
 * - runs phone actions on the UI thread: the HTTP thread queues the work
 *   with QMetaObject::invokeMethod(this, ...) and waits at most 5 s,
 *   giving up straight away when the server is stopping (the same pattern
 *   as run_on_ui in ptz-websocket.cpp), so the UI thread never waits for
 *   an HTTP thread except in stop(), which only joins handlers that are
 *   about to return;
 * - keeps a small preview picture (max 640 px wide, the found card
 *   outline drawn) at most twice a second while a phone is paired; the
 *   JPEG is encoded on the HTTP thread (QImage::save into a QBuffer, PNG
 *   when Qt's JPEG plugin is missing);
 * - stops the server after 30 minutes without a pairing, an action or a
 *   change in the wizard, and on unload (shutdownAll()).
 *
 * Port: "port" in <module config>/phone.json, default 8088; when taken the
 * next seven are tried (8089-8095 by default; the installer's firewall
 * rule covers 8088-8095).
 */
#pragma once

#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <memory>
#include <mutex>
#include <string>

class ColorDock;
class PhoneServer;
class QTimer;

class PhoneBridge : public QObject {
	Q_OBJECT

public:
	static constexpr int DefaultPort = 8088;
	static constexpr int PortsToTry = 8; /* the port and the next seven */
	static constexpr int IdleMinutes = 30;

	explicit PhoneBridge(ColorDock *dock);
	~PhoneBridge() override;

	/* Starts the server (no-op when running). False: lastError() says why
	 * in plain words */
	bool start();
	void stop();
	bool running() const;

	/* The address shown in the QR code and under Details */
	QStringList addresses() const { return m_addresses; }
	QString address() const { return m_address; }
	void setAddress(const QString &ip);
	/* Looks for the computer's addresses again (network changed) */
	void refreshAddresses();
	int port() const;
	/* The preferred port was taken and another one is used */
	bool portWasBusy() const { return m_portBusy; }
	QString lastError() const { return m_error; }

	/* http://ip:port/?pair=<code> for the QR code */
	QString pairUrl() const;
	/* http://ip:port for typing */
	QString baseUrl() const;
	QString pin() const;
	int phoneCount() const;
	bool lockedOut() const;
	void forgetPhones();
	void newCode();

	/* At least one phone is paired while running (the dock then keeps
	 * the live search going while it is hidden) */
	bool phoneActive() const;

	/* Stops every bridge (obs_module_unload) */
	static void shutdownAll();

signals:
	/* Code, PIN or phone count changed */
	void pairingChanged();
	void runningChanged(bool running);
	/* Stopped after 30 minutes without use */
	void stoppedIdle();

private:
	void tick();
	void publishNow();
	void updatePreview();
	QJsonObject runAction(const QJsonObject &request);
	static int configuredPort();
	std::string textsJson() const;
	/* HTTP thread: encoded preview */
	bool previewBytes(std::string *bytes, std::string *mime);

	QPointer<ColorDock> m_dock;
	std::unique_ptr<PhoneServer> m_server;
	QTimer *m_timer = nullptr;
	QStringList m_addresses;
	QString m_address;
	bool m_portBusy = false;
	QString m_error;
	/* Idle clock: the last time the wizard state changed */
	qint64 m_lastChangeMs = 0;
	QJsonObject m_lastState; /* without the preview fields */

	/* The last action that asked the on-air question, for confirm_live */
	QJsonObject m_pendingLive;
	qint64 m_pendingLiveMs = 0;

	/* Preview (UI thread writes, HTTP thread reads) */
	std::mutex m_previewLock;
	QImage m_previewImage;
	quint64 m_previewRev = 0;
	std::string m_previewBytes;
	std::string m_previewMime;
	quint64 m_previewEncodedRev = 0;
	/* UI thread only */
	qint64 m_previewKey = 0;
	qint64 m_previewAtMs = 0;
};
