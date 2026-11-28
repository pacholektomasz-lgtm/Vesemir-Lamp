#include "captive_dns.h"

#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char* TAG = "dns";

namespace {

uint32_t s_ip = 0;
bool s_started = false;

void dns_task(void*) {
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    ESP_LOGE(TAG, "socket failed");
    vTaskDelete(nullptr);
    return;
  }
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(53);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    ESP_LOGE(TAG, "bind :53 failed");
    close(sock);
    vTaskDelete(nullptr);
    return;
  }
  ESP_LOGI(TAG, "Captive DNS running");

  uint8_t buf[512];
  for (;;) {
    sockaddr_in from = {};
    socklen_t from_len = sizeof(from);
    int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, reinterpret_cast<sockaddr*>(&from), &from_len);
    if (len < 12) continue;

    const uint16_t qdcount = (buf[4] << 8) | buf[5];
    if ((buf[2] & 0x80) || qdcount != 1) continue;  // not a standard single-question query

    // Walk the question name to find QTYPE
    int pos = 12;
    while (pos < len && buf[pos] != 0) pos += buf[pos] + 1;
    if (pos + 5 > len) continue;
    const uint16_t qtype = (buf[pos + 1] << 8) | buf[pos + 2];
    const int question_end = pos + 5;

    buf[2] = 0x84 | (buf[2] & 0x01);  // QR=1, AA=1, keep RD
    buf[3] = 0x80;                    // RA=1, RCODE=0
    buf[6] = 0; buf[7] = 0;           // ANCOUNT
    buf[8] = 0; buf[9] = 0;           // NSCOUNT
    buf[10] = 0; buf[11] = 0;         // ARCOUNT
    int out = question_end;

    if (qtype == 1 /* A */ || qtype == 255 /* ANY */) {
      buf[7] = 1;
      const uint8_t answer[] = {
          0xC0, 0x0C,              // pointer to the name in the question
          0x00, 0x01, 0x00, 0x01,  // type A, class IN
          0x00, 0x00, 0x00, 0x3C,  // TTL 60 s
          0x00, 0x04,              // RDLENGTH
      };
      std::memcpy(buf + out, answer, sizeof(answer));
      out += sizeof(answer);
      std::memcpy(buf + out, &s_ip, 4);  // already network order
      out += 4;
    }
    // Other types (AAAA, HTTPS...) get an empty answer -> clients fall back to IPv4.
    sendto(sock, buf, out, 0, reinterpret_cast<sockaddr*>(&from), from_len);
  }
}

}  // namespace

namespace captive_dns {

void start(uint32_t ap_ip_network_order) {
  s_ip = ap_ip_network_order;
  if (s_started) return;
  s_started = true;
  xTaskCreatePinnedToCore(dns_task, "dns", 3072, nullptr, 3, nullptr, 0);
}

}  // namespace captive_dns
