#pragma once

// Minimal DNS server for the setup AP ("captive portal"): every A query is
// answered with the AP address. Without it phones mark the AP as "no
// internet" and send traffic over mobile data, so http://192.168.4.1 never
// reaches the lamp. With it Android/iOS show "Sign in to network" and open
// the lamp page automatically.

#include <cstdint>

namespace captive_dns {

void start(uint32_t ap_ip_network_order);  // starts the UDP:53 task once

}  // namespace captive_dns
