/* Phone page - the HTTP server (cpp-httplib)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See phone-server.hpp and docs/phone-api.md.
 */
/* httplib first: on Windows it sets up winsock2/windows.h before anything
 * else pulls in winsock.h */
#include <httplib.h>

#include "phone-server.hpp"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <chrono>
#include <fstream>
#include <sstream>

namespace {

constexpr size_t kMaxBody = 4096;
constexpr int kLongPollSeconds = 25;
const char *const kCookieName = "ptzphone";
constexpr int kTokenSeconds = 12 * 60 * 60;

std::string json_string(const std::string &s)
{
	QJsonObject o;
	o.insert(QStringLiteral("s"), QString::fromStdString(s));
	QByteArray b = QJsonDocument(o).toJson(QJsonDocument::Compact);
	/* {"s":"..."} -> "..." */
	return std::string(b.constData() + 5, (size_t)b.size() - 6);
}

} // namespace

PhoneServer::PhoneServer(PhonePairing::RandomFn rng) : m_pairing(std::move(rng)) {}

PhoneServer::~PhoneServer()
{
	stop();
}

int64_t PhoneServer::nowMs()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void PhoneServer::setTexts(const Texts &texts)
{
	m_texts = texts;
}

void PhoneServer::setActionHandler(ActionFn fn)
{
	m_action = std::move(fn);
}

void PhoneServer::setPreviewHandler(PreviewFn fn)
{
	m_preview = std::move(fn);
}

void PhoneServer::setStaticDir(const std::string &dir)
{
	m_staticDir = dir;
}

void PhoneServer::setAllowedHosts(const std::vector<std::string> &ips)
{
	std::lock_guard<std::mutex> lock(m_hostLock);
	m_hosts.clear();
	for (const auto &ip : ips)
		m_hosts.insert(ip);
	m_hosts.insert("127.0.0.1");
	m_hosts.insert("localhost");
}

int PhoneServer::start(int first_port, int last_port)
{
	if (m_running)
		return m_port;
	m_stopping = false;
	m_server = std::make_unique<httplib::Server>();
	httplib::Server &svr = *m_server;
	svr.set_payload_max_length(kMaxBody);
	svr.set_read_timeout(5, 0);
	svr.set_write_timeout(5, 0);
	svr.set_keep_alive_timeout(5);
	svr.set_keep_alive_max_count(100);
	/* Up to 3 phones, each with a long poll, a picture and an action */
	svr.new_task_queue = [] {
		return new httplib::ThreadPool(12);
	};
	setupRoutes();

	int bound = -1;
	for (int p = first_port; p <= last_port; p++) {
		if (svr.bind_to_port("0.0.0.0", p)) {
			bound = p;
			break;
		}
	}
	if (bound < 0) {
		m_server.reset();
		return -1;
	}
	m_port = bound;
	m_running = true;
	touch();
	m_thread = std::thread([this]() {
		m_server->listen_after_bind();
		m_running = false;
	});
	return bound;
}

void PhoneServer::stop()
{
	if (!m_server)
		return;
	{
		std::lock_guard<std::mutex> lock(m_stateLock);
		m_stopping = true;
	}
	m_stateCv.notify_all();
	m_server->stop();
	if (m_thread.joinable())
		m_thread.join();
	m_server.reset();
	m_running = false;
	m_port = -1;
}

void PhoneServer::publishState(const std::string &json)
{
	{
		std::lock_guard<std::mutex> lock(m_stateLock);
		if (json == m_state)
			return;
		m_state = json;
		m_rev++;
	}
	m_stateCv.notify_all();
}

uint64_t PhoneServer::revision() const
{
	std::lock_guard<std::mutex> lock(m_stateLock);
	return m_rev;
}

std::string PhoneServer::tokenFromCookie(const std::string &cookie)
{
	const std::string key = std::string(kCookieName) + "=";
	size_t pos = 0;
	while (pos < cookie.size()) {
		while (pos < cookie.size() && (cookie[pos] == ' ' || cookie[pos] == ';'))
			pos++;
		size_t end = cookie.find(';', pos);
		if (end == std::string::npos)
			end = cookie.size();
		if (cookie.compare(pos, key.size(), key) == 0)
			return cookie.substr(pos + key.size(), end - pos - key.size());
		pos = end;
	}
	return std::string();
}

/* ------------------------------------------------------------------ checks */

bool PhoneServer::hostAllowed(const httplib::Request &req) const
{
	const std::string host = req.get_header_value("Host");
	const std::string suffix = ":" + std::to_string(m_port.load());
	if (host.size() <= suffix.size() || host.compare(host.size() - suffix.size(), suffix.size(), suffix) != 0)
		return false;
	const std::string name = host.substr(0, host.size() - suffix.size());
	std::lock_guard<std::mutex> lock(m_hostLock);
	return m_hosts.count(name) > 0;
}

bool PhoneServer::originAllowed(const httplib::Request &req) const
{
	const std::string self = "http://" + req.get_header_value("Host");
	if (req.has_header("Origin")) {
		/* Some browsers send "null" for privacy-sensitive requests; never
		 * accept it */
		return req.get_header_value("Origin") == self;
	}
	if (req.method == "POST" && req.has_header("Referer")) {
		const std::string ref = req.get_header_value("Referer");
		return ref == self || ref.compare(0, self.size() + 1, self + "/") == 0;
	}
	return true;
}

bool PhoneServer::authorised(const httplib::Request &req)
{
	return m_pairing.checkToken(tokenFromCookie(req.get_header_value("Cookie")));
}

/* ------------------------------------------------------------------ replies */

void PhoneServer::sendJson(httplib::Response &res, int status, const std::string &json) const
{
	res.status = status;
	res.set_content(json, "application/json; charset=utf-8");
}

void PhoneServer::sendError(httplib::Response &res, int status, const char *code, const std::string &message) const
{
	sendJson(res, status,
		 std::string("{\"ok\":false,\"error\":\"") + code + "\",\"message\":" + json_string(message) + "}");
}

std::string PhoneServer::cookieFor(const std::string &token) const
{
	return std::string(kCookieName) + "=" + token +
	       "; HttpOnly; SameSite=Strict; Path=/; Max-Age=" + std::to_string(kTokenSeconds);
}

void PhoneServer::serveStatic(const std::string &name, httplib::Response &res) const
{
	const char *mime = "text/html; charset=utf-8";
	if (name == "app.js")
		mime = "text/javascript; charset=utf-8";
	else if (name == "app.css")
		mime = "text/css; charset=utf-8";
	std::ifstream f(m_staticDir + "/" + name, std::ios::binary);
	if (m_staticDir.empty() || !f) {
		res.status = 404;
		res.set_content("Not found", "text/plain; charset=utf-8");
		return;
	}
	std::ostringstream ss;
	ss << f.rdbuf();
	res.status = 200;
	res.set_content(ss.str(), mime);
}

/* ------------------------------------------------------------------ routes */

void PhoneServer::setupRoutes()
{
	httplib::Server &svr = *m_server;

	svr.set_pre_routing_handler([this](const httplib::Request &req, httplib::Response &res) {
		if (m_stopping) {
			res.status = 503;
			res.set_content("", "text/plain");
			return httplib::Server::HandlerResponse::Handled;
		}
		if (!hostAllowed(req) || !originAllowed(req)) {
			res.status = 403;
			res.set_content("Forbidden", "text/plain; charset=utf-8");
			return httplib::Server::HandlerResponse::Handled;
		}
		return httplib::Server::HandlerResponse::Unhandled;
	});

	svr.set_post_routing_handler([](const httplib::Request &, httplib::Response &res) {
		res.set_header("Cache-Control", "no-store");
		res.set_header("X-Content-Type-Options", "nosniff");
		res.set_header("X-Frame-Options", "DENY");
		res.set_header("Referrer-Policy", "no-referrer");
		res.set_header("Content-Security-Policy",
			       "default-src 'self'; img-src 'self' data: blob:; style-src 'self' 'unsafe-inline'; "
			       "script-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; "
			       "form-action 'self'");
	});

	svr.set_error_handler([](const httplib::Request &, httplib::Response &res) {
		if (res.body.empty())
			res.set_content(res.status == 404 ? "Not found" : "Error", "text/plain; charset=utf-8");
	});

	svr.Get("/", [this](const httplib::Request &req, httplib::Response &res) {
		/* An already paired phone that opens the QR address again (the
		 * code is spent by then) must not use up pairing attempts */
		if (req.has_param("pair") && authorised(req)) {
			res.set_redirect("/", 303);
			return;
		}
		if (req.has_param("pair")) {
			std::string token;
			if (m_pairing.pairWithCode(req.remote_addr, req.get_param_value("pair"), &token) ==
			    PhonePairing::Result::Ok) {
				touch();
				res.set_header("Set-Cookie", cookieFor(token));
				res.set_redirect("/", 303);
				return;
			}
		}
		serveStatic("index.html", res);
	});
	svr.Get("/index.html",
		[this](const httplib::Request &, httplib::Response &res) { serveStatic("index.html", res); });
	svr.Get("/app.js", [this](const httplib::Request &, httplib::Response &res) { serveStatic("app.js", res); });
	svr.Get("/app.css", [this](const httplib::Request &, httplib::Response &res) { serveStatic("app.css", res); });

	svr.Get("/api/texts", [this](const httplib::Request &req, httplib::Response &res) {
		const bool paired = authorised(req);
		sendJson(res, 200,
			 std::string("{\"ok\":true,\"paired\":") + (paired ? "true" : "false") +
				 ",\"text\":" + (m_texts.textsJson.empty() ? "{}" : m_texts.textsJson) + "}");
	});
	svr.Post("/api/pair", [this](const httplib::Request &req, httplib::Response &res) { handlePair(req, res); });
	svr.Get("/api/state", [this](const httplib::Request &req, httplib::Response &res) { handleState(req, res); });
	svr.Post("/api/action",
		 [this](const httplib::Request &req, httplib::Response &res) { handleAction(req, res); });
	svr.Get("/api/preview.jpg",
		[this](const httplib::Request &req, httplib::Response &res) { handlePreview(req, res); });
}

void PhoneServer::handlePair(const httplib::Request &req, httplib::Response &res)
{
	QJsonParseError err{};
	QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(req.body), &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject()) {
		sendError(res, 400, "bad_request", m_texts.bad);
		return;
	}
	if (authorised(req)) {
		/* Already paired (e.g. the page retried a spent QR code) */
		sendJson(res, 200, "{\"ok\":true}");
		return;
	}
	const QJsonObject o = doc.object();
	std::string token;
	PhonePairing::Result r;
	if (o.contains(QStringLiteral("pin"))) {
		/* Tolerate "123 456" as typed */
		QString pin = o.value(QStringLiteral("pin")).toString();
		pin.remove(QLatin1Char(' '));
		r = m_pairing.pairWithPin(req.remote_addr, pin.left(16).toStdString(), &token);
	} else {
		r = m_pairing.pairWithCode(req.remote_addr,
					   o.value(QStringLiteral("code")).toString().left(64).toStdString(), &token);
	}
	switch (r) {
	case PhonePairing::Result::Ok:
		touch();
		res.set_header("Set-Cookie", cookieFor(token));
		sendJson(res, 200, "{\"ok\":true}");
		return;
	case PhonePairing::Result::Wrong:
		sendError(res, 403, "wrong", m_texts.wrong);
		return;
	case PhonePairing::Result::Locked:
		sendError(res, 429, "locked", m_texts.locked);
		return;
	case PhonePairing::Result::Full:
		sendError(res, 409, "full", m_texts.full);
		return;
	}
}

void PhoneServer::handleState(const httplib::Request &req, httplib::Response &res)
{
	if (!authorised(req)) {
		sendError(res, 401, "not_paired", m_texts.notPaired);
		return;
	}
	bool have_since = false;
	uint64_t since = 0;
	if (req.has_param("since")) {
		try {
			since = std::stoull(req.get_param_value("since"));
			have_since = true;
		} catch (...) {
			have_since = false;
		}
	}
	std::string state;
	uint64_t rev;
	{
		std::unique_lock<std::mutex> lock(m_stateLock);
		if (have_since && since == m_rev) {
			/* One waiting poll per phone: a newer one (the page woke up
			 * or reconnected) releases the older one, whose phone has
			 * usually gone away. httplib can't see a closed connection
			 * while we wait, so without this the worker threads could
			 * all end up waiting for nobody */
			const std::string phone = tokenFromCookie(req.get_header_value("Cookie"));
			const uint64_t mine = ++m_pollGen[phone];
			m_stateCv.notify_all();
			m_stateCv.wait_for(lock, std::chrono::seconds(kLongPollSeconds),
					   [&]() { return m_rev != since || m_stopping || m_pollGen[phone] != mine; });
		}
		state = m_state;
		rev = m_rev;
	}
	if (m_stopping) {
		sendError(res, 503, "busy", m_texts.busy);
		return;
	}
	/* {"a":..} -> {"ok":true,"rev":N,"a":..} */
	std::string head = "{\"ok\":true,\"rev\":" + std::to_string(rev);
	if (state.size() > 2)
		head += "," + state.substr(1);
	else
		head += "}";
	sendJson(res, 200, head);
}

void PhoneServer::handleAction(const httplib::Request &req, httplib::Response &res)
{
	if (!authorised(req)) {
		sendError(res, 401, "not_paired", m_texts.notPaired);
		return;
	}
	if (!m_action) {
		sendError(res, 503, "busy", m_texts.busy);
		return;
	}
	touch();
	Reply r = m_action(req.body);
	touch();
	sendJson(res, r.status, r.json);
}

void PhoneServer::handlePreview(const httplib::Request &req, httplib::Response &res)
{
	if (!authorised(req)) {
		sendError(res, 401, "not_paired", m_texts.notPaired);
		return;
	}
	std::string bytes, mime;
	if (!m_preview || !m_preview(&bytes, &mime) || bytes.empty()) {
		res.status = 404;
		res.set_content("Not found", "text/plain; charset=utf-8");
		return;
	}
	res.status = 200;
	res.set_content(std::move(bytes), mime);
}
