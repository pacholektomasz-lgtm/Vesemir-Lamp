#pragma once

// NVS persistence. Namespaces and keys are identical to the Arduino
// Preferences version (lamp / wifi / mqtt / settings), so a device migrated
// from VesemirOTAv5 keeps its WiFi, MQTT and LED settings.

#include "app_state.h"

namespace storage {

void init();  // nvs_flash_init()

void load_led(LedState& out);
void save_led(const LedState& state);

void load_config(DeviceConfig& out);
void save_wifi(const std::string& ssid, const std::string& pass);
void save_mqtt(const DeviceConfig& cfg);
void save_identity(const DeviceConfig& cfg);

}  // namespace storage
