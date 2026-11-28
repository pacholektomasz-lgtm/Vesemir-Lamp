#include "web_server.h"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "app_state.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_netif.h"
#include "esp_spiffs.h"
#include "lwip/sockets.h"
#include "led_control.h"
#include "mbedtls/base64.h"
#include "mqtt_manager.h"
#include "sdkconfig.h"
#include "util.h"
#include "wifi_manager.h"

static const char* TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char ota_html_start[] asm("_binary_ota_html_start");
extern const char ota_html_end[] asm("_binary_ota_html_end");

namespace {

constexpr const char* kFsBase = "/spiffs";
constexpr const char* kIndexPath = "/spiffs/index.html";
constexpr const char* kIndexTmpPath = "/spiffs/index.tmp";
constexpr size_t kMaxFormBody = 8 * 1024;
constexpr size_t kMaxIndexSize = 256 * 1024;

httpd_handle_t s_server = nullptr;
bool s_fs_ok = false;
std::string s_expected_auth;  // "Basic base64(user:pass)", empty = auth disabled

using Form = std::map<std::string, std::string>;

// ---------------------------------------------------------------------------
// helpers

std::string header(httpd_req_t* req, const char* name) {
  size_t len = httpd_req_get_hdr_value_len(req, name);
  if (len == 0) return "";
  std::string v(len + 1, '\0');
  if (httpd_req_get_hdr_value_str(req, name, v.data(), v.size()) != ESP_OK) return "";
  v.resize(len);
  return v;
}

esp_err_t send_text(httpd_req_t* req, const char* status, const std::string& text) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, text.data(), text.size());
}

esp_err_t ok_text(httpd_req_t* req, const std::string& text) { return send_text(req, "200 OK", text); }

// IPv4 address of the client (handles IPv4-mapped IPv6 sockets), 0 if unknown.
uint32_t client_ip(httpd_req_t* req) {
  sockaddr_storage addr = {};
  socklen_t len = sizeof(addr);
  if (getpeername(httpd_req_to_sockfd(req), reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
  if (addr.ss_family == AF_INET) {
    return reinterpret_cast<sockaddr_in*>(&addr)->sin_addr.s_addr;
  }
#if LWIP_IPV6
  if (addr.ss_family == AF_INET6) {
    const auto* a6 = reinterpret_cast<sockaddr_in6*>(&addr);
    const uint32_t* w = a6->sin6_addr.un.u32_addr;
    if (w[0] == 0 && w[1] == 0 && w[2] == PP_HTONL(0x0000FFFFUL)) return w[3];
  }
#endif
  return 0;
}

// True if the client is connected to the setup AP (same /24 as CONFIG_VESEMIR_AP_IP).
bool from_setup_ap(httpd_req_t* req) {
  if (!wifi_manager::status().ap_active) return false;
  esp_ip4_addr_t ap = {};
  if (esp_netif_str_to_ip4(CONFIG_VESEMIR_AP_IP, &ap) != ESP_OK) return false;
  return (ntohl(client_ip(req)) & 0xFFFFFF00UL) == (ntohl(ap.addr) & 0xFFFFFF00UL);
}

// Returns true if the request may continue; otherwise a 401 was already sent.
// `allow_setup_ap`: the open setup AP may save WiFi credentials without a
// login - the phone's captive-portal window cannot show a Basic-auth prompt.
// OTA, uploads, MQTT and settings always need the admin password.
bool authorize(httpd_req_t* req, bool allow_setup_ap = false) {
  if (s_expected_auth.empty()) return true;
  if (allow_setup_ap && from_setup_ap(req)) return true;
  if (header(req, "Authorization") == s_expected_auth) return true;
  httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Vesemir admin\", charset=\"UTF-8\"");
  send_text(req, "401 Unauthorized", "Authentication required");
  return false;
}

// Reads the whole (small) request body.
bool read_body(httpd_req_t* req, std::string& out) {
  if (req->content_len > kMaxFormBody) return false;
  out.resize(req->content_len);
  size_t got = 0;
  int timeouts = 0;
  while (got < req->content_len) {
    int n = httpd_req_recv(req, out.data() + got, req->content_len - got);
    if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) continue;
    if (n <= 0) return false;
    got += n;
  }
  return true;
}

std::string boundary_of(const std::string& content_type) {
  size_t p = content_type.find("boundary=");
  if (p == std::string::npos) return "";
  std::string b = content_type.substr(p + 9);
  size_t semi = b.find(';');
  if (semi != std::string::npos) b.resize(semi);
  b = util::trim(b);
  if (b.size() >= 2 && b.front() == '"' && b.back() == '"') b = b.substr(1, b.size() - 2);
  return b;
}

Form parse_urlencoded(const std::string& body) {
  Form f;
  size_t pos = 0;
  while (pos <= body.size()) {
    size_t amp = body.find('&', pos);
    if (amp == std::string::npos) amp = body.size();
    std::string pair = body.substr(pos, amp - pos);
    if (!pair.empty()) {
      size_t eq = pair.find('=');
      std::string k = util::url_decode(pair.substr(0, eq));
      std::string v = eq == std::string::npos ? "" : util::url_decode(pair.substr(eq + 1));
      f[k] = v;
    }
    pos = amp + 1;
  }
  return f;
}

Form parse_multipart(const std::string& body, const std::string& boundary) {
  Form f;
  const std::string delim = "--" + boundary;
  size_t pos = body.find(delim);
  while (pos != std::string::npos) {
    pos += delim.size();
    if (body.compare(pos, 2, "--") == 0) break;  // closing delimiter
    size_t hdr_end = body.find("\r\n\r\n", pos);
    if (hdr_end == std::string::npos) break;
    const std::string headers = body.substr(pos, hdr_end - pos);
    size_t next = body.find("\r\n" + delim, hdr_end + 4);
    if (next == std::string::npos) break;

    size_t n = headers.find("name=\"");
    if (n != std::string::npos) {
      size_t e = headers.find('"', n + 6);
      if (e != std::string::npos) f[headers.substr(n + 6, e - n - 6)] = body.substr(hdr_end + 4, next - hdr_end - 4);
    }
    pos = body.find(delim, next + 2);
  }
  return f;
}

bool read_form(httpd_req_t* req, Form& form) {
  std::string body;
  if (!read_body(req, body)) return false;
  const std::string ct = header(req, "Content-Type");
  if (ct.find("multipart/form-data") != std::string::npos) {
    form = parse_multipart(body, boundary_of(ct));
  } else {
    form = parse_urlencoded(body);
  }
  return true;
}

bool has(const Form& f, const char* key) { return f.find(key) != f.end(); }
std::string get(const Form& f, const char* key, const std::string& def = "") {
  auto it = f.find(key);
  return it == f.end() ? def : it->second;
}

// ---------------------------------------------------------------------------
// Upload reader: delivers the file bytes of a raw or multipart upload in chunks.

class UploadReader {
 public:
  explicit UploadReader(httpd_req_t* req) : req_(req), remaining_(req->content_len) {
    const std::string ct = header(req, "Content-Type");
    if (ct.find("multipart/form-data") != std::string::npos) {
      multipart_ = true;
      delim_ = "\r\n--" + boundary_of(ct);
      pending_ = "\r\n";  // lets the very first boundary match delim_ as well
    }
  }

  // Appends the next file bytes to `out`. Returns false on a network/format error.
  // `finished()` tells when the whole file was delivered.
  bool next(std::string& out) {
    if (finished()) return true;
    char buf[2048];
    if (remaining_ > 0) {
      int n = httpd_req_recv(req_, buf, std::min(sizeof(buf), remaining_));
      if (n == HTTPD_SOCK_ERR_TIMEOUT) {
        return ++timeouts_ < 10;
      }
      if (n <= 0) return false;
      timeouts_ = 0;
      remaining_ -= n;
      if (!multipart_) {
        out.append(buf, n);
        return true;
      }
      pending_.append(buf, n);
    }
    if (!process(out)) return false;
    if (remaining_ == 0 && state_ != State::Done) {
      return false;  // body ended inside the multipart structure
    }
    return true;
  }

  bool finished() const { return multipart_ ? state_ == State::Done : remaining_ == 0; }

 private:
  enum class State { Preamble, Headers, Data, Done };

  bool process(std::string& out) {
    for (;;) {
      switch (state_) {
        case State::Preamble: {
          size_t p = pending_.find(delim_);
          if (p == std::string::npos) {
            if (pending_.size() > delim_.size()) pending_.erase(0, pending_.size() - delim_.size());
            return true;
          }
          pending_.erase(0, p + delim_.size());
          state_ = State::Headers;
          break;
        }
        case State::Headers: {
          size_t p = pending_.find("\r\n\r\n");
          if (p == std::string::npos) return pending_.size() < 4096;
          const bool is_file = pending_.substr(0, p).find("filename=") != std::string::npos;
          pending_.erase(0, p + 4);
          state_ = is_file ? State::Data : State::Preamble;  // skip non-file fields
          break;
        }
        case State::Data: {
          size_t p = pending_.find(delim_);
          if (p == std::string::npos) {
            if (pending_.size() > delim_.size()) {
              size_t emit = pending_.size() - delim_.size();
              out.append(pending_, 0, emit);
              pending_.erase(0, emit);
            }
            return true;
          }
          out.append(pending_, 0, p);
          pending_.clear();
          state_ = State::Done;
          return true;
        }
        case State::Done:
          pending_.clear();
          return true;
      }
    }
  }

  httpd_req_t* req_;
  size_t remaining_;
  bool multipart_ = false;
  std::string delim_;
  std::string pending_;
  State state_ = State::Preamble;
  int timeouts_ = 0;
};

// Drain what is left of a request we are rejecting, so the client sees the response.
void drain(httpd_req_t* req, size_t left) {
  char buf[512];
  while (left > 0) {
    int n = httpd_req_recv(req, buf, std::min(sizeof(buf), left));
    if (n <= 0) break;
    left -= n;
  }
}

// ---------------------------------------------------------------------------
// templating

std::string led_preview(const LedState& s, char channel) {
  if (!s.enabled) return "0";
  uint8_t v = channel == 'r' ? s.r : channel == 'g' ? s.g : s.b;
  return std::to_string(led_control::scale(v, s.brightness));
}

std::string wifi_options(const std::string& current_ssid) {
  std::string out;
  const auto nets = wifi_manager::networks();
  if (nets.empty()) return "<option value=\"\">Scanning... reload in a few seconds</option>";
  for (const auto& n : nets) {
    const std::string esc = util::html_escape(n.ssid);
    out += "<option value=\"" + esc + "\"";
    if (n.ssid == current_ssid) out += " selected";
    out += ">" + esc + " (" + std::to_string(n.rssi) + " dBm)";
    if (n.secure) out += " &#128274;";
    out += "</option>";
  }
  return out;
}

class TemplateContext {
 public:
  TemplateContext() : led_(app_state::led()), cfg_(app_state::config()) {}

  bool value(const std::string& var, std::string& out) const {
    using util::html_escape;
    const LedMode mode = led_.mode;
    auto active = [&](LedMode m) { return std::string(mode == m ? " active" : ""); };

    if (var == "SSID") out = html_escape(cfg_.wifi_ssid);
    else if (var == "PASS" || var == "MQTT_PASSWORD") out = "";  // never send passwords to the browser
    else if (var == "R") out = std::to_string(led_.r);
    else if (var == "G") out = std::to_string(led_.g);
    else if (var == "B") out = std::to_string(led_.b);
    else if (var == "BRIGHT") out = std::to_string(led_.brightness);
    else if (var == "LED_ENABLED_VALUE") out = led_.enabled ? "1" : "0";
    else if (var == "POWER_BUTTON_TEXT") out = led_.enabled ? "LED ON" : "LED OFF";
    else if (var == "POWER_BUTTON_CLASS") out = led_.enabled ? "" : " off";
    else if (var == "WIFI_OPTIONS") out = wifi_options(cfg_.wifi_ssid);
    else if (var == "BUILD_DATE_TIME") out = build_string();
    else if (var == "DEVICE_NAME") out = html_escape(cfg_.device_name);
    else if (var == "MQTT_DEVICE_NAME") out = html_escape(cfg_.mqtt_device_name);
    else if (var == "HA_DEVICE_NAME") out = html_escape(cfg_.ha_device_name);
    else if (var == "CUSTOM_MAC") out = html_escape(cfg_.custom_mac);
    else if (var == "FACTORY_MAC") out = html_escape(app_state::factory_mac());
    else if (var == "MODE_TEXT") out = led_mode_label(mode);
    else if (var == "MODE_NAME") out = led_mode_name(mode);
    else if (var == "MODE_CLASS") out = mode == LedMode::Static ? "" : " active";
    else if (var == "FIRE_CLASS") out = active(LedMode::Fire);
    else if (var == "SLOW_FIRE_CLASS") out = active(LedMode::SlowFire);
    else if (var == "RAINBOW_CLASS") out = active(LedMode::Rainbow);
    else if (var == "ROLLING_YELLOW_CLASS") out = active(LedMode::RollingYellow);
    else if (var == "RANDOM_GREEN_CLASS") out = active(LedMode::RandomGreen);
    else if (var == "MQTT_SERVER") out = html_escape(cfg_.mqtt_server);
    else if (var == "MQTT_PORT") out = std::to_string(cfg_.mqtt_port);
    else if (var == "MQTT_TOPIC") out = html_escape(cfg_.mqtt_topic);
    else if (var == "MQTT_USER") out = html_escape(cfg_.mqtt_user);
    else if (var == "MQTT_PASSWORD_SET") out = cfg_.mqtt_pass.empty() ? "" : "1";
    else if (var == "PR") out = led_preview(led_, 'r');
    else if (var == "PG") out = led_preview(led_, 'g');
    else if (var == "PB") out = led_preview(led_, 'b');
    else return false;
    return true;
  }

  static std::string build_string() {
    const esp_app_desc_t* d = esp_app_get_description();
    return std::string(d->date) + " " + d->time + " (" + d->version + ")";
  }

 private:
  LedState led_;
  DeviceConfig cfg_;
};

// Streams `tpl` replacing %NAME% placeholders. Unknown %...% sequences (for
// example "50%" in CSS) are passed through unchanged.
esp_err_t send_template(httpd_req_t* req, const char* tpl, size_t len) {
  TemplateContext ctx;
  std::string out;
  out.reserve(2048);

  auto flush = [&](bool force) -> esp_err_t {
    if (out.empty() || (!force && out.size() < 1536)) return ESP_OK;
    esp_err_t err = httpd_resp_send_chunk(req, out.data(), out.size());
    out.clear();
    return err;
  };

  size_t i = 0;
  while (i < len) {
    const char c = tpl[i];
    if (c == '%') {
      size_t j = i + 1;
      while (j < len && j - i <= 33 && (std::isupper(static_cast<unsigned char>(tpl[j])) || tpl[j] == '_')) j++;
      std::string value;
      if (j < len && tpl[j] == '%' && j > i + 1 && ctx.value(std::string(tpl + i + 1, j - i - 1), value)) {
        out += value;
        i = j + 1;
        if (flush(false) != ESP_OK) return ESP_FAIL;
        continue;
      }
    }
    out += c;
    i++;
    if (flush(false) != ESP_OK) return ESP_FAIL;
  }
  if (flush(true) != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

bool load_file(const char* path, std::string& out) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (size <= 0 || static_cast<size_t>(size) > kMaxIndexSize) {
    std::fclose(f);
    return false;
  }
  out.resize(size);
  size_t got = std::fread(out.data(), 1, size, f);
  std::fclose(f);
  return got == static_cast<size_t>(size);
}

// ---------------------------------------------------------------------------
// handlers

esp_err_t index_get(httpd_req_t* req) {
  ESP_LOGI(TAG, "GET %s (host %s)", req->uri, header(req, "Host").c_str());
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  std::string page;
  if (s_fs_ok && load_file(kIndexPath, page)) {
    return send_template(req, page.data(), page.size());
  }
  // Embedded copy (EMBED_TXTFILES adds a terminating NUL)
  return send_template(req, index_html_start, index_html_end - index_html_start - 1);
}

esp_err_t ota_get(httpd_req_t* req) {
  if (!authorize(req)) return ESP_OK;
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, ota_html_start, ota_html_end - ota_html_start - 1);
}

esp_err_t favicon_get(httpd_req_t* req) {
  httpd_resp_set_status(req, "204 No Content");
  return httpd_resp_send(req, nullptr, 0);
}

esp_err_t state_get(httpd_req_t* req) {
  using util::json_escape;
  const LedState s = app_state::led();
  const DeviceConfig cfg = app_state::config();
  const wifi_manager::Status ws = wifi_manager::status();
  const std::string ip = ws.sta_connected ? ws.sta_ip : ws.ap_ip;
  const bool ap_only = ws.ap_active && !ws.sta_connected;

  std::string j = "{";
  j += "\"power\":" + std::string(s.enabled ? "true" : "false");
  j += ",\"mode\":\"" + std::string(led_mode_name(s.mode)) + "\"";
  j += ",\"modeLabel\":\"" + std::string(led_mode_label(s.mode)) + "\"";
  j += ",\"r\":" + std::to_string(s.r);
  j += ",\"g\":" + std::to_string(s.g);
  j += ",\"b\":" + std::to_string(s.b);
  j += ",\"brightness\":" + std::to_string(s.brightness);
  j += ",\"preview\":{\"r\":" + led_preview(s, 'r') + ",\"g\":" + led_preview(s, 'g') +
       ",\"b\":" + led_preview(s, 'b') + "}";
  j += ",\"wifiConnected\":" + std::string(ws.sta_connected ? "true" : "false");
  j += ",\"apMode\":" + std::string(ap_only ? "true" : "false");
  j += ",\"apActive\":" + std::string(ws.ap_active ? "true" : "false");
  j += ",\"rssi\":" + std::to_string(ws.rssi);
  j += ",\"ip\":\"" + json_escape(ip) + "\"";
  j += ",\"mac\":\"" + json_escape(app_state::effective_mac()) + "\"";
  j += ",\"customMac\":\"" + json_escape(cfg.custom_mac) + "\"";
  j += ",\"factoryMac\":\"" + json_escape(app_state::factory_mac()) + "\"";
  j += ",\"deviceName\":\"" + json_escape(cfg.device_name) + "\"";
  j += ",\"mqttDeviceName\":\"" + json_escape(cfg.mqtt_device_name) + "\"";
  j += ",\"haDeviceName\":\"" + json_escape(cfg.ha_device_name) + "\"";
  j += ",\"mqttConnected\":" + std::string(mqtt_manager::connected() ? "true" : "false");
  j += ",\"build\":\"" + json_escape(TemplateContext::build_string()) + "\"";
  j += "}";

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, j.data(), j.size());
}

esp_err_t setmode_post(httpd_req_t* req) {
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");
  LedMode mode = led_mode_from_string(get(f, "mode", "STATIC"));
  app_state::update_led([mode](LedState& s) {
    s.mode = mode;
    if (mode != LedMode::Static) s.enabled = true;
  }, ChangeSource::Web);
  return ok_text(req, led_mode_name(mode));
}

esp_err_t preset_post(httpd_req_t* req) {
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");
  app_state::update_led([&f](LedState& s) {
    if (has(f, "r")) s.r = util::clamp_byte(util::to_int(get(f, "r")));
    if (has(f, "g")) s.g = util::clamp_byte(util::to_int(get(f, "g")));
    if (has(f, "b")) s.b = util::clamp_byte(util::to_int(get(f, "b")));
    s.enabled = true;
    s.mode = LedMode::Static;
  }, ChangeSource::Web);
  return ok_text(req, "PRESET_OK");
}

esp_err_t toggleled_post(httpd_req_t* req) {
  drain(req, req->content_len);
  bool on = false;
  app_state::update_led([&on](LedState& s) {
    s.enabled = !s.enabled;
    on = s.enabled;
  }, ChangeSource::Web);
  return ok_text(req, on ? "LED_ON" : "LED_OFF");
}

esp_err_t saveled_post(httpd_req_t* req) {
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");
  app_state::update_led([&f](LedState& s) {
    if (has(f, "r")) s.r = util::clamp_byte(util::to_int(get(f, "r")));
    if (has(f, "g")) s.g = util::clamp_byte(util::to_int(get(f, "g")));
    if (has(f, "b")) s.b = util::clamp_byte(util::to_int(get(f, "b")));
    if (has(f, "brightness")) s.brightness = util::clamp_byte(util::to_int(get(f, "brightness")));
    s.enabled = has(f, "led_enabled");
    s.mode = LedMode::Static;
  }, ChangeSource::Web);
  return ok_text(req, "LED saved");
}

esp_err_t savewifi_post(httpd_req_t* req) {
  if (!authorize(req, /*allow_setup_ap=*/true)) return ESP_OK;
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");

  const DeviceConfig cur = app_state::config();
  const std::string ssid = util::trim(get(f, "ssid"));
  std::string pass = get(f, "pass");  // NOT trimmed: spaces are valid in WPA passphrases

  if (ssid.size() > 32) return send_text(req, "400 Bad Request", "SSID too long (max 32)");
  if (!pass.empty() && (pass.size() < 8 || pass.size() > 63)) {
    return send_text(req, "400 Bad Request", "WiFi password must have 8-63 characters");
  }
  // The password field is always empty in the UI: keep the stored password
  // when only the SSID is re-saved.
  if (pass.empty() && ssid == cur.wifi_ssid) pass = cur.wifi_pass;

  app_state::set_wifi(ssid, pass);
  ok_text(req, ssid.empty() ? "WiFi cleared, restarting into setup AP" : "WiFi saved, blinking blue, restarting");
  led_control::blink_and_restart(0, 0, 255, 5);
  return ESP_OK;
}

esp_err_t savemqtt_post(httpd_req_t* req) {
  if (!authorize(req)) return ESP_OK;
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");

  const DeviceConfig cur = app_state::config();
  std::string server = has(f, "mqtt_server") ? get(f, "mqtt_server") : cur.mqtt_server;
  std::string topic = has(f, "mqtt_topic") ? get(f, "mqtt_topic") : cur.mqtt_topic;
  std::string user = has(f, "mqtt_user") ? get(f, "mqtt_user") : cur.mqtt_user;
  uint16_t port = cur.mqtt_port;
  if (has(f, "mqtt_port")) {
    long p = util::to_int(get(f, "mqtt_port"));
    if (p < 1 || p > 65535) return send_text(req, "400 Bad Request", "Invalid MQTT port");
    port = static_cast<uint16_t>(p);
  }
  if (topic.find_first_of("#+") != std::string::npos) {
    return send_text(req, "400 Bad Request", "MQTT topic must not contain # or +");
  }

  // Empty password field = keep the stored one (the old firmware erased it on every save).
  std::string pass = get(f, "mqtt_password");
  if (pass.empty()) pass = cur.mqtt_pass;
  if (has(f, "mqtt_password_clear")) pass.clear();

  app_state::set_mqtt(server, port, topic, user, pass);
  mqtt_manager::restart();  // applied immediately, no reboot
  return ok_text(req, "MQTT saved and reconnecting");
}

esp_err_t savesettings_post(httpd_req_t* req) {
  if (!authorize(req)) return ESP_OK;
  Form f;
  if (!read_form(req, f)) return send_text(req, "400 Bad Request", "Bad request");

  const DeviceConfig cur = app_state::config();
  std::string mac = cur.custom_mac;
  if (has(f, "custom_mac")) {
    const std::string raw = util::trim(get(f, "custom_mac"));
    if (raw.empty()) {
      mac.clear();  // back to factory MAC
    } else {
      mac = util::normalize_mac(raw);
      if (mac.empty()) {
        return send_text(req, "400 Bad Request",
                         "Invalid MAC. Use format AA:BB:CC:DD:EE:FF with a unicast first byte.");
      }
    }
  }

  app_state::set_identity(has(f, "device_name") ? get(f, "device_name") : cur.device_name,
                          has(f, "mqtt_device_name") ? get(f, "mqtt_device_name") : cur.mqtt_device_name,
                          has(f, "ha_device_name") ? get(f, "ha_device_name") : cur.ha_device_name, mac);
  ok_text(req, "Settings saved, restarting");
  led_control::blink_and_restart(0, 255, 255, 4);
  return ESP_OK;
}

esp_err_t update_post(httpd_req_t* req) {
  if (!authorize(req)) {
    drain(req, req->content_len);
    return ESP_OK;
  }

  const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
  if (!part) return send_text(req, "500 Internal Server Error", "No OTA partition");

  ESP_LOGI(TAG, "OTA start, %u bytes -> %s", static_cast<unsigned>(req->content_len), part->label);
  esp_ota_handle_t ota = 0;
  esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota);
  if (err != ESP_OK) {
    drain(req, req->content_len);
    return send_text(req, "500 Internal Server Error", std::string("OTA begin failed: ") + esp_err_to_name(err));
  }

  UploadReader reader(req);
  std::string chunk;
  size_t total = 0;
  while (!reader.finished()) {
    chunk.clear();
    if (!reader.next(chunk)) {
      esp_ota_abort(ota);
      return send_text(req, "400 Bad Request", "OTA upload interrupted");
    }
    if (chunk.empty()) continue;
    err = esp_ota_write(ota, chunk.data(), chunk.size());
    if (err != ESP_OK) {
      esp_ota_abort(ota);
      ESP_LOGE(TAG, "OTA write failed: %s", esp_err_to_name(err));
      return send_text(req, "400 Bad Request",
                       std::string("OTA write failed (not a valid firmware image?): ") + esp_err_to_name(err));
    }
    total += chunk.size();
  }

  err = esp_ota_end(ota);
  if (err == ESP_OK) err = esp_ota_set_boot_partition(part);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "OTA end failed: %s", esp_err_to_name(err));
    return send_text(req, "400 Bad Request", std::string("OTA update failed: ") + esp_err_to_name(err));
  }

  ESP_LOGI(TAG, "OTA ok, %u bytes", static_cast<unsigned>(total));
  ok_text(req, "OTA update complete (" + std::to_string(total) + " bytes). Restarting...");
  led_control::blink_and_restart(0, 0, 255, 2);  // restart from the LED task, after the response is out
  return ESP_OK;
}

esp_err_t uploadindex_post(httpd_req_t* req) {
  if (!authorize(req)) {
    drain(req, req->content_len);
    return ESP_OK;
  }
  if (!s_fs_ok) {
    drain(req, req->content_len);
    return send_text(req, "500 Internal Server Error", "Filesystem not mounted");
  }
  if (req->content_len > kMaxIndexSize + 4096) {
    drain(req, req->content_len);
    return send_text(req, "413 Payload Too Large", "File too large");
  }

  std::remove(kIndexTmpPath);
  FILE* f = std::fopen(kIndexTmpPath, "wb");
  if (!f) {
    drain(req, req->content_len);
    return send_text(req, "500 Internal Server Error", "Cannot open temporary file");
  }

  UploadReader reader(req);
  std::string chunk;
  size_t total = 0;
  bool ok = true;
  while (ok && !reader.finished()) {
    chunk.clear();
    ok = reader.next(chunk);
    if (ok && !chunk.empty()) {
      ok = std::fwrite(chunk.data(), 1, chunk.size(), f) == chunk.size();
      total += chunk.size();
    }
  }
  std::fclose(f);

  if (!ok || total == 0) {
    std::remove(kIndexTmpPath);
    return send_text(req, "500 Internal Server Error", "index.html upload failed");
  }

  std::remove(kIndexPath);  // SPIFFS cannot rename onto an existing file
  if (std::rename(kIndexTmpPath, kIndexPath) != 0) {
    return send_text(req, "500 Internal Server Error", "Rename failed");
  }
  ESP_LOGI(TAG, "index.html uploaded, %u bytes", static_cast<unsigned>(total));
  return ok_text(req, "index.html uploaded (" + std::to_string(total) + " bytes). Refresh the page.");
}

esp_err_t not_found(httpd_req_t* req, httpd_err_code_t) {
  // Captive portal: connectivity checks (Android /generate_204, Apple
  // /hotspot-detect.html, Windows /connecttest.txt, ...) and any other
  // unknown URL from an AP client are redirected to the lamp page.
  if (req->method == HTTP_GET && wifi_manager::status().ap_active) {
    ESP_LOGI(TAG, "GET %s (host %s) -> captive redirect", req->uri, header(req, "Host").c_str());
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" CONFIG_VESEMIR_AP_IP "/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, nullptr, 0);
  }
  ESP_LOGW(TAG, "404 %s", req->uri);
  return send_text(req, "404 Not Found", "Not found");
}

void mount_fs() {
  esp_vfs_spiffs_conf_t conf = {};
  conf.base_path = kFsBase;
  conf.partition_label = "spiffs";
  conf.max_files = 4;
  conf.format_if_mount_failed = true;  // first boot after Arduino (LittleFS) -> formats, takes a while
  esp_err_t err = esp_vfs_spiffs_register(&conf);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "SPIFFS mount failed: %s (using embedded UI)", esp_err_to_name(err));
    return;
  }
  s_fs_ok = true;
  struct stat st;
  ESP_LOGI(TAG, "SPIFFS mounted, index.html %s", stat(kIndexPath, &st) == 0 ? "found" : "not found (using embedded UI)");
}

// A published default password would let anybody on the network flash their
// own firmware - so there is none, every build must set its own.
static_assert(sizeof(CONFIG_VESEMIR_ADMIN_PASSWORD) > 1,
              "Set the web admin password: idf.py menuconfig -> Vesemir lamp -> Web admin password");

void setup_auth() {
  const std::string user = CONFIG_VESEMIR_ADMIN_USER;
  const std::string pass = CONFIG_VESEMIR_ADMIN_PASSWORD;
  const std::string plain = user + ":" + pass;
  unsigned char out[200];
  size_t olen = 0;
  if (mbedtls_base64_encode(out, sizeof(out), &olen, reinterpret_cast<const unsigned char*>(plain.data()),
                            plain.size()) == 0) {
    s_expected_auth = "Basic " + std::string(reinterpret_cast<char*>(out), olen);
  }
}

void reg(const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
  httpd_uri_t u = {};
  u.uri = uri;
  u.method = method;
  u.handler = handler;
  ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &u));
}

}  // namespace

namespace web_server {

void start() {
  mount_fs();
  setup_auth();

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.max_uri_handlers = 20;
  cfg.stack_size = 8192;
  cfg.lru_purge_enable = true;
  cfg.recv_wait_timeout = 10;
  cfg.send_wait_timeout = 10;
  cfg.core_id = 0;

  ESP_ERROR_CHECK(httpd_start(&s_server, &cfg));

  reg("/", HTTP_GET, index_get);
  reg("/index.html", HTTP_GET, index_get);
  reg("/ota", HTTP_GET, ota_get);
  reg("/favicon.ico", HTTP_GET, favicon_get);
  reg("/state", HTTP_GET, state_get);
  reg("/setmode", HTTP_POST, setmode_post);
  reg("/preset", HTTP_POST, preset_post);
  reg("/toggleled", HTTP_POST, toggleled_post);
  reg("/saveled", HTTP_POST, saveled_post);
  reg("/savewifi", HTTP_POST, savewifi_post);
  reg("/savemqtt", HTTP_POST, savemqtt_post);
  reg("/savesettings", HTTP_POST, savesettings_post);
  reg("/update", HTTP_POST, update_post);
  reg("/uploadindex", HTTP_POST, uploadindex_post);
  httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found);

  ESP_LOGI(TAG, "HTTP server started");
}

}  // namespace web_server
