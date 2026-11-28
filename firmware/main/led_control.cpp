#include "led_control.h"

#include "app_state.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "ws2812.h"

static const char* TAG = "led";

namespace {

constexpr size_t kLedCount = CONFIG_VESEMIR_LED_COUNT;
constexpr TickType_t kBlinkHalfPeriod = pdMS_TO_TICKS(500);

enum class MsgType : uint8_t { StateChanged, Blink };

struct Msg {
  MsgType type;
  uint8_t r, g, b, times;
  bool restart;
};

QueueHandle_t s_queue = nullptr;
Ws2812 s_strip(CONFIG_VESEMIR_LED_GPIO, kLedCount);

uint32_t rnd(uint32_t lo, uint32_t hi) {  // [lo, hi)
  return lo + esp_random() % (hi - lo);
}

uint8_t triangle_wave(uint8_t x) {
  return (x < 128) ? (x * 2) : (255 - ((x - 128) * 2));
}

void color_wheel(uint8_t pos, uint8_t& r, uint8_t& g, uint8_t& b) {
  pos = 255 - pos;
  if (pos < 85) {
    r = 255 - pos * 3; g = 0; b = pos * 3;
  } else if (pos < 170) {
    pos -= 85;
    r = 0; g = pos * 3; b = 255 - pos * 3;
  } else {
    pos -= 170;
    r = pos * 3; g = 255 - pos * 3; b = 0;
  }
}

// ---- effects -------------------------------------------------------------
// Each renderer draws one frame and returns the delay until the next one.

TickType_t render_static(const LedState& s) {
  using led_control::scale;
  s_strip.fill(scale(s.r, s.brightness), scale(s.g, s.brightness), scale(s.b, s.brightness));
  s_strip.show();
  return portMAX_DELAY;  // nothing to animate, sleep until something changes
}

TickType_t render_fire(const LedState& s, bool slow) {
  using led_control::scale;
  for (size_t i = 0; i < kLedCount; i++) {
    bool spark = rnd(0, slow ? 5 : 4) == 0;
    uint8_t flicker = rnd(slow ? 175 : 150, 256);
    uint8_t heat = static_cast<uint16_t>(s.brightness) * flicker / 255;

    uint8_t r = rnd(225, 256);
    uint8_t g = spark ? rnd(150, 235) : rnd(25, 95);
    uint8_t b = spark ? rnd(0, 10) : rnd(0, 4);
    if (slow && !spark) {
      g = rnd(15, 70);
      b = 0;
    }
    s_strip.set(i, scale(r, heat), scale(g, heat), scale(b, heat));
  }
  s_strip.show();
  return pdMS_TO_TICKS(slow ? rnd(120, 230) : rnd(28, 75));
}

TickType_t render_rainbow(const LedState& s, uint8_t& step) {
  using led_control::scale;
  const size_t active = step % kLedCount;
  uint8_t r, g, b;
  color_wheel(static_cast<uint8_t>(step * 32), r, g, b);
  for (size_t i = 0; i < kLedCount; i++) {
    if (i == active) {
      s_strip.set(i, scale(r, s.brightness), scale(g, s.brightness), scale(b, s.brightness));
    } else {
      s_strip.set(i, 0, 0, 0);
    }
  }
  s_strip.show();
  step = (step + 1) % 255;
  return pdMS_TO_TICKS(95);
}

TickType_t render_rolling_yellow(const LedState& s, uint8_t& offset) {
  using led_control::scale;
  const size_t active = offset % kLedCount;
  for (size_t i = 0; i < kLedCount; i++) {
    uint8_t level = 30;
    if (i == active) {
      level = 255;
    } else if (i == (active + kLedCount - 1) % kLedCount || i == (active + 1) % kLedCount) {
      level = 120;
    }
    s_strip.set(i, scale(level, s.brightness), scale(level * 180 / 255, s.brightness), 0);
  }
  s_strip.show();
  offset = (offset + 1) % kLedCount;
  return pdMS_TO_TICKS(120);
}

TickType_t render_green_flow(const LedState& s, uint8_t& offset) {
  using led_control::scale;
  for (size_t i = 0; i < kLedCount; i++) {
    uint8_t wave = triangle_wave(static_cast<uint8_t>(offset + i * 26));
    uint8_t g = 45 + static_cast<uint16_t>(wave) * 210 / 255;
    uint8_t r = static_cast<uint16_t>(wave) * 28 / 255;
    uint8_t b = 4 + static_cast<uint16_t>(255 - wave) * 26 / 255;
    s_strip.set(i, scale(r, s.brightness), scale(g, s.brightness), scale(b, s.brightness));
  }
  s_strip.show();
  offset += 7;
  return pdMS_TO_TICKS(65);
}

// ---- task ----------------------------------------------------------------

void run_blink(const Msg& m) {
  for (uint8_t i = 0; i < m.times; i++) {
    s_strip.fill(m.r, m.g, m.b);
    s_strip.show();
    vTaskDelay(kBlinkHalfPeriod);
    s_strip.fill(0, 0, 0);
    s_strip.show();
    vTaskDelay(kBlinkHalfPeriod);
  }
  if (m.restart) {
    ESP_LOGW(TAG, "Restarting");
    app_state::flush_led();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
  }
}

void led_task(void*) {
  uint8_t rainbow_step = 0;
  uint8_t rolling_offset = 0;
  uint8_t green_offset = 0;
  TickType_t wait = 0;

  for (;;) {
    Msg msg;
    if (xQueueReceive(s_queue, &msg, wait) == pdTRUE) {
      if (msg.type == MsgType::Blink) run_blink(msg);
      // Drain the rest of the queue; the state is re-read below anyway.
      while (xQueueReceive(s_queue, &msg, 0) == pdTRUE) {
        if (msg.type == MsgType::Blink) run_blink(msg);
      }
    }

    const LedState s = app_state::led();
    if (!s.enabled) {
      s_strip.fill(0, 0, 0);
      s_strip.show();
      wait = portMAX_DELAY;
      continue;
    }

    switch (s.mode) {
      case LedMode::Fire: wait = render_fire(s, false); break;
      case LedMode::SlowFire: wait = render_fire(s, true); break;
      case LedMode::Rainbow: wait = render_rainbow(s, rainbow_step); break;
      case LedMode::RollingYellow: wait = render_rolling_yellow(s, rolling_offset); break;
      case LedMode::RandomGreen: wait = render_green_flow(s, green_offset); break;
      case LedMode::Static:
      default: wait = render_static(s); break;
    }
  }
}

void on_state_changed(const LedState&, ChangeSource) {
  Msg m = {MsgType::StateChanged, 0, 0, 0, 0, false};
  // If the queue is full the task is going to re-read the state anyway.
  xQueueSend(s_queue, &m, 0);
}

void send_blink(uint8_t r, uint8_t g, uint8_t b, uint8_t times, bool restart) {
  Msg m = {MsgType::Blink, r, g, b, times, restart};
  TickType_t timeout = restart ? pdMS_TO_TICKS(1000) : 0;
  if (xQueueSend(s_queue, &m, timeout) != pdTRUE && restart) {
    // Never lose a restart request
    app_state::flush_led();
    esp_restart();
  }
}

}  // namespace

namespace led_control {

uint8_t scale(uint8_t c, uint8_t brightness) {
  return static_cast<uint16_t>(c) * brightness / 255;
}

void start() {
  ESP_ERROR_CHECK(s_strip.begin());
  s_queue = xQueueCreate(8, sizeof(Msg));
  configASSERT(s_queue);
  app_state::add_led_listener(on_state_changed);
  xTaskCreatePinnedToCore(led_task, "led", 4096, nullptr, 5, nullptr, 1);
}

void blink(uint8_t r, uint8_t g, uint8_t b, uint8_t times) { send_blink(r, g, b, times, false); }

void blink_and_restart(uint8_t r, uint8_t g, uint8_t b, uint8_t times) {
  send_blink(r, g, b, times, true);
}

}  // namespace led_control
