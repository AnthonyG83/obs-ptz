/* Pan Tilt Zoom Controls - PTZDevice additions for automatic framing
 *
 * SPDX-License-Identifier: GPLv2
 *
 * The black-window hold used by FramingController (src/framing/): after a
 * preset recall of a live camera with fade to black, the picture may stay
 * black for up to the framing budget while the shot is lined up. See
 * ptz-device.hpp ("Automatic framing") for the contract.
 */
#include "ptz-device.hpp"

/* Must match ptzframe::FramingController::kSafetyMarginMs */
static constexpr int framing_safety_margin_ms = 500;

bool PTZDevice::beginFramingHold(int preset_id)
{
	if (!framing_hold_hook || !fadedToBlack() || calib_leased)
		return false;
	/* Set first: the hook may (wrongly) release synchronously */
	framing_hold = true;
	int budget_ms = framing_hold_hook(preset_id);
	if (budget_ms <= 0) {
		framing_hold = false;
		return false;
	}
	if (!framing_hold)
		return true; /* already released and faded in */
	fade_safety_timer.start(budget_ms + framing_safety_margin_ms);
	ptz_info("holding the picture black for up to %d ms to line up preset %d", budget_ms, preset_id);
	return true;
}

void PTZDevice::endFramingHold()
{
	if (!framing_hold)
		return;
	framing_hold = false;
	emit framingHoldEnded();
}

void PTZDevice::releaseFramingHold()
{
	if (!framing_hold)
		return;
	/* fadeIn() stops the safety timer and calls endFramingHold() */
	fadeIn();
}
