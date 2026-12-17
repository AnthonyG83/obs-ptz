/* Phone page - pairing codes, session tokens and rate limits
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Pure C++ (no Qt, no OBS) so tests/phone/test_pairing.cpp can run it.
 * Thread-safe: every public method takes the internal lock, so the HTTP
 * threads and the UI thread can call it at the same time.
 *
 * - code(): one-time pairing code for the QR URL, 128 random bits in
 *   base64url (22 characters, no padding).
 * - pin(): one-time 6-digit PIN for typing the address by hand.
 * Both are spent by the first successful pairing (either of them); a new
 * code and PIN are made straight away for the next phone. newCode() makes
 * new ones on demand (and lifts the global lockout).
 * - A successful pairing returns a session token (256 random bits,
 *   base64url, 43 characters) valid for tokenLifetime (12 h, not extended
 *   by use). At most maxPhones (3) valid tokens; then pairing answers Full
 *   until forgetAll() or a token expires.
 * - Rate limits: at most perIpPerMinute (5) attempts per address in any
 *   60 s window (successful ones count too); after globalFailLimit (20)
 *   wrong attempts in all, every attempt answers Locked until newCode().
 * - Comparisons of secrets are constant-time.
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>

struct PhonePairingLimits {
	int maxPhones = 3;
	std::chrono::seconds tokenLifetime{12 * 60 * 60};
	int perIpPerMinute = 5;
	int globalFailLimit = 20;
};

class PhonePairing {
public:
	using Clock = std::chrono::steady_clock;
	/* Fills `size` bytes with cryptographically secure random bytes */
	using RandomFn = std::function<void(uint8_t *data, size_t size)>;
	using NowFn = std::function<Clock::time_point()>;

	using Limits = PhonePairingLimits;

	enum class Result { Ok, Wrong, Locked, Full };

	/* rng must be a secure source (QRandomGenerator::system() in the
	 * plugin). now defaults to Clock::now (tests pass a fake clock) */
	explicit PhonePairing(RandomFn rng, NowFn now = nullptr, Limits limits = Limits());

	/* New code and PIN; lifts the global lockout. Tokens are kept */
	void newCode();
	std::string code() const;
	std::string pin() const;

	/* `ip` is the peer address (rate limit key). On Ok *token is set */
	Result pairWithCode(const std::string &ip, const std::string &code, std::string *token);
	Result pairWithPin(const std::string &ip, const std::string &pin, std::string *token);

	/* A valid, unexpired token */
	bool checkToken(const std::string &token);
	int phoneCount();
	void forgetAll();
	bool lockedOut() const;

	/* Called (outside the lock) after a pairing, newCode() or forgetAll():
	 * the code, the PIN or the phone count changed. May be called on any
	 * thread */
	void setOnChanged(std::function<void()> fn);

	/* Helpers, public for the tests */
	static std::string base64url(const uint8_t *data, size_t size);
	static bool constantTimeEquals(const std::string &a, const std::string &b);

private:
	Result pair(const std::string &ip, bool with_pin, const std::string &secret, std::string *token);
	void makeCodeLocked();
	void pruneLocked(Clock::time_point now);
	std::string randomToken(size_t bytes);
	Clock::time_point now() const;

	mutable std::mutex m_lock;
	RandomFn m_rng;
	NowFn m_now;
	Limits m_limits;
	std::string m_code;
	std::string m_pin;
	int m_failures = 0;
	std::map<std::string, Clock::time_point> m_tokens; /* token -> expiry */
	std::map<std::string, std::deque<Clock::time_point>> m_attempts;
	std::function<void()> m_onChanged;
};
