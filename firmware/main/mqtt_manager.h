#pragma once

// MQTT on the native esp-mqtt client (own task, automatic reconnect).
//
// Topics (base = configured topic, default "vesemir/<mac>"):
//   base/set/power       ON | OFF | 1 | 0
//   base/set/color       R,G,B
//   base/set/brightness  0-255
//   base/set/mode        STATIC | FIRE | SLOW_FIRE | RAINBOW | ROLLING_YELLOW | RANDOM_GREEN
//   base/get/state       (any payload) -> republish state
//   base/state/...       power, color, brightness, mode, json (retained)
//   base/availability    online | offline (LWT, retained)
// Home Assistant discovery (JSON schema): homeassistant/light/<device_id>_rgb/config
// Older configs (homeassistant/light/<device_id>/config and the Arduino
// firmware's id) are cleared on every connect.

namespace mqtt_manager {

void start();    // registers the LED listener and connects if a server is configured
void restart();  // re-read configuration (after /savemqtt) - no reboot needed
bool connected();

}  // namespace mqtt_manager
