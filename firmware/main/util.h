#pragma once

#include <cstdint>
#include <string>

namespace util {

uint8_t clamp_byte(long value);
long to_int(const std::string& s);            // like Arduino String::toInt(): leading int or 0

std::string trim(const std::string& s);
std::string to_upper(std::string s);
std::string to_lower(std::string s);
bool iequals(const std::string& a, const std::string& b);
bool starts_with(const std::string& s, const std::string& prefix);

// "aa-bb:cc..." -> "AA:BB:CC:DD:EE:FF", or "" if not 12 hex digits / multicast.
std::string normalize_mac(const std::string& value);
bool mac_parse(const std::string& value, uint8_t out[6]);
std::string mac_to_string(const uint8_t mac[6]);

// Lowercase id usable in MQTT topics / HA ids, never empty.
std::string sanitized_id(const std::string& value);

std::string html_escape(const std::string& s);
std::string json_escape(const std::string& s);
std::string url_decode(const std::string& s);

}  // namespace util
