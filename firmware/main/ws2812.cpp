#include "ws2812.h"

#include <cstdlib>
#include <cstring>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char* TAG = "ws2812";

static constexpr uint32_t kResolutionHz = 10 * 1000 * 1000;  // 1 tick = 0.1 us

static rmt_symbol_word_t make_symbol(uint32_t level0, uint32_t ticks0, uint32_t level1, uint32_t ticks1) {
  rmt_symbol_word_t s;
  s.level0 = level0;
  s.duration0 = ticks0;
  s.level1 = level1;
  s.duration1 = ticks1;
  return s;
}

// WS2812 timing: 0 = 0.3us high / 0.9us low, 1 = 0.9us high / 0.3us low,
// reset >= 50us low.
static const rmt_symbol_word_t kBit0 = make_symbol(1, 3, 0, 9);
static const rmt_symbol_word_t kBit1 = make_symbol(1, 9, 0, 3);
static const rmt_symbol_word_t kReset = make_symbol(0, 250, 0, 250);

Ws2812::Ws2812(int gpio, size_t count) : gpio_(gpio), count_(count) {}

esp_err_t Ws2812::begin() {
  pixels_ = static_cast<uint8_t*>(calloc(count_ * 3, 1));
  ESP_RETURN_ON_FALSE(pixels_, ESP_ERR_NO_MEM, TAG, "no memory for pixel buffer");

  rmt_tx_channel_config_t ch_cfg = {};
  ch_cfg.clk_src = RMT_CLK_SRC_DEFAULT;
  ch_cfg.gpio_num = static_cast<gpio_num_t>(gpio_);
  ch_cfg.mem_block_symbols = 64;
  ch_cfg.resolution_hz = kResolutionHz;
  ch_cfg.trans_queue_depth = 4;
  ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&ch_cfg, &channel_), TAG, "rmt_new_tx_channel");

  rmt_simple_encoder_config_t enc_cfg = {};
  enc_cfg.callback = encode_cb;
  enc_cfg.arg = this;
  enc_cfg.min_chunk_size = 8;
  ESP_RETURN_ON_ERROR(rmt_new_simple_encoder(&enc_cfg, &encoder_), TAG, "rmt_new_simple_encoder");

  ESP_RETURN_ON_ERROR(rmt_enable(channel_), TAG, "rmt_enable");
  ESP_LOGI(TAG, "%u LEDs on GPIO %d", static_cast<unsigned>(count_), gpio_);
  return ESP_OK;
}

void Ws2812::set(size_t index, uint8_t r, uint8_t g, uint8_t b) {
  if (!pixels_ || index >= count_) return;
  pixels_[index * 3 + 0] = g;
  pixels_[index * 3 + 1] = r;
  pixels_[index * 3 + 2] = b;
}

void Ws2812::fill(uint8_t r, uint8_t g, uint8_t b) {
  for (size_t i = 0; i < count_; i++) set(i, r, g, b);
}

esp_err_t Ws2812::show() {
  if (!channel_) return ESP_ERR_INVALID_STATE;
  rmt_transmit_config_t tx_cfg = {};
  tx_cfg.loop_count = 0;
  ESP_RETURN_ON_ERROR(rmt_transmit(channel_, encoder_, pixels_, count_ * 3, &tx_cfg), TAG, "rmt_transmit");
  return rmt_tx_wait_all_done(channel_, pdMS_TO_TICKS(100));
}

size_t Ws2812::encode_cb(const void* data, size_t data_size, size_t symbols_written,
                         size_t symbols_free, rmt_symbol_word_t* symbols, bool* done, void*) {
  if (symbols_free < 8) return 0;

  const size_t pos = symbols_written / 8;
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  if (pos < data_size) {
    size_t n = 0;
    for (uint8_t mask = 0x80; mask != 0; mask >>= 1) {
      symbols[n++] = (bytes[pos] & mask) ? kBit1 : kBit0;
    }
    return n;
  }

  symbols[0] = kReset;
  *done = true;
  return 1;
}
