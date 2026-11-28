#include "mqtt_manager.h"

#include <atomic>
#include <string>
#include <vector>

#include "app_state.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"
#include "util.h"

static const char* TAG = "mqtt";

namespace {

struct Topics {
  std::string base;
  std::string set_json;  // Home Assistant JSON-schema command topic: base/set
  std::string set_power, set_color, set_brightness, set_mode, get_state;
  std::string st_power, st_color, st_brightness, st_mode, st_json;
  std::string availability;
  std::string discovery;
  // Discovery topics of earlier firmware versions; cleared (empty retained
  // message) on every connect so Home Assistant removes those entities.
  std::vector<std::string> stale_discovery;
};

SemaphoreHandle_t s_mutex = nullptr;        // guards s_client / s_topics / s_discovery
std::atomic<esp_mqtt_client_handle_t> s_client{nullptr};
Topics s_topics;
std::string s_discovery_payload;
std::atomic<bool> s_connected{false};

Topics build_topics(const DeviceConfig& cfg) {
  Topics t;
  t.base = cfg.mqtt_topic.empty() ? app_state::default_topic() : cfg.mqtt_topic;
  t.set_json = t.base + "/set";
  t.set_power = t.base + "/set/power";
  t.set_color = t.base + "/set/color";
  t.set_brightness = t.base + "/set/brightness";
  t.set_mode = t.base + "/set/mode";
  t.get_state = t.base + "/get/state";
  t.st_power = t.base + "/state/power";
  t.st_color = t.base + "/state/color";
  t.st_brightness = t.base + "/state/brightness";
  t.st_mode = t.base + "/state/mode";
  t.st_json = t.base + "/state/json";
  t.availability = t.base + "/availability";
  // Home Assistant cannot switch an existing entity from the default to the
  // JSON schema: it re-reads the new config with the old schema and ends up
  // with an on/off-only light. So the JSON-schema entity gets its own object
  // id / unique_id ("..._rgb") and the old configs are deleted.
  const std::string id = app_state::device_id();
  t.discovery = "homeassistant/light/" + id + "_rgb/config";
  t.stale_discovery.push_back("homeassistant/light/" + id + "/config");  // ESP-IDF fw <= 14:54
  const std::string legacy = app_state::legacy_device_id();             // Arduino firmware
  if (!legacy.empty()) t.stale_discovery.push_back("homeassistant/light/" + legacy + "/config");
  return t;
}

std::string build_discovery(const Topics& t, const DeviceConfig& cfg) {
  using util::json_escape;
  const std::string id = app_state::device_id();
  const std::string name = json_escape(cfg.ha_device_name);

  std::string effects;
  for (int i = 0; i < kLedModeCount; i++) {
    if (i) effects += ",";
    effects += "\"";
    effects += led_mode_name(static_cast<LedMode>(i));
    effects += "\"";
  }

  // JSON schema: one command topic, one state topic, and the capabilities are
  // declared explicitly (RGB colour mode => HA shows brightness + colour +
  // effects). The separate-topic "default" schema left HA guessing the
  // colour modes, which is why the brightness control was missing.
  std::string p = "{";
  p += "\"name\":null,";  // entity takes the device name
  p += "\"uniq_id\":\"" + id + "_rgb\",";
  p += "\"schema\":\"json\",";
  p += "\"avty_t\":\"" + json_escape(t.availability) + "\",";
  p += "\"cmd_t\":\"" + json_escape(t.set_json) + "\",";
  p += "\"stat_t\":\"" + json_escape(t.st_json) + "\",";
  p += "\"brightness\":true,";
  p += "\"brightness_scale\":255,";
  p += "\"supported_color_modes\":[\"rgb\"],";
  p += "\"effect\":true,";
  p += "\"fx_list\":[" + effects + "],";
  p += "\"opt\":false,";
  p += "\"dev\":{";
  p += "\"ids\":[\"" + id + "\"],";
  p += "\"name\":\"" + name + "\",";
  p += "\"mf\":\"TPAC\",";
  p += "\"mdl\":\"Vesemir ESP32-S3 Lamp\",";
  p += "\"sw\":\"" + json_escape(esp_app_get_description()->version) + "\",";
  p += "\"cns\":[[\"mac\",\"" + util::to_lower(app_state::effective_mac()) + "\"]]";
  p += "}}";
  return p;
}

// Non-blocking publish: the message is queued and sent by the MQTT task, so
// web / console handlers never wait for the network.
void enqueue(const std::string& topic, const std::string& payload, bool retain) {
  esp_mqtt_client_enqueue(s_client, topic.c_str(), payload.data(), payload.size(), 0, retain, true);
}

void publish_state_locked(const LedState& s) {
  if (!s_client || !s_connected) return;
  const std::string power = s.enabled ? "ON" : "OFF";
  const std::string color = std::to_string(s.r) + "," + std::to_string(s.g) + "," + std::to_string(s.b);
  const std::string mode = led_mode_name(s.mode);

  // Home Assistant JSON-schema state (+ "mode" kept for older automations)
  std::string json = "{";
  json += "\"state\":\"" + power + "\",";
  json += "\"brightness\":" + std::to_string(s.brightness) + ",";
  json += "\"color_mode\":\"rgb\",";
  json += "\"color\":{\"r\":" + std::to_string(s.r) + ",\"g\":" + std::to_string(s.g) +
          ",\"b\":" + std::to_string(s.b) + "},";
  json += "\"effect\":\"" + mode + "\",";
  json += "\"mode\":\"" + mode + "\"}";

  enqueue(s_topics.st_power, power, true);
  enqueue(s_topics.st_color, color, true);
  enqueue(s_topics.st_brightness, std::to_string(s.brightness), true);
  enqueue(s_topics.st_mode, mode, true);
  enqueue(s_topics.st_json, json, true);
}

void on_led_changed(const LedState& s, ChangeSource) {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  publish_state_locked(s);
  xSemaphoreGive(s_mutex);
}

// {"state":"ON","brightness":128,"color":{"r":255,"g":0,"b":0},"effect":"FIRE"}
// (any subset; "transition" and "color_mode" are ignored)
void handle_json_command(const std::string& msg) {
  cJSON* root = cJSON_ParseWithLength(msg.data(), msg.size());
  if (!root) {
    ESP_LOGW(TAG, "Invalid JSON command");
    return;
  }

  bool has_state = false, on = false, has_bri = false, has_color = false, has_fx = false;
  uint8_t bri = 0, r = 0, g = 0, b = 0;
  LedMode mode = LedMode::Static;

  const cJSON* st = cJSON_GetObjectItemCaseSensitive(root, "state");
  if (cJSON_IsString(st)) {
    has_state = true;
    on = util::iequals(st->valuestring, "ON");
  }
  const cJSON* br = cJSON_GetObjectItemCaseSensitive(root, "brightness");
  if (cJSON_IsNumber(br)) {
    has_bri = true;
    bri = util::clamp_byte(static_cast<long>(br->valuedouble + 0.5));
  }
  const cJSON* color = cJSON_GetObjectItemCaseSensitive(root, "color");
  if (cJSON_IsObject(color)) {
    const cJSON* cr = cJSON_GetObjectItemCaseSensitive(color, "r");
    const cJSON* cg = cJSON_GetObjectItemCaseSensitive(color, "g");
    const cJSON* cb = cJSON_GetObjectItemCaseSensitive(color, "b");
    if (cJSON_IsNumber(cr) && cJSON_IsNumber(cg) && cJSON_IsNumber(cb)) {
      has_color = true;
      r = util::clamp_byte(cr->valueint);
      g = util::clamp_byte(cg->valueint);
      b = util::clamp_byte(cb->valueint);
    }
  }
  const cJSON* fx = cJSON_GetObjectItemCaseSensitive(root, "effect");
  if (cJSON_IsString(fx)) has_fx = led_mode_try_parse(fx->valuestring, &mode);
  cJSON_Delete(root);

  app_state::update_led([=](LedState& s) {
    if (has_state) s.enabled = on;
    if (has_bri) {
      s.brightness = bri;
      if (bri > 0 && !has_state) s.enabled = true;
    }
    if (has_color) {
      s.r = r; s.g = g; s.b = b;
      s.mode = LedMode::Static;  // picking a colour leaves the effect
    }
    if (has_fx) s.mode = mode;
    if ((has_color || has_fx) && !has_state) s.enabled = true;
  }, ChangeSource::Mqtt);
}

void handle_message(const std::string& topic, const std::string& raw) {
  const std::string msg = util::trim(raw);
  ESP_LOGI(TAG, "RX [%s] %s", topic.c_str(), msg.c_str());

  // Topics are copied under the lock, the state update happens outside of it
  // (it calls on_led_changed, which takes the lock again).
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  const Topics t = s_topics;
  xSemaphoreGive(s_mutex);

  if (topic == t.set_json) {
    handle_json_command(msg);
    return;
  }

  if (topic == t.set_power) {
    bool on;
    if (util::iequals(msg, "ON") || msg == "1") {
      on = true;
    } else if (util::iequals(msg, "OFF") || msg == "0") {
      on = false;
    } else {
      return;
    }
    app_state::update_led([on](LedState& s) { s.enabled = on; }, ChangeSource::Mqtt);
  } else if (topic == t.set_color) {
    size_t c1 = msg.find(',');
    size_t c2 = c1 == std::string::npos ? std::string::npos : msg.find(',', c1 + 1);
    if (c1 == std::string::npos || c2 == std::string::npos || c1 == 0) return;
    uint8_t r = util::clamp_byte(util::to_int(msg.substr(0, c1)));
    uint8_t g = util::clamp_byte(util::to_int(msg.substr(c1 + 1, c2 - c1 - 1)));
    uint8_t b = util::clamp_byte(util::to_int(msg.substr(c2 + 1)));
    app_state::update_led([=](LedState& s) {
      s.r = r; s.g = g; s.b = b;
      s.mode = LedMode::Static;
      s.enabled = true;
    }, ChangeSource::Mqtt);
  } else if (topic == t.set_brightness) {
    uint8_t br = util::clamp_byte(util::to_int(msg));
    app_state::update_led([br](LedState& s) { s.brightness = br; }, ChangeSource::Mqtt);
  } else if (topic == t.set_mode) {
    LedMode mode;
    if (!led_mode_try_parse(msg, &mode)) {
      ESP_LOGW(TAG, "Unknown mode '%s'", msg.c_str());
      return;
    }
    app_state::update_led([mode](LedState& s) {
      s.mode = mode;
      if (mode != LedMode::Static) s.enabled = true;
    }, ChangeSource::Mqtt);
  } else if (topic == t.get_state) {
    on_led_changed(app_state::led(), ChangeSource::Mqtt);
  }
}

void event_handler(void*, esp_event_base_t, int32_t event_id, void* event_data) {
  auto* ev = static_cast<esp_mqtt_event_handle_t>(event_data);

  switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
    case MQTT_EVENT_CONNECTED: {
      ESP_LOGI(TAG, "Connected");
      xSemaphoreTake(s_mutex, portMAX_DELAY);
      if (ev->client != s_client) {  // client is being replaced by restart()
        xSemaphoreGive(s_mutex);
        break;
      }
      s_connected = true;
      esp_mqtt_client_subscribe(ev->client, s_topics.set_json.c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, s_topics.set_power.c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, s_topics.set_color.c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, s_topics.set_brightness.c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, s_topics.set_mode.c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, s_topics.get_state.c_str(), 0);
      enqueue(s_topics.availability, "online", true);
      for (const auto& stale : s_topics.stale_discovery) enqueue(stale, "", true);
      enqueue(s_topics.discovery, s_discovery_payload, true);
      publish_state_locked(app_state::led());
      xSemaphoreGive(s_mutex);
      break;
    }
    case MQTT_EVENT_DISCONNECTED:
      if (ev->client != s_client) break;
      if (s_connected) ESP_LOGW(TAG, "Disconnected");
      s_connected = false;
      break;
    case MQTT_EVENT_DATA:
      // Commands are tiny; ignore fragmented (multi-part) messages.
      if (ev->current_data_offset == 0 && ev->data_len == ev->total_data_len) {
        handle_message(std::string(ev->topic, ev->topic_len), std::string(ev->data, ev->data_len));
      }
      break;
    case MQTT_EVENT_ERROR:
      if (ev->error_handle && ev->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        ESP_LOGE(TAG, "Connection refused (code %d) - check user/password",
                 ev->error_handle->connect_return_code);
      }
      break;
    default:
      break;
  }
}

void start_locked() {
  const DeviceConfig cfg = app_state::config();
  s_topics = build_topics(cfg);
  s_discovery_payload = build_discovery(s_topics, cfg);

  if (cfg.mqtt_server.empty()) {
    ESP_LOGI(TAG, "No MQTT server configured");
    return;
  }

  std::string uri = cfg.mqtt_server;
  if (uri.find("://") == std::string::npos) {
    uri = "mqtt://" + uri + ":" + std::to_string(cfg.mqtt_port);
  }
  const std::string client_id = "vesemir-" + util::sanitized_id(cfg.mqtt_device_name);

  esp_mqtt_client_config_t mc = {};
  mc.broker.address.uri = uri.c_str();
  mc.credentials.client_id = client_id.c_str();
  if (!cfg.mqtt_user.empty()) {
    mc.credentials.username = cfg.mqtt_user.c_str();
    mc.credentials.authentication.password = cfg.mqtt_pass.c_str();
  }
  mc.session.keepalive = 15;
  mc.session.last_will.topic = s_topics.availability.c_str();
  mc.session.last_will.msg = "offline";
  mc.session.last_will.qos = 1;
  mc.session.last_will.retain = 1;
  mc.network.reconnect_timeout_ms = 5000;
  mc.network.timeout_ms = 10000;
  mc.buffer.size = 2048;      // discovery payload is ~1 kB
  mc.buffer.out_size = 2048;
  mc.task.stack_size = 6144;

  // esp_mqtt_client_init() copies all strings, the locals may go away.
  s_client = esp_mqtt_client_init(&mc);
  if (!s_client) {
    ESP_LOGE(TAG, "esp_mqtt_client_init failed");
    return;
  }
  esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, event_handler, nullptr);
  ESP_LOGI(TAG, "Connecting to %s as %s, topic %s", uri.c_str(), client_id.c_str(), s_topics.base.c_str());
  esp_mqtt_client_start(s_client);
}

}  // namespace

namespace mqtt_manager {

void start() {
  s_mutex = xSemaphoreCreateMutex();
  configASSERT(s_mutex);
  app_state::add_led_listener(on_led_changed);
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  start_locked();
  xSemaphoreGive(s_mutex);
}

void restart() {
  // Detach the old client under the lock, but stop it *outside* the lock:
  // esp_mqtt_client_stop() waits for the MQTT task, and that task may itself
  // be waiting for s_mutex in the event handler.
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  esp_mqtt_client_handle_t old = s_client;
  const std::string old_availability = s_topics.availability;
  const bool was_connected = s_connected;
  s_client = nullptr;
  s_connected = false;
  xSemaphoreGive(s_mutex);

  if (old) {
    if (was_connected) {
      // Clean shutdown: mark offline (the LWT is not sent on a clean disconnect)
      esp_mqtt_client_publish(old, old_availability.c_str(), "offline", 0, 1, 1);
    }
    esp_mqtt_client_stop(old);
    esp_mqtt_client_destroy(old);
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  start_locked();
  xSemaphoreGive(s_mutex);
}

bool connected() { return s_connected; }

}  // namespace mqtt_manager
