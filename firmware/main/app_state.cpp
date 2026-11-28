#include "app_state.h"

#include <array>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "sdkconfig.h"
#include "storage.h"
#include "util.h"

static const char* TAG = "state";

// ---------------------------------------------------------------------------
// LED modes

namespace {

struct ModeInfo {
  LedMode mode;
  const char* name;
  const char* label;
};

constexpr std::array<ModeInfo, kLedModeCount> kModes = {{
    {LedMode::Static, "STATIC", "Static"},
    {LedMode::Fire, "FIRE", "Fire"},
    {LedMode::SlowFire, "SLOW_FIRE", "Slow Fire"},
    {LedMode::Rainbow, "RAINBOW", "Rainbow"},
    {LedMode::RollingYellow, "ROLLING_YELLOW", "Rolling Yellow"},
    {LedMode::RandomGreen, "RANDOM_GREEN", "Random Green"},
}};

}  // namespace

const char* led_mode_name(LedMode mode) {
  for (const auto& m : kModes) {
    if (m.mode == mode) return m.name;
  }
  return "STATIC";
}

const char* led_mode_label(LedMode mode) {
  for (const auto& m : kModes) {
    if (m.mode == mode) return m.label;
  }
  return "Static";
}

bool led_mode_try_parse(const std::string& text, LedMode* out) {
  std::string t = util::trim(text);
  for (const auto& m : kModes) {
    if (util::iequals(t, m.name) || util::iequals(t, m.label)) {
      *out = m.mode;
      return true;
    }
  }
  return false;
}

LedMode led_mode_from_string(const std::string& text) {
  LedMode mode = LedMode::Static;
  led_mode_try_parse(text, &mode);
  return mode;
}

// ---------------------------------------------------------------------------
// State

namespace {

SemaphoreHandle_t s_mutex = nullptr;
TimerHandle_t s_save_timer = nullptr;

LedState s_led;
bool s_led_dirty = false;
DeviceConfig s_cfg;
std::string s_factory_mac;

std::array<LedListener, 4> s_listeners{};
size_t s_listener_count = 0;

class Lock {
 public:
  Lock() { xSemaphoreTake(s_mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(s_mutex); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

void save_led_if_dirty() {
  LedState copy;
  {
    Lock lock;
    if (!s_led_dirty) return;
    s_led_dirty = false;
    copy = s_led;
  }
  storage::save_led(copy);
}

void save_timer_cb(TimerHandle_t) { save_led_if_dirty(); }

// The Arduino firmware built the "factory" MAC from ESP.getEfuseMac() with the
// byte order reversed. Such a value may have been stored as "custom" MAC and
// as default names - recognise it so we can fall back to the real MAC.
std::string reversed_factory_mac() {
  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);
  uint8_t rev[6] = {mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]};
  return util::mac_to_string(rev);
}

void apply_identity_defaults(DeviceConfig& c) {
  c.custom_mac = util::normalize_mac(c.custom_mac);
  if (c.custom_mac == s_factory_mac) c.custom_mac.clear();

  const std::string mac = c.custom_mac.empty() ? s_factory_mac : c.custom_mac;

  c.device_name = util::trim(c.device_name);
  c.mqtt_device_name = util::trim(c.mqtt_device_name);
  c.ha_device_name = util::trim(c.ha_device_name);

  if (c.device_name.empty()) c.device_name = mac;
  if (c.mqtt_device_name.empty()) c.mqtt_device_name = c.device_name;
  if (c.ha_device_name.empty()) c.ha_device_name = c.device_name;
}

}  // namespace

namespace app_state {

void init() {
  s_mutex = xSemaphoreCreateMutex();
  configASSERT(s_mutex);

  uint8_t mac[6];
  ESP_ERROR_CHECK(esp_efuse_mac_get_default(mac));
  s_factory_mac = util::mac_to_string(mac);

  storage::load_led(s_led);
  storage::load_config(s_cfg);

  // Migration of values written by the Arduino firmware (reversed MAC bug)
  const std::string legacy = reversed_factory_mac();
  if (util::normalize_mac(s_cfg.custom_mac) == legacy) {
    ESP_LOGW(TAG, "Ignoring stored MAC %s (byte-reversed factory MAC from old firmware)", legacy.c_str());
    s_cfg.custom_mac.clear();
  }
  if (s_cfg.device_name == legacy) s_cfg.device_name.clear();
  if (s_cfg.mqtt_device_name == legacy) s_cfg.mqtt_device_name.clear();
  if (s_cfg.ha_device_name == legacy) s_cfg.ha_device_name.clear();

  // Built-in default network (menuconfig) when nothing was saved from the UI.
  // It is not written to NVS, so a network saved in the UI always wins.
  if (s_cfg.wifi_ssid.empty() && std::string(CONFIG_VESEMIR_DEFAULT_WIFI_SSID).size() > 0) {
    s_cfg.wifi_ssid = CONFIG_VESEMIR_DEFAULT_WIFI_SSID;
    s_cfg.wifi_pass = CONFIG_VESEMIR_DEFAULT_WIFI_PASSWORD;
    ESP_LOGI(TAG, "No saved WiFi, using built-in default '%s'", s_cfg.wifi_ssid.c_str());
  }

  apply_identity_defaults(s_cfg);
  s_cfg.mqtt_topic = util::trim(s_cfg.mqtt_topic);
  if (s_cfg.mqtt_topic.empty()) s_cfg.mqtt_topic = default_topic();

  if (CONFIG_VESEMIR_LED_SAVE_DELAY_MS > 0) {
    s_save_timer = xTimerCreate("ledSave", pdMS_TO_TICKS(CONFIG_VESEMIR_LED_SAVE_DELAY_MS),
                                pdFALSE, nullptr, save_timer_cb);
    configASSERT(s_save_timer);
  }

  ESP_LOGI(TAG, "Factory MAC %s, device '%s'", s_factory_mac.c_str(), s_cfg.device_name.c_str());
}

LedState led() {
  Lock lock;
  return s_led;
}

void update_led(const std::function<void(LedState&)>& fn, ChangeSource source) {
  LedState after;
  bool changed = false;
  {
    Lock lock;
    LedState before = s_led;
    fn(s_led);
    after = s_led;
    changed = before != after;
    if (changed) s_led_dirty = true;
  }

  if (!changed) {
    // Still notify, so that e.g. a "get state" request or a UI refresh sees
    // the current state, but there is nothing to store.
    for (size_t i = 0; i < s_listener_count; i++) s_listeners[i](after, source);
    return;
  }

  // Debounced write: dragging a slider in Home Assistant can send dozens of
  // updates per second - writing each one to flash would wear it out.
  if (s_save_timer) {
    xTimerReset(s_save_timer, pdMS_TO_TICKS(50));
  } else {
    save_led_if_dirty();
  }

  for (size_t i = 0; i < s_listener_count; i++) s_listeners[i](after, source);
}

void add_led_listener(LedListener listener) {
  configASSERT(s_listener_count < s_listeners.size());
  s_listeners[s_listener_count++] = listener;
}

void flush_led() {
  if (s_save_timer) xTimerStop(s_save_timer, pdMS_TO_TICKS(50));
  save_led_if_dirty();
}

DeviceConfig config() {
  Lock lock;
  return s_cfg;
}

void set_wifi(const std::string& ssid, const std::string& pass) {
  {
    Lock lock;
    s_cfg.wifi_ssid = ssid;
    s_cfg.wifi_pass = pass;
  }
  storage::save_wifi(ssid, pass);
}

void set_mqtt(const std::string& server, uint16_t port, const std::string& topic,
              const std::string& user, const std::string& pass) {
  DeviceConfig copy;
  {
    Lock lock;
    s_cfg.mqtt_server = util::trim(server);
    s_cfg.mqtt_port = port ? port : 1883;
    s_cfg.mqtt_topic = util::trim(topic);
    s_cfg.mqtt_user = util::trim(user);
    s_cfg.mqtt_pass = pass;
    while (!s_cfg.mqtt_topic.empty() && s_cfg.mqtt_topic.back() == '/') s_cfg.mqtt_topic.pop_back();
    if (s_cfg.mqtt_topic.empty()) {
      const std::string mac = s_cfg.custom_mac.empty() ? s_factory_mac : s_cfg.custom_mac;
      s_cfg.mqtt_topic = "vesemir/" + util::sanitized_id(mac);
    }
    copy = s_cfg;
  }
  storage::save_mqtt(copy);
}

void set_identity(const std::string& device_name, const std::string& mqtt_device_name,
                  const std::string& ha_device_name, const std::string& custom_mac) {
  DeviceConfig copy;
  {
    Lock lock;
    s_cfg.device_name = device_name;
    s_cfg.mqtt_device_name = mqtt_device_name;
    s_cfg.ha_device_name = ha_device_name;
    s_cfg.custom_mac = custom_mac;
    apply_identity_defaults(s_cfg);
    copy = s_cfg;
  }
  storage::save_identity(copy);
}

std::string factory_mac() { return s_factory_mac; }

std::string effective_mac() {
  Lock lock;
  return s_cfg.custom_mac.empty() ? s_factory_mac : s_cfg.custom_mac;
}

std::string default_topic() {
  std::string mac;
  {
    // init() calls this before s_mutex users exist; the lock is cheap anyway
    Lock lock;
    mac = s_cfg.custom_mac.empty() ? s_factory_mac : s_cfg.custom_mac;
  }
  return "vesemir/" + util::sanitized_id(mac);
}

std::string device_id() { return "vesemir_" + util::sanitized_id(effective_mac()); }

std::string legacy_device_id() {
  const std::string legacy = "vesemir_" + util::sanitized_id(reversed_factory_mac());
  return legacy == device_id() ? "" : legacy;
}

}  // namespace app_state
