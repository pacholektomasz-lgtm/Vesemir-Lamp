#pragma once

// WiFi supervisor.
//
// Differences to the Arduino version:
//  * saved credentials are never erased because the router was unreachable
//    at boot (power cut -> lamp used to forget WiFi forever),
//  * STA keeps reconnecting with back-off; if there is no connection for
//    CONFIG_VESEMIR_STA_CONNECT_TIMEOUT_S the setup AP is started *in parallel*
//    (AP+STA), and it is switched off again once STA is stable and no client
//    is connected to the AP,
//  * the setup AP uses CONFIG_VESEMIR_AP_IP (default 192.168.0.1; the old
//    192.16.0.1 was a public address range) and acts as a captive portal,
//  * network scanning is asynchronous, the HTTP server only reads the cache.

#include <cstdint>
#include <string>
#include <vector>

namespace wifi_manager {

struct Status {
  bool sta_connected = false;
  bool ap_active = false;
  std::string sta_ip;
  std::string ap_ip;
  int rssi = 0;
};

struct Network {
  std::string ssid;
  int rssi;
  bool secure;
};

void start();
Status status();

// Cached scan results; starts a new background scan if the cache is older than ~20 s.
std::vector<Network> networks();

}  // namespace wifi_manager
