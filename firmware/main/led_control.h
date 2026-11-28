#pragma once

// LED task: the only task that touches the WS2812 strip. Everybody else
// changes app_state (which wakes this task) or sends a blink request.

#include <cstdint>

namespace led_control {

void start();  // creates the LED task (call after app_state::init())

// Status blink (e.g. green = WiFi connected). Runs inside the LED task, the
// current effect resumes afterwards.
void blink(uint8_t r, uint8_t g, uint8_t b, uint8_t times);

// Blink, store pending state and restart the chip. Used after saving
// WiFi/settings and after a successful OTA, so the HTTP response gets out first.
void blink_and_restart(uint8_t r, uint8_t g, uint8_t b, uint8_t times);

uint8_t scale(uint8_t c, uint8_t brightness);

}  // namespace led_control
