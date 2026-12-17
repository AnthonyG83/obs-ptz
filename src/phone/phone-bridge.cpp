/* Phone page - bridge between the HTTP server and the Camera colour dock
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See phone-bridge.hpp.
 */
#include "phone-bridge.hpp"

#include <obs-module.h>
#include <util/bmem.h>
#include <QBuffer>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QPolygonF>
#include <QRandomGenerator>
#include <QSemaphore>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <atomic>
#include <memory>
#include "color/color-dock.hpp"
#include "phone-qr.hpp"
#include "phone-server.hpp"

namespace {

constexpr int kTickMs = 250;
constexpr int kActionTimeoutMs = 5000;
constexpr int kPreviewMinMs = 500;
constexpr int kPreviewMaxWidth = 640;
constexpr qint64 kConfirmLiveMs = 60 * 1000;

QSet<PhoneBridge *> &bridges()
{
	static QSet<PhoneBridge *> s;
	return s;
}

QString tr_text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

std::string tr_std(const char *key)
{
	return std::string(obs_module_text(key));
}

qint64 now_ms()
{
	return PhoneServer::nowMs();
}

std::string to_json(const QJsonObject &o)
{
	return QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString();
}

/* QJsonObject sorts its keys; the page shows "buttons" in the order of its
 * keys, so that object is written by hand in the "order" given */
std::string stateJson(QJsonObject state)
{
	const QJsonObject buttons = state.take(QStringLiteral("buttons")).toObject();
	const QJsonArray order = state.value(QStringLiteral("order")).toArray();
	std::string json = to_json(state);
	std::string b = "\"buttons\":{";
	bool first = true;
	for (const QJsonValue name : order) {
		const QString key = name.toString();
		if (!buttons.contains(key))
			continue;
		/* Keys are our own action names: [a-z_] only */
		b += (first ? "\"" : ",\"") + key.toStdString() +
		     "\":" + (buttons.value(key).toBool() ? "true" : "false");
		first = false;
	}
	b += "}";
	if (json.size() > 2)
		b += ",";
	json.insert(1, b);
	return json;
}

} // namespace

PhoneBridge::PhoneBridge(ColorDock *dock) : QObject(dock), m_dock(dock)
{
	m_timer = new QTimer(this);
	m_timer->setInterval(kTickMs);
	connect(m_timer, &QTimer::timeout, this, &PhoneBridge::tick);
	bridges().insert(this);
}

PhoneBridge::~PhoneBridge()
{
	bridges().remove(this);
	stop();
}

void PhoneBridge::shutdownAll()
{
	const auto all = bridges();
	for (PhoneBridge *b : all)
		b->stop();
}

int PhoneBridge::configuredPort()
{
	int port = DefaultPort;
	char *path = obs_module_config_path("phone.json");
	if (path) {
		if (QFileInfo::exists(QString::fromUtf8(path))) {
			obs_data_t *data = obs_data_create_from_json_file(path);
			if (data) {
				const long long p = obs_data_get_int(data, "port");
				if (p >= 1024 && p <= 65535 - PortsToTry)
					port = (int)p;
				obs_data_release(data);
			}
		}
		bfree(path);
	}
	return port;
}

std::string PhoneBridge::textsJson() const
{
	QJsonObject t;
	t.insert(QStringLiteral("title"), tr_text("PTZ.Colour.Dock.Name"));
	t.insert(QStringLiteral("disconnected"), tr_text("PTZ.Phone.Page.Disconnected"));
	t.insert(QStringLiteral("pinTitle"), tr_text("PTZ.Phone.Page.PinTitle"));
	t.insert(QStringLiteral("pinButton"), tr_text("PTZ.Phone.Page.PinButton"));
	t.insert(QStringLiteral("pinHelp"), tr_text("PTZ.Phone.Page.PinHelp"));
	t.insert(QStringLiteral("cancel"), tr_text("PTZ.Colour.Cancel"));
	t.insert(QStringLiteral("confirmTitle"), tr_text("PTZ.Phone.Page.ConfirmTitle"));
	t.insert(QStringLiteral("preview"), tr_text("PTZ.Phone.Page.Preview"));
	t.insert(QStringLiteral("cornersOnPc"), tr_text("PTZ.Phone.Page.CornersPage"));
	t.insert(QStringLiteral("stopped"), tr_text("PTZ.Phone.Page.Stopped"));
	return to_json(t);
}

bool PhoneBridge::start()
{
	m_error.clear();
	if (running())
		return true;
	refreshAddresses();
	if (m_addresses.isEmpty()) {
		m_error = tr_text("PTZ.Phone.NoNetwork");
		return false;
	}

	m_server = std::make_unique<PhoneServer>([](uint8_t *data, size_t size) {
		/* Cryptographically secure on every platform */
		QRandomGenerator *rng = QRandomGenerator::system();
		size_t i = 0;
		while (i < size) {
			quint32 v = rng->generate();
			for (int k = 0; k < 4 && i < size; k++, i++)
				data[i] = (uint8_t)((v >> (8 * k)) & 0xff);
		}
	});

	PhoneServer::Texts texts;
	texts.textsJson = textsJson();
	texts.wrong = tr_std("PTZ.Phone.Error.Wrong");
	texts.locked = tr_std("PTZ.Phone.Error.Locked");
	texts.full = tr_std("PTZ.Phone.Error.Full");
	texts.notPaired = tr_std("PTZ.Phone.Error.NotPaired");
	texts.busy = tr_std("PTZ.Phone.Error.Busy");
	texts.unknown = tr_std("PTZ.Phone.Error.Unknown");
	texts.bad = tr_std("PTZ.Phone.Error.Unknown");
	m_server->setTexts(texts);

	char *index = obs_module_file("phone/index.html");
	if (index) {
		m_server->setStaticDir(QFileInfo(QString::fromUtf8(index)).absolutePath().toStdString());
		bfree(index);
	}

	std::vector<std::string> hosts;
	for (const QString &ip : m_addresses)
		hosts.push_back(ip.toStdString());
	m_server->setAllowedHosts(hosts);

	/* Actions: HTTP thread -> UI thread, waited for with a timeout */
	PhoneServer *server = m_server.get();
	QPointer<PhoneBridge> self(this);
	m_server->setActionHandler([server, self](const std::string &body) -> PhoneServer::Reply {
		PhoneServer::Reply reply;
		QJsonParseError err{};
		const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(body), &err);
		if (err.error != QJsonParseError::NoError || !doc.isObject()) {
			QJsonObject o{{QStringLiteral("ok"), false},
				      {QStringLiteral("error"), QStringLiteral("bad_request")},
				      {QStringLiteral("message"), tr_text("PTZ.Phone.Error.Unknown")}};
			reply.status = 400;
			reply.json = to_json(o);
			return reply;
		}
		struct Shared {
			QSemaphore done;
			std::atomic<bool> abandoned{false};
			QJsonObject result;
		};
		auto shared = std::make_shared<Shared>();
		const QJsonObject request = doc.object();
		PhoneBridge *target = self.data();
		bool queued = target && !server->stopping() &&
			      QMetaObject::invokeMethod(
				      target,
				      [target, request, shared]() {
					      if (!shared->abandoned)
						      shared->result = target->runAction(request);
					      shared->done.release();
				      },
				      Qt::QueuedConnection);
		bool ok = false;
		if (queued) {
			for (int waited = 0; waited < kActionTimeoutMs && !server->stopping(); waited += 100) {
				if (shared->done.tryAcquire(1, 100)) {
					ok = true;
					break;
				}
			}
		}
		if (!ok) {
			shared->abandoned = true;
			QJsonObject o{{QStringLiteral("ok"), false},
				      {QStringLiteral("error"), QStringLiteral("busy")},
				      {QStringLiteral("message"), tr_text("PTZ.Phone.Error.Busy")}};
			reply.status = 503;
			reply.json = to_json(o);
			return reply;
		}
		const QString error = shared->result.value(QStringLiteral("error")).toString();
		if (error == QLatin1String("unknown_action") || error == QLatin1String("bad_request"))
			reply.status = 400;
		reply.json = to_json(shared->result);
		return reply;
	});
	m_server->setPreviewHandler(
		[this](std::string *bytes, std::string *mime) { return previewBytes(bytes, mime); });
	m_server->pairing().setOnChanged([self]() {
		/* Any thread -> UI thread */
		QMetaObject::invokeMethod(
			self.data(),
			[self]() {
				if (self)
					emit self->pairingChanged();
			},
			Qt::QueuedConnection);
	});

	const int preferred = configuredPort();
	const int port = m_server->start(preferred, preferred + PortsToTry - 1);
	if (port < 0) {
		m_server.reset();
		m_error = tr_text("PTZ.Phone.StartFailed");
		blog(LOG_WARNING, "[ptz] phone page: no free port in %d-%d", preferred, preferred + PortsToTry - 1);
		return false;
	}
	m_portBusy = port != preferred;
	blog(LOG_INFO, "[ptz] phone page started on port %d", port);
	m_lastChangeMs = now_ms();
	m_lastState = QJsonObject();
	m_previewKey = 0;
	publishNow();
	m_timer->start();
	emit runningChanged(true);
	emit pairingChanged();
	return true;
}

void PhoneBridge::stop()
{
	if (!m_server)
		return;
	m_timer->stop();
	/* Wakes the long polls; handlers waiting for the UI thread give up */
	m_server->stop();
	m_server.reset();
	{
		std::lock_guard<std::mutex> lock(m_previewLock);
		m_previewImage = QImage();
		m_previewBytes.clear();
	}
	m_pendingLive = QJsonObject();
	blog(LOG_INFO, "[ptz] phone page stopped");
	emit runningChanged(false);
	emit pairingChanged();
}

bool PhoneBridge::running() const
{
	return m_server && m_server->running();
}

void PhoneBridge::refreshAddresses()
{
	m_addresses = phone::lanAddresses();
	if (!m_addresses.contains(m_address))
		m_address = m_addresses.isEmpty() ? QString() : m_addresses.first();
	if (m_server) {
		std::vector<std::string> hosts;
		for (const QString &ip : m_addresses)
			hosts.push_back(ip.toStdString());
		m_server->setAllowedHosts(hosts);
	}
}

void PhoneBridge::setAddress(const QString &ip)
{
	if (m_addresses.contains(ip) && ip != m_address) {
		m_address = ip;
		emit pairingChanged();
	}
}

int PhoneBridge::port() const
{
	return m_server ? m_server->port() : -1;
}

QString PhoneBridge::baseUrl() const
{
	if (!m_server || m_address.isEmpty())
		return QString();
	return QStringLiteral("http://%1:%2").arg(m_address).arg(m_server->port());
}

QString PhoneBridge::pairUrl() const
{
	if (!m_server)
		return QString();
	return baseUrl() + QStringLiteral("/?pair=") + QString::fromStdString(m_server->pairing().code());
}

QString PhoneBridge::pin() const
{
	return m_server ? QString::fromStdString(m_server->pairing().pin()) : QString();
}

int PhoneBridge::phoneCount() const
{
	return m_server ? m_server->pairing().phoneCount() : 0;
}

bool PhoneBridge::lockedOut() const
{
	return m_server && m_server->pairing().lockedOut();
}

void PhoneBridge::forgetPhones()
{
	if (m_server)
		m_server->pairing().forgetAll();
}

void PhoneBridge::newCode()
{
	if (m_server)
		m_server->pairing().newCode();
}

bool PhoneBridge::phoneActive() const
{
	return running() && phoneCount() > 0;
}

/* ------------------------------------------------------------------ UI thread work */

void PhoneBridge::tick()
{
	if (!m_server)
		return;
	if (!m_server->running()) {
		/* httplib stopped on its own (socket error) */
		stop();
		return;
	}
	if (phoneCount() > 0)
		updatePreview();
	publishNow();

	const qint64 now = now_ms();
	const qint64 last = std::max<qint64>(m_lastChangeMs, m_server->lastActivityMs());
	if (now - last > (qint64)IdleMinutes * 60 * 1000) {
		blog(LOG_INFO, "[ptz] phone page: stopping after %d minutes without use", IdleMinutes);
		stop();
		emit stoppedIdle();
	}
}

void PhoneBridge::publishNow()
{
	if (!m_server)
		return;
	QJsonObject state = m_dock ? m_dock->phoneState()
				   : QJsonObject{{QStringLiteral("page"), QStringLiteral("none")}};
	/* Idle clock: a new preview picture alone doesn't count as use */
	if (state != m_lastState) {
		if (!m_lastState.isEmpty())
			m_lastChangeMs = now_ms();
		m_lastState = state;
	}
	quint64 preview_rev;
	bool have_preview;
	{
		std::lock_guard<std::mutex> lock(m_previewLock);
		preview_rev = m_previewRev;
		have_preview = !m_previewImage.isNull();
	}
	state.insert(QStringLiteral("preview"), have_preview);
	state.insert(QStringLiteral("previewRev"), (double)preview_rev);
	m_server->publishState(stateJson(state));
}

void PhoneBridge::updatePreview()
{
	if (!m_dock)
		return;
	const qint64 now = now_ms();
	if (now - m_previewAtMs < kPreviewMinMs)
		return;
	QImage src;
	ptzcolor::Quad quad{};
	bool outline = false;
	if (!m_dock->phonePreviewSource(&src, &quad, &outline) || src.isNull()) {
		std::lock_guard<std::mutex> lock(m_previewLock);
		if (!m_previewImage.isNull()) {
			m_previewImage = QImage();
			m_previewBytes.clear();
			m_previewRev++;
		}
		m_previewKey = 0;
		return;
	}
	/* Same picture and outline: nothing new */
	qint64 key = src.cacheKey();
	if (outline)
		for (const auto &p : quad)
			key = key * 31 + (qint64)(p.x * 8.0) * 7 + (qint64)(p.y * 8.0);
	else
		key = key * 31 + 1;
	if (key == m_previewKey)
		return;
	m_previewKey = key;
	m_previewAtMs = now;

	const double s = src.width() > kPreviewMaxWidth ? (double)kPreviewMaxWidth / src.width() : 1.0;
	QImage img = (s < 1.0 ? src.scaledToWidth(kPreviewMaxWidth, Qt::SmoothTransformation) : src)
			     .convertToFormat(QImage::Format_RGB32);
	if (outline) {
		QPainter p(&img);
		p.setRenderHint(QPainter::Antialiasing, true);
		QPolygonF poly;
		for (const auto &pt : quad)
			poly << QPointF(pt.x * s, pt.y * s);
		p.setPen(QPen(QColor(0, 0, 0, 160), 6.0));
		p.drawPolygon(poly);
		p.setPen(QPen(QColor(60, 220, 90), 3.0));
		p.drawPolygon(poly);
	}
	std::lock_guard<std::mutex> lock(m_previewLock);
	m_previewImage = img;
	m_previewRev++;
}

bool PhoneBridge::previewBytes(std::string *bytes, std::string *mime)
{
	QImage img;
	quint64 rev;
	{
		std::lock_guard<std::mutex> lock(m_previewLock);
		if (m_previewImage.isNull())
			return false;
		if (m_previewEncodedRev == m_previewRev && !m_previewBytes.empty()) {
			*bytes = m_previewBytes;
			*mime = m_previewMime;
			return true;
		}
		img = m_previewImage; /* shared copy; QImage is reentrant */
		rev = m_previewRev;
	}
	QByteArray data;
	QBuffer buf(&data);
	buf.open(QIODevice::WriteOnly);
	std::string type = "image/jpeg";
	/* OBS ships Qt's JPEG plugin (imageformats/qjpeg) on Windows and
	 * macOS; PNG is built into QtGui if it is ever missing */
	if (!img.save(&buf, "JPG", 70)) {
		data.clear();
		buf.seek(0);
		if (!img.save(&buf, "PNG"))
			return false;
		type = "image/png";
	}
	std::lock_guard<std::mutex> lock(m_previewLock);
	if (rev == m_previewRev) {
		m_previewBytes.assign(data.constData(), (size_t)data.size());
		m_previewMime = type;
		m_previewEncodedRev = rev;
	}
	bytes->assign(data.constData(), (size_t)data.size());
	*mime = type;
	return true;
}

QJsonObject PhoneBridge::runAction(const QJsonObject &request)
{
	QJsonObject req = request;
	const QString action = req.value(QStringLiteral("action")).toString();
	if (action == QLatin1String("confirm_live")) {
		if (m_pendingLive.isEmpty() || now_ms() - m_pendingLiveMs > kConfirmLiveMs) {
			m_pendingLive = QJsonObject();
			return QJsonObject{{QStringLiteral("ok"), false},
					   {QStringLiteral("error"), QStringLiteral("not_now")},
					   {QStringLiteral("message"), tr_text("PTZ.Phone.Error.NotNow")}};
		}
		req = m_pendingLive;
		QJsonObject answers = req.value(QStringLiteral("confirm")).toObject();
		answers.insert(QStringLiteral("onair"), QStringLiteral("yes"));
		req.insert(QStringLiteral("confirm"), answers);
	}
	if (!m_dock)
		return QJsonObject{{QStringLiteral("ok"), false},
				   {QStringLiteral("error"), QStringLiteral("not_now")},
				   {QStringLiteral("message"), tr_text("PTZ.Phone.Error.NotNow")}};

	QJsonObject reply = m_dock->phoneAction(req);
	const QJsonObject confirm = reply.value(QStringLiteral("confirm")).toObject();
	if (confirm.value(QStringLiteral("id")).toString() == QLatin1String("onair")) {
		m_pendingLive = req;
		m_pendingLiveMs = now_ms();
	} else if (reply.value(QStringLiteral("ok")).toBool()) {
		m_pendingLive = QJsonObject();
	}
	m_lastChangeMs = now_ms();
	/* The reply's rev already includes what the action did */
	publishNow();
	if (m_server)
		reply.insert(QStringLiteral("rev"), (double)m_server->revision());
	return reply;
}
