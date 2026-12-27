/* Shim for espOS's espos_sk.h, the SignalK client component. The widget
 * factory asks it for the discovered server when a stream widget has no
 * host of its own. There is no SignalK client in the preview, so the
 * stub answers "not found" and the stream code takes its no-server path
 * (which never runs here anyway: the designer previews stream widgets
 * as static labels). notifications_registry.cpp subscribes through it on
 * the panel; here the page feeds the registry (jlp_set_notifications) and
 * the subscription is refused. Only what those two touch is declared. */
#pragma once
#include <cstdint>

#include "esp_err.h"

#define ESPOS_SK_HOST_MAX 64
#define ESPOS_SK_SELF_MAX 64

typedef struct {
  char host[ESPOS_SK_HOST_MAX]; /* IPv4 dotted or hostname */
  uint16_t port;
  char self[ESPOS_SK_SELF_MAX];
} espos_sk_server_t;

typedef struct {
  const char* path;
  const char* value_json; /* NULL for a meta update */
} espos_sk_update_t;

typedef void (*espos_sk_update_cb_t)(const espos_sk_update_t* update, void* arg);

extern "C" {
/** Returns a handle, or a negative error; the shim always refuses. */
int espos_sk_subscribe(const char* pattern, int period_ms,
                       espos_sk_update_cb_t cb, void* arg);

/** Copy the current server; ESP_ERR_NOT_FOUND if none. */
esp_err_t espos_sk_get_server(espos_sk_server_t* out);
}
