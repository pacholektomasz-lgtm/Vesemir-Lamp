#include "console.h"

#include <cstdio>
#include <string>

#include "app_state.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_manager.h"
#include "sdkconfig.h"
#include "util.h"
#include "wifi_manager.h"

#if CONFIG_ESP_CONSOLE_UART
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif

namespace {

void set_preset(uint8_t r, uint8_t g, uint8_t b) {
  app_state::update_led([=](LedState& s) {
    s.r = r; s.g = g; s.b = b;
    s.enabled = true;
    s.mode = LedMode::Static;
  }, ChangeSource::Console);
}

struct Preset {
  const char* name;
  uint8_t r, g, b;
};

constexpr Preset kPresets[] = {
    {"red", 255, 0, 0},     {"yellow", 255, 200, 0}, {"orange", 255, 90, 0},
    {"pink", 255, 20, 147}, {"green", 0, 255, 0},    {"blue", 0, 90, 255},
};

void handle_line(const std::string& raw) {
  const std::string line = util::trim(raw);
  if (line.empty()) return;
  const std::string lower = util::to_lower(line);

  if (lower == "help") return console::print_help();
  if (lower == "status") return console::print_status();

  if (lower == "on" || lower == "off") {
    const bool on = lower == "on";
    app_state::update_led([on](LedState& s) { s.enabled = on; }, ChangeSource::Console);
    std::printf("LED %s\n", on ? "ON" : "OFF");
    return;
  }

  LedMode mode;
  if (led_mode_try_parse(lower, &mode)) {
    app_state::update_led([mode](LedState& s) {
      s.mode = mode;
      if (mode != LedMode::Static) s.enabled = true;
    }, ChangeSource::Console);
    std::printf("Mode set: %s\n", led_mode_name(mode));
    return;
  }

  for (const auto& p : kPresets) {
    if (lower == p.name) {
      set_preset(p.r, p.g, p.b);
      std::printf("Preset: %s\n", util::to_upper(p.name).c_str());
      return;
    }
  }

  if (util::starts_with(lower, "brightness ")) {
    const uint8_t br = util::clamp_byte(util::to_int(lower.substr(11)));
    app_state::update_led([br](LedState& s) { s.brightness = br; }, ChangeSource::Console);
    std::printf("Brightness set: %u\n", br);
    return;
  }

  if (util::starts_with(lower, "color ")) {
    int r, g, b;
    if (std::sscanf(lower.c_str() + 6, "%d %d %d", &r, &g, &b) != 3) {
      std::printf("Invalid color format. Use: color R G B\n");
      return;
    }
    set_preset(util::clamp_byte(r), util::clamp_byte(g), util::clamp_byte(b));
    std::printf("Color set: %u,%u,%u\n", util::clamp_byte(r), util::clamp_byte(g), util::clamp_byte(b));
    return;
  }

  if (lower == "reboot" || lower == "restart") {
    std::printf("Restarting...\n");
    app_state::flush_led();
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
  }

  if (lower == "tasks") {
    std::printf("Free heap: %u, min ever: %u\n",
                static_cast<unsigned>(esp_get_free_heap_size()),
                static_cast<unsigned>(esp_get_minimum_free_heap_size()));
    std::printf("Stack never used (bytes):\n");
    static const char* const kTasks[] = {"sys_evt", "wifi_sup", "led", "httpd", "mqtt_task",
                                         "console", "Tmr Svc", "dns", "tiT", "main"};
    for (const char* name : kTasks) {
      TaskHandle_t h = xTaskGetHandle(name);
      if (h) std::printf("  %-10s %5u\n", name, static_cast<unsigned>(uxTaskGetStackHighWaterMark(h)));
    }
    return;
  }

  std::printf("Unknown command: %s\nType 'help' for command list.\n", line.c_str());
}

void console_task(void*) {
  std::string line;
  for (;;) {
    int c = std::fgetc(stdin);
    if (c == EOF) {
      std::clearerr(stdin);
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if (c == '\r' || c == '\n') {
      std::fputc('\n', stdout);
      handle_line(line);
      line.clear();
      continue;
    }
    if (c == 0x08 || c == 0x7f) {  // backspace
      if (!line.empty()) {
        line.pop_back();
        std::fputs("\b \b", stdout);
      }
      continue;
    }
    if (line.size() < 120) {
      line += static_cast<char>(c);
      std::fputc(c, stdout);  // echo
    }
  }
}

void install_driver() {
#if CONFIG_ESP_CONSOLE_UART
  // Blocking reads through the UART driver instead of polling the ROM FIFO
  uart_driver_install(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), 256, 0, 0, nullptr, 0);
  uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  usb_serial_jtag_driver_install(&cfg);
  usb_serial_jtag_vfs_use_driver();
#endif
  std::setvbuf(stdin, nullptr, _IONBF, 0);
  std::setvbuf(stdout, nullptr, _IONBF, 0);
}

}  // namespace

namespace console {

void print_help() {
  std::printf(
      "\n=== Vesemir serial control ===\n"
      "Commands:\n"
      "  help | status | reboot | tasks\n"
      "  on | off\n"
      "  static | fire | slow_fire | rainbow | rolling_yellow | random_green\n"
      "  red | yellow | orange | pink | green | blue\n"
      "  color R G B\n"
      "  brightness N     (0-255)\n"
      "Examples:\n"
      "  fire\n"
      "  color 255 80 0\n"
      "  brightness 120\n\n");
}

void print_status() {
  const DeviceConfig cfg = app_state::config();
  const LedState s = app_state::led();
  const wifi_manager::Status ws = wifi_manager::status();
  const esp_app_desc_t* d = esp_app_get_description();

  std::printf("\n=== Vesemir status ===\n");
  std::printf("Device name: %s\n", cfg.device_name.c_str());
  std::printf("MAC:         %s%s\n", app_state::effective_mac().c_str(), cfg.custom_mac.empty() ? " (factory)" : " (custom)");
  std::printf("Build:       %s %s (%s, IDF %s)\n", d->date, d->time, d->version, d->idf_ver);
  std::printf("Uptime:      %lld s\n", esp_timer_get_time() / 1000000);
  std::printf("WiFi STA:    %s %s", ws.sta_connected ? "connected" : "not connected", ws.sta_ip.c_str());
  if (ws.sta_connected) std::printf(" (%d dBm)", ws.rssi);
  std::printf("\nSetup AP:    %s %s\n", ws.ap_active ? "active" : "off", ws.ap_ip.c_str());
  std::printf("MQTT:        %s (%s)\n", mqtt_manager::connected() ? "connected" : "offline",
              cfg.mqtt_server.empty() ? "not configured" : cfg.mqtt_server.c_str());
  std::printf("LED power:   %s\n", s.enabled ? "ON" : "OFF");
  std::printf("LED mode:    %s\n", led_mode_name(s.mode));
  std::printf("Color:       %u,%u,%u\n", s.r, s.g, s.b);
  std::printf("Brightness:  %u\n\n", s.brightness);
}

void start() {
  install_driver();
  // 4096 left only ~700 B unused (printf of the status block) - keep headroom
  xTaskCreatePinnedToCore(console_task, "console", 6144, nullptr, 2, nullptr, tskNO_AFFINITY);
}

}  // namespace console
