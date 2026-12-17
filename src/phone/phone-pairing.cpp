/* Phone page - pairing codes, session tokens and rate limits
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See phone-pairing.hpp.
 */
#include "phone-pairing.hpp"

#include <utility>
#include <vector>

PhonePairing::PhonePairing(RandomFn rng, NowFn now, Limits limits)
	: m_rng(std::move(rng)),
	  m_now(std::move(now)),
	  m_limits(limits)
{
	std::lock_guard<std::mutex> lock(m_lock);
	makeCodeLocked();
}

PhonePairing::Clock::time_point PhonePairing::now() const
{
	return m_now ? m_now() : Clock::now();
}

std::string PhonePairing::base64url(const uint8_t *data, size_t size)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string out;
	out.reserve((size * 4 + 2) / 3);
	size_t i = 0;
	for (; i + 2 < size; i += 3) {
		uint32_t v = (uint32_t)data[i] << 16 | (uint32_t)data[i + 1] << 8 | data[i + 2];
		out += alphabet[(v >> 18) & 63];
		out += alphabet[(v >> 12) & 63];
		out += alphabet[(v >> 6) & 63];
		out += alphabet[v & 63];
	}
	if (size - i == 1) {
		uint32_t v = (uint32_t)data[i] << 16;
		out += alphabet[(v >> 18) & 63];
		out += alphabet[(v >> 12) & 63];
	} else if (size - i == 2) {
		uint32_t v = (uint32_t)data[i] << 16 | (uint32_t)data[i + 1] << 8;
		out += alphabet[(v >> 18) & 63];
		out += alphabet[(v >> 12) & 63];
		out += alphabet[(v >> 6) & 63];
	}
	return out;
}

bool PhonePairing::constantTimeEquals(const std::string &a, const std::string &b)
{
	/* The length of a code/PIN/token is public; only the content is secret */
	if (a.size() != b.size())
		return false;
	unsigned char diff = 0;
	for (size_t i = 0; i < a.size(); i++)
		diff |= (unsigned char)(a[i] ^ b[i]);
	return diff == 0;
}

std::string PhonePairing::randomToken(size_t bytes)
{
	std::vector<uint8_t> buf(bytes);
	m_rng(buf.data(), buf.size());
	return base64url(buf.data(), buf.size());
}

void PhonePairing::makeCodeLocked()
{
	m_code = randomToken(16);
	/* Uniform 000000..999999: reject values past the last whole million */
	uint32_t v = 0;
	const uint32_t limit = 4294000000u; /* 4294 * 10^6 <= 2^32 */
	do {
		uint8_t b[4];
		m_rng(b, sizeof(b));
		v = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
	} while (v >= limit);
	v %= 1000000u;
	std::string pin = std::to_string(v);
	m_pin = std::string(6 - pin.size(), '0') + pin;
}

void PhonePairing::newCode()
{
	std::function<void()> cb;
	{
		std::lock_guard<std::mutex> lock(m_lock);
		makeCodeLocked();
		m_failures = 0;
		m_attempts.clear();
		cb = m_onChanged;
	}
	if (cb)
		cb();
}

std::string PhonePairing::code() const
{
	std::lock_guard<std::mutex> lock(m_lock);
	return m_code;
}

std::string PhonePairing::pin() const
{
	std::lock_guard<std::mutex> lock(m_lock);
	return m_pin;
}

void PhonePairing::pruneLocked(Clock::time_point t)
{
	for (auto it = m_tokens.begin(); it != m_tokens.end();) {
		if (it->second <= t)
			it = m_tokens.erase(it);
		else
			++it;
	}
	for (auto it = m_attempts.begin(); it != m_attempts.end();) {
		auto &q = it->second;
		while (!q.empty() && t - q.front() >= std::chrono::seconds(60))
			q.pop_front();
		if (q.empty())
			it = m_attempts.erase(it);
		else
			++it;
	}
}

PhonePairing::Result PhonePairing::pair(const std::string &ip, bool with_pin, const std::string &secret,
					std::string *token)
{
	std::function<void()> cb;
	Result result;
	{
		std::lock_guard<std::mutex> lock(m_lock);
		const Clock::time_point t = now();
		pruneLocked(t);
		if (m_failures >= m_limits.globalFailLimit)
			return Result::Locked;
		auto &q = m_attempts[ip];
		if ((int)q.size() >= m_limits.perIpPerMinute)
			return Result::Locked;
		q.push_back(t);
		if ((int)m_tokens.size() >= m_limits.maxPhones)
			return Result::Full;
		const std::string &expected = with_pin ? m_pin : m_code;
		if (secret.empty() || !constantTimeEquals(secret, expected)) {
			m_failures++;
			return Result::Wrong;
		}
		std::string tok = randomToken(32);
		m_tokens[tok] = t + m_limits.tokenLifetime;
		if (token)
			*token = tok;
		/* Spent: the next phone gets a new code and PIN */
		makeCodeLocked();
		result = Result::Ok;
		cb = m_onChanged;
	}
	if (cb)
		cb();
	return result;
}

PhonePairing::Result PhonePairing::pairWithCode(const std::string &ip, const std::string &code, std::string *token)
{
	return pair(ip, false, code, token);
}

PhonePairing::Result PhonePairing::pairWithPin(const std::string &ip, const std::string &pin, std::string *token)
{
	return pair(ip, true, pin, token);
}

bool PhonePairing::checkToken(const std::string &token)
{
	if (token.empty())
		return false;
	std::lock_guard<std::mutex> lock(m_lock);
	const Clock::time_point t = now();
	bool ok = false;
	/* Compare against every token so the time does not depend on which */
	for (const auto &kv : m_tokens)
		if (kv.second > t && constantTimeEquals(kv.first, token))
			ok = true;
	return ok;
}

int PhonePairing::phoneCount()
{
	std::lock_guard<std::mutex> lock(m_lock);
	pruneLocked(now());
	return (int)m_tokens.size();
}

void PhonePairing::forgetAll()
{
	std::function<void()> cb;
	{
		std::lock_guard<std::mutex> lock(m_lock);
		m_tokens.clear();
		cb = m_onChanged;
	}
	if (cb)
		cb();
}

bool PhonePairing::lockedOut() const
{
	std::lock_guard<std::mutex> lock(m_lock);
	return m_failures >= m_limits.globalFailLimit;
}

void PhonePairing::setOnChanged(std::function<void()> fn)
{
	std::lock_guard<std::mutex> lock(m_lock);
	m_onChanged = std::move(fn);
}
