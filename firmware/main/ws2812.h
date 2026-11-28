#pragma once

// Minimal WS2812 (GRB) driver on the ESP-IDF RMT TX driver.
// Not thread-safe: only the LED task may use it.

#include <cstddef>
#include <cstdint>

#include "driver/rmt_tx.h"

class Ws2812 {
 public:
  Ws2812(int gpio, size_t count);
  ~Ws2812() = default;

  esp_err_t begin();
  size_t count() const { return count_; }

  void set(size_t index, uint8_t r, uint8_t g, uint8_t b);
  void fill(uint8_t r, uint8_t g, uint8_t b);
  esp_err_t show();

 private:
  static size_t encode_cb(const void* data, size_t data_size, size_t symbols_written,
                          size_t symbols_free, rmt_symbol_word_t* symbols, bool* done, void* arg);

  int gpio_;
  size_t count_;
  uint8_t* pixels_ = nullptr;  // GRB
  rmt_channel_handle_t channel_ = nullptr;
  rmt_encoder_handle_t encoder_ = nullptr;
};
