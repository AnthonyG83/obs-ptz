/* Tests for the phone page pairing (src/phone/phone-pairing.*): codes,
 * PINs, tokens, expiry, phone limit and rate limits. Pure C++.
 *
 * SPDX-License-Identifier: GPLv2
 */
#include "phone/phone-pairing.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <string>

static int failures = 0;

#define CHECK(cond)                                                                \
	do {                                                                       \
		if (!(cond)) {                                                     \
			std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
			failures++;                                                \
		}                                                                  \
	} while (0)

using Clock = PhonePairing::Clock;
using Result = PhonePairing::Result;

struct Fake {
	Clock::time_point t = Clock::time_point(std::chrono::hours(1000));
	std::mt19937_64 gen{12345};
};

static PhonePairing make(Fake &f)
{
	return PhonePairing(
		[&f](uint8_t *d, size_t n) {
			for (size_t i = 0; i < n; i++)
				d[i] = (uint8_t)(f.gen() & 0xff);
		},
		[&f]() { return f.t; });
}

static bool valid_b64url(const std::string &s)
{
	for (char c : s)
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
		      c == '_'))
			return false;
	return true;
}

static void test_helpers()
{
	const uint8_t a[] = {0xfb, 0xff, 0xfe};
	CHECK(PhonePairing::base64url(a, 3) == "-__-");
	const uint8_t b[] = {'f', 'o'};
	CHECK(PhonePairing::base64url(b, 2) == "Zm8");
	CHECK(PhonePairing::base64url(b, 1) == "Zg");
	CHECK(PhonePairing::constantTimeEquals("abc", "abc"));
	CHECK(!PhonePairing::constantTimeEquals("abc", "abd"));
	CHECK(!PhonePairing::constantTimeEquals("abc", "abcd"));
}

static void test_code_and_pin()
{
	Fake f;
	PhonePairing p = make(f);
	std::string code = p.code(), pin = p.pin();
	CHECK(code.size() == 22);
	CHECK(valid_b64url(code));
	CHECK(pin.size() == 6);
	for (char c : pin)
		CHECK(c >= '0' && c <= '9');

	std::string token;
	CHECK(p.pairWithCode("10.0.0.2", "wrong-code-wrong-code1", &token) == Result::Wrong);
	CHECK(token.empty());
	CHECK(p.pairWithCode("10.0.0.2", code, &token) == Result::Ok);
	CHECK(token.size() == 43);
	CHECK(valid_b64url(token));
	CHECK(p.checkToken(token));
	CHECK(!p.checkToken(token + "x"));
	CHECK(!p.checkToken(""));
	CHECK(p.phoneCount() == 1);
	/* Spent: code and PIN changed */
	CHECK(p.code() != code);
	CHECK(p.pairWithCode("10.0.0.3", code, &token) == Result::Wrong);

	/* PIN pairs a second phone, then is spent too */
	std::string pin2 = p.pin(), token2;
	CHECK(p.pairWithPin("10.0.0.3", pin2, &token2) == Result::Ok);
	CHECK(token2 != token);
	CHECK(p.phoneCount() == 2);
	CHECK(p.pairWithPin("10.0.0.4", pin2, &token2) == Result::Wrong || p.pin() == pin2);
	CHECK(p.pairWithPin("10.0.0.4", "", &token2) == Result::Wrong);
}

static void test_expiry_and_forget()
{
	Fake f;
	PhonePairing p = make(f);
	std::string token;
	CHECK(p.pairWithCode("ip", p.code(), &token) == Result::Ok);
	f.t += std::chrono::hours(11);
	CHECK(p.checkToken(token));
	f.t += std::chrono::hours(1) + std::chrono::seconds(1);
	CHECK(!p.checkToken(token));
	CHECK(p.phoneCount() == 0);

	CHECK(p.pairWithCode("ip", p.code(), &token) == Result::Ok);
	int changed = 0;
	p.setOnChanged([&changed]() { changed++; });
	p.forgetAll();
	CHECK(changed == 1);
	CHECK(!p.checkToken(token));
	CHECK(p.phoneCount() == 0);
}

static void test_max_phones()
{
	Fake f;
	PhonePairing p = make(f);
	std::set<std::string> tokens;
	for (int i = 0; i < 3; i++) {
		std::string t;
		CHECK(p.pairWithCode("ip" + std::to_string(i), p.code(), &t) == Result::Ok);
		tokens.insert(t);
	}
	CHECK(tokens.size() == 3);
	std::string t;
	std::string code = p.code();
	CHECK(p.pairWithCode("ip9", code, &t) == Result::Full);
	/* Full does not spend the code */
	CHECK(p.code() == code);
	p.forgetAll();
	CHECK(p.pairWithCode("ip9", code, &t) == Result::Ok);
}

static void test_rate_limits()
{
	Fake f;
	PhonePairing p = make(f);
	std::string t;
	/* 5 attempts a minute per address */
	for (int i = 0; i < 5; i++)
		CHECK(p.pairWithPin("1.1.1.1", "000000x", &t) == Result::Wrong);
	CHECK(p.pairWithCode("1.1.1.1", p.code(), &t) == Result::Locked);
	/* Another address is not limited */
	CHECK(p.pairWithPin("1.1.1.2", "000000x", &t) == Result::Wrong);
	/* A minute later the address may try again */
	f.t += std::chrono::seconds(61);
	CHECK(p.pairWithPin("1.1.1.1", "000000x", &t) == Result::Wrong);

	/* 20 wrong tries in all lock everyone out, even with the right code */
	for (int i = 0; i < 13; i++)
		CHECK(p.pairWithPin("2.2.2." + std::to_string(i), "000000x", &t) == Result::Wrong);
	CHECK(p.lockedOut());
	CHECK(p.pairWithCode("3.3.3.3", p.code(), &t) == Result::Locked);
	f.t += std::chrono::hours(2);
	CHECK(p.pairWithCode("3.3.3.3", p.code(), &t) == Result::Locked);
	/* A new code on the computer lifts the lockout */
	p.newCode();
	CHECK(!p.lockedOut());
	CHECK(p.pairWithCode("3.3.3.3", p.code(), &t) == Result::Ok);
}

static void test_pin_spread()
{
	Fake f;
	PhonePairing p = make(f);
	std::set<std::string> pins;
	for (int i = 0; i < 200; i++) {
		p.newCode();
		pins.insert(p.pin());
		CHECK(p.pin().size() == 6);
	}
	CHECK(pins.size() > 190);
}

int main()
{
	test_helpers();
	test_code_and_pin();
	test_expiry_and_forget();
	test_max_phones();
	test_rate_limits();
	test_pin_spread();
	if (failures) {
		std::fprintf(stderr, "%d check(s) failed\n", failures);
		return EXIT_FAILURE;
	}
	std::printf("phone pairing tests passed\n");
	return EXIT_SUCCESS;
}
