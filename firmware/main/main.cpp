// Vesemir lamp - ESP-IDF / FreeRTOS port of VesemirOTAv5 (Arduino).
//
// Tasks (core, priority):
//   led        (1, 5)  - only owner of the WS2812 strip, renders effects/blinks
//   wifi_sup   (0, 4)  - WiFi supervisor: reconnect, setup AP, scanning
//   httpd      (0, 5)  - esp_http_server (web UI, REST, OTA)
//   mqtt_task  (-, 5)  - esp-mqtt client
//   console    (-, 2)  - serial commands
//   Tmr Svc            - debounced NVS write of the LED state
// Shared state lives in app_state (mutex protected).

#include "app_state.h"
#include "console.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_control.h"
#include "mqtt_manager.h"
#include "storage.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char* TAG = "main";

// With CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE a freshly OTA-flashed image boots
// in "pending verify" state. It is confirmed only after it has been running
// for kConfirmAfterMs: a firmware that crashes or boot-loops earlier is never
// confirmed, and on the next reset the bootloader returns to the previous one.
// (Confirming right after start-up, as before, let a boot loop slip through.)
static constexpr uint32_t kConfirmAfterMs = 60 * 1000;

static void confirm_running_image() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
    ESP_LOGW(TAG, "New firmware ran %u s without problems - confirmed, rollback cancelled",
             static_cast<unsigned>(kConfirmAfterMs / 1000));
    esp_ota_mark_app_valid_cancel_rollback();
  }
}

extern "C" void app_main(void) {
  ESP_LOGI(TAG, "=== Vesemir boot ===");

  storage::init();
  app_state::init();
  ESP_ERROR_CHECK(esp_event_loop_create_default());

  led_control::start();   // shows the stored colour/effect right away
  wifi_manager::start();
  mqtt_manager::start();
  web_server::start();

  console::start();
  console::print_status();
  console::print_help();

  vTaskDelay(pdMS_TO_TICKS(kConfirmAfterMs));
  confirm_running_image();
}
