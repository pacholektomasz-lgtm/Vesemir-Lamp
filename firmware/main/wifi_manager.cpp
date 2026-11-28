#include "wifi_manager.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "app_state.h"
#include "captive_dns.h"
#include "dhcpserver/dhcpserver.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_control.h"
#include "sdkconfig.h"
#include "util.h"

static const char* TAG = "wifi";

namespace {

constexpr int64_t kSec = 1000 * 1000;
constexpr int64_t kApOffAfterStableUs = 60 * kSec;
constexpr int64_t kScanCacheUs = 60 * kSec;
// A scan takes the radio off the AP channel for ~1-2 s. Start it a moment
// after the page request, so it does not disturb loading the page itself.
constexpr int64_t kScanDelayUs = 2 * kSec;
constexpr size_t kMaxScanResults = 20;

esp_netif_t* s_sta_netif = nullptr;
esp_netif_t* s_ap_netif = nullptr;
SemaphoreHandle_t s_mutex = nullptr;

bool s_has_credentials = false;
std::atomic<bool> s_connected{false};
std::atomic<bool> s_connecting{false};
std::atomic<bool> s_ap_active{false};
std::atomic<bool> s_scan_requested{false};
std::atomic<int64_t> s_scan_requested_at{0};
std::atomic<bool> s_scanning{false};
std::atomic<int64_t> s_connected_since{0};
std::atomic<int64_t> s_disconnected_since{0};
bool s_blinked_once = false;

std::vector<wifi_manager::Network> s_networks;  // guarded by s_mutex
int64_t s_networks_time = -kScanCacheUs;        // guarded by s_mutex

int64_t now_us() { return esp_timer_get_time(); }

// Make the AP's DHCP server hand out 192.168.4.1 as DNS and start the
// captive DNS, so phones keep the connection and show the portal.
void setup_captive_portal() {
  esp_netif_ip_info_t ip = {};
  esp_netif_get_ip_info(s_ap_netif, &ip);

  esp_netif_dhcps_stop(s_ap_netif);
  esp_netif_dns_info_t dns = {};
  dns.ip.type = ESP_IPADDR_TYPE_V4;
  dns.ip.u_addr.ip4.addr = ip.ip.addr;
  esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
  dhcps_offer_t offer_dns = OFFER_DNS;
  esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns,
                         sizeof(offer_dns));
  esp_netif_dhcps_start(s_ap_netif);

  captive_dns::start(ip.ip.addr);
}

void enable_ap() {
  if (s_ap_active) return;

  wifi_config_t ap = {};
  const char* ssid = CONFIG_VESEMIR_AP_SSID;
  const char* pass = CONFIG_VESEMIR_AP_PASSWORD;
  std::strncpy(reinterpret_cast<char*>(ap.ap.ssid), ssid, sizeof(ap.ap.ssid) - 1);
  ap.ap.ssid_len = std::strlen(ssid);
  ap.ap.channel = 1;
  ap.ap.max_connection = 4;
  if (std::strlen(pass) >= 8) {
    std::strncpy(reinterpret_cast<char*>(ap.ap.password), pass, sizeof(ap.ap.password) - 1);
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    ESP_LOGW(TAG, "AP password shorter than 8 characters - starting an OPEN access point");
    ap.ap.authmode = WIFI_AUTH_OPEN;
  }

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
  s_ap_active = true;
  ESP_LOGW(TAG, "Setup AP '%s' started, open http://%s/", ssid, CONFIG_VESEMIR_AP_IP);
}

void disable_ap() {
  if (!s_ap_active) return;
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  s_ap_active = false;
  ESP_LOGI(TAG, "Setup AP stopped (STA connection is stable)");
}

void handle_scan_done() {
  uint16_t count = kMaxScanResults;
  std::vector<wifi_ap_record_t> recs(kMaxScanResults);
  if (esp_wifi_scan_get_ap_records(&count, recs.data()) != ESP_OK) count = 0;

  std::vector<wifi_manager::Network> list;
  for (uint16_t i = 0; i < count; i++) {
    std::string ssid(reinterpret_cast<const char*>(recs[i].ssid));
    if (ssid.empty()) continue;
    auto dup = std::find_if(list.begin(), list.end(), [&](const auto& n) { return n.ssid == ssid; });
    if (dup != list.end()) continue;  // same SSID from several APs: keep the strongest (sorted by RSSI)
    list.push_back({ssid, recs[i].rssi, recs[i].authmode != WIFI_AUTH_OPEN});
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  s_networks = std::move(list);
  s_networks_time = now_us();
  xSemaphoreGive(s_mutex);
  s_scanning = false;
  ESP_LOGI(TAG, "Scan done, %u networks", static_cast<unsigned>(count));
}

// ---- events --------------------------------------------------------------
// The handler runs in the system event task ("sys_evt"), which has a small
// stack and is shared with the whole network stack. It must only record what
// happened; all real work (logging, scan processing, DHCP/DNS setup, LED
// blinks) is done by the supervisor task. Doing it here overflowed sys_evt
// and corrupted memory -> boot loop.

TaskHandle_t s_supervisor = nullptr;
std::atomic<bool> s_ev_got_ip{false};
std::atomic<uint32_t> s_ev_ip{0};
std::atomic<bool> s_ev_scan_done{false};
std::atomic<bool> s_ev_ap_start{false};
std::atomic<bool> s_ev_ap_client{false};
std::atomic<int> s_ev_disconnect_reason{-1};

void wake_supervisor() {
  if (s_supervisor) xTaskNotifyGive(s_supervisor);
}

void event_handler(void*, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT) {
    switch (id) {
      case WIFI_EVENT_STA_DISCONNECTED: {
        auto* ev = static_cast<wifi_event_sta_disconnected_t*>(data);
        if (s_connected) {
          s_disconnected_since = now_us();
          s_ev_disconnect_reason = ev->reason;
        }
        s_connected = false;
        s_connecting = false;
        break;
      }
      case WIFI_EVENT_SCAN_DONE:
        s_ev_scan_done = true;
        break;
      case WIFI_EVENT_AP_START:
        s_ev_ap_start = true;
        break;
      case WIFI_EVENT_AP_STACONNECTED:
        s_ev_ap_client = true;
        break;
      default:
        return;
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    auto* ev = static_cast<ip_event_got_ip_t*>(data);
    s_ev_ip = ev->ip_info.ip.addr;
    s_connected = true;
    s_connecting = false;
    s_connected_since = now_us();
    s_ev_got_ip = true;
  }
  wake_supervisor();
}

void process_events() {
  if (s_ev_got_ip.exchange(false)) {
    esp_ip4_addr_t ip = {s_ev_ip.load()};
    ESP_LOGI(TAG, "Connected, IP " IPSTR, IP2STR(&ip));
    if (!s_blinked_once) {
      s_blinked_once = true;
      led_control::blink(0, 255, 0, 5);
    }
  }
  const int reason = s_ev_disconnect_reason.exchange(-1);
  if (reason >= 0) ESP_LOGW(TAG, "Disconnected (reason %d)", reason);
  if (s_ev_ap_start.exchange(false)) setup_captive_portal();
  if (s_ev_ap_client.exchange(false)) ESP_LOGI(TAG, "Client connected to setup AP");
  if (s_ev_scan_done.exchange(false)) handle_scan_done();
}

void supervisor_task(void*) {
  int64_t next_attempt = 0;
  int64_t backoff = 2 * kSec;
  bool failure_signalled = false;
  int64_t scan_started = 0;
  s_disconnected_since = now_us();

  for (;;) {
    process_events();
    const int64_t now = now_us();

    if (s_has_credentials && !s_connected) {
      if (!s_connecting && !s_scanning && now >= next_attempt) {
        // While the AP is up, connection attempts make the radio hop channels
        // and disturb AP clients - retry less often.
        const int64_t min_backoff = s_ap_active ? 15 * kSec : 2 * kSec;
        backoff = std::max(backoff, min_backoff);
        esp_err_t err = esp_wifi_connect();
        if (err == ESP_OK) {
          s_connecting = true;
        } else {
          ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
        }
        next_attempt = now + backoff;
        backoff = std::min<int64_t>(backoff * 2, 30 * kSec);
      }
      // A connect attempt that never reports back
      if (s_connecting && now > next_attempt + 15 * kSec) s_connecting = false;

      if (!s_ap_active && now - s_disconnected_since >= CONFIG_VESEMIR_STA_CONNECT_TIMEOUT_S * kSec) {
        ESP_LOGW(TAG, "No WiFi for %d s, starting setup AP (credentials are kept)",
                 CONFIG_VESEMIR_STA_CONNECT_TIMEOUT_S);
        enable_ap();
        if (!failure_signalled) {
          failure_signalled = true;
          led_control::blink(255, 0, 0, 5);
        }
      }
    }

    if (s_connected) {
      backoff = 2 * kSec;
      failure_signalled = false;
      if (s_ap_active && now - s_connected_since >= kApOffAfterStableUs) {
        wifi_sta_list_t clients = {};
        if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num == 0) disable_ap();
      }
    }

    if (s_scan_requested && !s_connecting && !s_scanning && now - s_scan_requested_at >= kScanDelayUs) {
      s_scan_requested = false;
      if (esp_wifi_scan_start(nullptr, false) == ESP_OK) {
        s_scanning = true;
        scan_started = now;
      }
    }
    // SCAN_DONE never arrived (scan aborted) - do not block connecting forever
    if (s_scanning && now - scan_started > 15 * kSec) s_scanning = false;

    // Sleep until the next tick or until the event handler wakes us up
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
  }
}

std::string ip_of(esp_netif_t* netif) {
  esp_netif_ip_info_t info = {};
  if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) return "";
  char buf[16];
  esp_ip4addr_ntoa(&info.ip, buf, sizeof(buf));
  return buf;
}

}  // namespace

namespace wifi_manager {

void start() {
  s_mutex = xSemaphoreCreateMutex();
  configASSERT(s_mutex);

  ESP_ERROR_CHECK(esp_netif_init());
  s_sta_netif = esp_netif_create_default_wifi_sta();
  s_ap_netif = esp_netif_create_default_wifi_ap();

  // Static address of the setup AP (default of esp-netif would be 192.168.4.1)
  esp_netif_ip_info_t ap_ip = {};
  if (esp_netif_str_to_ip4(CONFIG_VESEMIR_AP_IP, &ap_ip.ip) == ESP_OK) {
    ap_ip.gw = ap_ip.ip;
    esp_netif_set_ip4_addr(&ap_ip.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(s_ap_netif);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_ap_netif, &ap_ip));
    esp_netif_dhcps_start(s_ap_netif);
  } else {
    ESP_LOGE(TAG, "Invalid CONFIG_VESEMIR_AP_IP '%s', using default", CONFIG_VESEMIR_AP_IP);
  }

  const DeviceConfig cfg = app_state::config();
  s_has_credentials = !cfg.wifi_ssid.empty();

  std::string hostname = util::sanitized_id(cfg.device_name);
  std::replace(hostname.begin(), hostname.end(), '_', '-');
  if (hostname.size() > 31) hostname.resize(31);
  esp_netif_set_hostname(s_sta_netif, hostname.c_str());

  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  // credentials live in our own NVS namespace

  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, nullptr));

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

  uint8_t mac[6];
  if (!cfg.custom_mac.empty() && util::mac_parse(cfg.custom_mac, mac)) {
    esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, mac);
    if (err == ESP_OK) {
      ESP_LOGI(TAG, "Custom STA MAC %s", cfg.custom_mac.c_str());
    } else {
      ESP_LOGE(TAG, "Custom MAC %s rejected: %s", cfg.custom_mac.c_str(), esp_err_to_name(err));
    }
  }

  if (s_has_credentials) {
    wifi_config_t sta = {};
    std::strncpy(reinterpret_cast<char*>(sta.sta.ssid), cfg.wifi_ssid.c_str(), sizeof(sta.sta.ssid) - 1);
    std::strncpy(reinterpret_cast<char*>(sta.sta.password), cfg.wifi_pass.c_str(), sizeof(sta.sta.password) - 1);
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta.sta.threshold.authmode = cfg.wifi_pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA_PSK;
    sta.sta.pmf_cfg.capable = true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_LOGI(TAG, "Connecting to '%s'", cfg.wifi_ssid.c_str());
  } else {
    ESP_LOGW(TAG, "No saved WiFi credentials");
  }

  ESP_ERROR_CHECK(esp_wifi_start());
  if (!s_has_credentials) enable_ap();

  s_scan_requested = true;  // fill the network list for the web UI
  xTaskCreatePinnedToCore(supervisor_task, "wifi_sup", 6144, nullptr, 4, &s_supervisor, 0);
}

Status status() {
  Status st;
  st.sta_connected = s_connected;
  st.ap_active = s_ap_active;
  st.sta_ip = s_connected ? ip_of(s_sta_netif) : "";
  st.ap_ip = s_ap_active ? ip_of(s_ap_netif) : "";
  wifi_ap_record_t ap = {};
  if (s_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) st.rssi = ap.rssi;
  return st;
}

std::vector<Network> networks() {
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  std::vector<Network> copy = s_networks;
  const bool stale = now_us() - s_networks_time > kScanCacheUs;
  xSemaphoreGive(s_mutex);
  if (stale && !s_scan_requested) {
    s_scan_requested_at = now_us();
    s_scan_requested = true;
  }
  return copy;
}

}  // namespace wifi_manager
