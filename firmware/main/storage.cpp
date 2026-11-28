#include "storage.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char* TAG = "storage";

namespace {

class NvsHandle {
 public:
  NvsHandle(const char* ns, nvs_open_mode_t mode) {
    err_ = nvs_open(ns, mode, &handle_);
    if (err_ != ESP_OK && err_ != ESP_ERR_NVS_NOT_FOUND) {
      ESP_LOGW(TAG, "nvs_open(%s) failed: %s", ns, esp_err_to_name(err_));
    }
  }
  ~NvsHandle() {
    if (ok()) nvs_close(handle_);
  }
  NvsHandle(const NvsHandle&) = delete;
  NvsHandle& operator=(const NvsHandle&) = delete;

  bool ok() const { return err_ == ESP_OK; }

  uint8_t get_u8(const char* key, uint8_t def) const {
    uint8_t v = def;
    if (ok() && nvs_get_u8(handle_, key, &v) != ESP_OK) v = def;
    return v;
  }
  uint16_t get_u16(const char* key, uint16_t def) const {
    uint16_t v = def;
    if (ok() && nvs_get_u16(handle_, key, &v) != ESP_OK) v = def;
    return v;
  }
  bool has(const char* key) const {
    size_t len = 0;
    return ok() && nvs_get_str(handle_, key, nullptr, &len) == ESP_OK;
  }
  std::string get_str(const char* key, const std::string& def) const {
    size_t len = 0;
    if (!ok() || nvs_get_str(handle_, key, nullptr, &len) != ESP_OK || len == 0) return def;
    std::string v(len, '\0');
    if (nvs_get_str(handle_, key, v.data(), &len) != ESP_OK) return def;
    v.resize(len - 1);  // drop terminating NUL
    return v;
  }

  void set_u8(const char* key, uint8_t v) { check(nvs_set_u8(handle_, key, v), key); }
  void set_u16(const char* key, uint16_t v) { check(nvs_set_u16(handle_, key, v), key); }
  void set_str(const char* key, const std::string& v) { check(nvs_set_str(handle_, key, v.c_str()), key); }
  void erase(const char* key) { nvs_erase_key(handle_, key); }
  void commit() { check(nvs_commit(handle_), "commit"); }

 private:
  void check(esp_err_t err, const char* what) {
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS write %s failed: %s", what, esp_err_to_name(err));
  }

  nvs_handle_t handle_ = 0;
  esp_err_t err_ = ESP_FAIL;
};

}  // namespace

namespace storage {

void init() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_LOGW(TAG, "NVS partition unusable (%s), erasing", esp_err_to_name(err));
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

void load_led(LedState& out) {
  NvsHandle h("lamp", NVS_READONLY);
  out.r = h.get_u8("r", 255);
  out.g = h.get_u8("g", 120);
  out.b = h.get_u8("b", 20);
  out.brightness = h.get_u8("br", 64);
  out.enabled = h.get_u8("en", 1) != 0;

  std::string mode = h.get_str("mode", "");
  if (mode.empty()) {
    // Legacy key from older firmware versions
    out.mode = h.get_u8("fire", 0) ? LedMode::Fire : LedMode::Static;
  } else {
    out.mode = led_mode_from_string(mode);
  }
}

void save_led(const LedState& s) {
  NvsHandle h("lamp", NVS_READWRITE);
  if (!h.ok()) return;
  h.set_u8("r", s.r);
  h.set_u8("g", s.g);
  h.set_u8("b", s.b);
  h.set_u8("br", s.brightness);
  h.set_u8("en", s.enabled ? 1 : 0);
  h.set_str("mode", led_mode_name(s.mode));
  h.set_u8("fire", s.mode == LedMode::Fire ? 1 : 0);
  h.commit();
  ESP_LOGI(TAG, "LED state saved");
}

void load_config(DeviceConfig& out) {
  {
    NvsHandle h("wifi", NVS_READONLY);
    out.wifi_ssid = h.get_str("ssid", "");
    out.wifi_pass = h.get_str("pass", "");
  }
  {
    NvsHandle h("mqtt", NVS_READONLY);
    out.mqtt_server = h.get_str("server", "");
    out.mqtt_port = h.get_u16("port", 1883);
    out.mqtt_topic = h.get_str("topic", "");
    out.mqtt_user = h.get_str("user", "");
    out.mqtt_pass = h.get_str("pass", "");
  }
  {
    NvsHandle h("settings", NVS_READONLY);
    out.custom_mac = h.get_str("mac", "");
    out.device_name = h.get_str("devName", "");
    out.mqtt_device_name = h.get_str("mqttName", "");
    out.ha_device_name = h.get_str("haName", "");
  }
}

void save_wifi(const std::string& ssid, const std::string& pass) {
  NvsHandle h("wifi", NVS_READWRITE);
  if (!h.ok()) return;
  h.set_str("ssid", ssid);
  h.set_str("pass", pass);
  h.commit();
}

void save_mqtt(const DeviceConfig& c) {
  NvsHandle h("mqtt", NVS_READWRITE);
  if (!h.ok()) return;
  h.set_str("server", c.mqtt_server);
  h.set_u16("port", c.mqtt_port);
  h.set_str("topic", c.mqtt_topic);
  h.set_str("user", c.mqtt_user);
  h.set_str("pass", c.mqtt_pass);
  h.commit();
}

void save_identity(const DeviceConfig& c) {
  NvsHandle h("settings", NVS_READWRITE);
  if (!h.ok()) return;
  if (c.custom_mac.empty()) {
    h.erase("mac");
  } else {
    h.set_str("mac", c.custom_mac);
  }
  h.set_str("devName", c.device_name);
  h.set_str("mqttName", c.mqtt_device_name);
  h.set_str("haName", c.ha_device_name);
  h.commit();
}

}  // namespace storage
