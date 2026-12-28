/* Shim for ESP-IDF's esp_log.h: the firmware's registries and overlays log
 * what they do, which the page has no use for. The arguments stay checked. */
#pragma once
#include <cstdio>

#define JLP_SHIM_LOG(tag, ...)                    \
  do {                                            \
    if (false) {                                  \
      (void)(tag);                                \
      std::printf(__VA_ARGS__);                   \
    }                                             \
  } while (0)

#define ESP_LOGE(tag, ...) JLP_SHIM_LOG(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) JLP_SHIM_LOG(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) JLP_SHIM_LOG(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) JLP_SHIM_LOG(tag, __VA_ARGS__)
