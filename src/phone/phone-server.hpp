/* Phone page - the HTTP server (cpp-httplib)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Serves the phone page (data/phone/) and its JSON API, see
 * docs/phone-api.md. Plain HTTP on the local network; off until start().
 *
 * Threads: httplib accepts on its own thread (started by start()) and
 * answers on its worker pool. Nothing here touches Qt widgets, OBS or the
 * ColorSession: the owner (PhoneBridge, UI thread) pushes the state in
 * with publishState() and answers actions through the ActionFn, which is
 * called on an HTTP thread and must marshal to the UI thread itself (and
 * give up when stopping() turns true). stop() wakes every long poll,
 * stops httplib and joins its threads; it only waits for handlers that are
 * already running, and those return within about 100 ms once stopping().
 *
 * Checks on every request: the Host header must be one of the computer's
 * addresses given to setAllowedHosts() (or 127.0.0.1/localhost) with the
 * port in use (stops DNS rebinding), an Origin header must be that same
 * origin, POST bodies are at most 4 KB, and every /api/ call except
 * /api/texts and /api/pair needs a valid session cookie (PhonePairing).
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "phone-pairing.hpp"

namespace httplib {
class Server;
struct Request;
struct Response;
} // namespace httplib

class PhoneServer {
public:
	/* Translated texts the server needs on its own threads */
	struct Texts {
		std::string textsJson; /* the "text" object of /api/texts, a JSON object */
		std::string wrong, locked, full, notPaired, busy, unknown, bad;
	};
	/* Reply to an action: HTTP status and a JSON object */
	struct Reply {
		int status = 200;
		std::string json;
	};
	/* Called on an HTTP thread with the request body (JSON object text) */
	using ActionFn = std::function<Reply(const std::string &body)>;
	/* Called on an HTTP thread: the newest preview picture (bytes, MIME
	 * type); false when there is none */
	using PreviewFn = std::function<bool(std::string *bytes, std::string *mime)>;

	explicit PhoneServer(PhonePairing::RandomFn rng);
	~PhoneServer();
	PhoneServer(const PhoneServer &) = delete;
	PhoneServer &operator=(const PhoneServer &) = delete;

	/* Call before start() */
	void setTexts(const Texts &texts);
	void setActionHandler(ActionFn fn);
	void setPreviewHandler(PreviewFn fn);
	/* Folder with index.html, app.js, app.css */
	void setStaticDir(const std::string &dir);

	/* The computer's addresses the page may be opened at (Host check).
	 * May be called while running */
	void setAllowedHosts(const std::vector<std::string> &ips);

	/* Binds 0.0.0.0 on the first free port of [first_port, last_port] and
	 * starts serving. Returns the port, or -1 when none could be bound */
	int start(int first_port, int last_port);
	void stop();
	bool running() const { return m_running; }
	bool stopping() const { return m_stopping; }
	int port() const { return m_port; }

	/* The state as a JSON object text ("{...}" without "rev"). When it
	 * differs from the last one the revision goes up and long polls are
	 * answered. Any thread */
	void publishState(const std::string &json);
	uint64_t revision() const;

	PhonePairing &pairing() { return m_pairing; }

	/* steady_clock milliseconds of the last pairing or action */
	int64_t lastActivityMs() const { return m_lastActivity; }
	static int64_t nowMs();

	/* Parses the session token out of a Cookie header (public for tests) */
	static std::string tokenFromCookie(const std::string &cookie);

private:
	void setupRoutes();
	bool hostAllowed(const httplib::Request &req) const;
	bool originAllowed(const httplib::Request &req) const;
	bool authorised(const httplib::Request &req);
	void serveStatic(const std::string &name, httplib::Response &res) const;
	void sendJson(httplib::Response &res, int status, const std::string &json) const;
	void sendError(httplib::Response &res, int status, const char *code, const std::string &message) const;
	std::string cookieFor(const std::string &token) const;
	void handlePair(const httplib::Request &req, httplib::Response &res);
	void handleState(const httplib::Request &req, httplib::Response &res);
	void handleAction(const httplib::Request &req, httplib::Response &res);
	void handlePreview(const httplib::Request &req, httplib::Response &res);
	void touch() { m_lastActivity = nowMs(); }

	PhonePairing m_pairing;
	std::unique_ptr<httplib::Server> m_server;
	std::thread m_thread;
	std::atomic<bool> m_running{false};
	std::atomic<bool> m_stopping{false};
	std::atomic<int> m_port{-1};
	std::atomic<int64_t> m_lastActivity{0};

	Texts m_texts;
	ActionFn m_action;
	PreviewFn m_preview;
	std::string m_staticDir;

	mutable std::mutex m_hostLock;
	std::set<std::string> m_hosts; /* "ip:port" */

	mutable std::mutex m_stateLock;
	std::condition_variable m_stateCv;
	std::string m_state = "{}";
	uint64_t m_rev = 1;
	std::map<std::string, uint64_t> m_pollGen; /* session token -> newest long poll */
};
