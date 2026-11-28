#pragma once

// Central, thread-safe application state.
//
// The Arduino version kept everything in plain globals that were written from
// the async web task, the MQTT task, loop() and the effect/blink tasks at the
// same time (data races on String objects -> heap corruption). Here every
// access goes through a FreeRTOS mutex and callers only ever get copies.

#include <cstdint>
#include <functional>
#include <string>

enum class LedMode : uint8_t {
  Static = 0,
  Fire,
  SlowFire,
  Rainbow,
  RollingYellow,
  RandomGreen,
};
constexpr int kLedModeCount = 6;

const char* led_mode_name(LedMode mode);   // "STATIC", "FIRE", ...
const char* led_mode_label(LedMode mode);  // "Static", "Fire", ...
bool led_mode_try_parse(const std::string& text, LedMode* out);
LedMode led_mode_from_string(const std::string& text);  // unknown -> Static

struct LedState {
  uint8_t r = 255;
  uint8_t g = 120;
  uint8_t b = 20;
  uint8_t brightness = 64;
  bool enabled = true;
  LedMode mode = LedMode::Static;

  bool operator==(const LedState& o) const {
    return r == o.r && g == o.g && b == o.b && brightness == o.brightness &&
           enabled == o.enabled && mode == o.mode;
  }
  bool operator!=(const LedState& o) const { return !(*this == o); }
};

struct DeviceConfig {
  std::string wifi_ssid;
  std::string wifi_pass;

  std::string mqtt_server;
  uint16_t mqtt_port = 1883;
  std::string mqtt_topic;
  std::string mqtt_user;
  std::string mqtt_pass;

  std::string device_name;
  std::string mqtt_device_name;
  std::string ha_device_name;
  std::string custom_mac;  // normalized, "" = use factory MAC
};

enum class ChangeSource { Boot, Web, Mqtt, Console };

using LedListener = void (*)(const LedState& state, ChangeSource source);

namespace app_state {

// Creates the mutex and loads LED state + configuration from NVS.
void init();

LedState led();

// Runs `fn` on the LED state under the lock. If the state changed, it is
// scheduled for a (debounced) NVS write and all listeners are notified
// outside the lock.
void update_led(const std::function<void(LedState&)>& fn, ChangeSource source);

// Register before tasks start (not thread-safe by design, max 4).
void add_led_listener(LedListener listener);

// Writes a pending LED state to NVS immediately (call before restart).
void flush_led();

DeviceConfig config();
void set_wifi(const std::string& ssid, const std::string& pass);
void set_mqtt(const std::string& server, uint16_t port, const std::string& topic,
              const std::string& user, const std::string& pass);
void set_identity(const std::string& device_name, const std::string& mqtt_device_name,
                  const std::string& ha_device_name, const std::string& custom_mac);

std::string factory_mac();    // real STA MAC from eFuse, "AA:BB:..."
std::string effective_mac();  // custom MAC if set, otherwise factory MAC
std::string default_topic();  // "vesemir/<mac>"
std::string device_id();      // "vesemir_<mac>"
// Device id the old Arduino firmware used (byte-reversed MAC), "" if same as device_id()
std::string legacy_device_id();

}  // namespace app_state
