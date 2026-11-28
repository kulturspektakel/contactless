#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int i2c_port_t;
typedef uint32_t TickType_t;
typedef uint32_t EventBits_t;
typedef void *EventGroupHandle_t;
typedef int esp_err_t;
typedef uint32_t nvs_handle_t;

#define ESP_OK 0
#define NVS_READONLY 0
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOG_BUFFER_HEX(...) ((void)0)

void esp_fill_random(void *buf, size_t len);
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length);
void nvs_close(nvs_handle_t handle);
const char *esp_err_to_name(esp_err_t err);

// Same convention as the ESP32 ROM function (esp_rom_crc.h): the value is
// inverted on entry and on exit, so crc32_le(0, ...) is the standard CRC-32.
static inline uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len) {
  crc = ~crc;
  for (uint32_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
    }
  }
  return ~crc;
}
