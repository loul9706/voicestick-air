#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
    uint8_t channel;
} wifi_scan_entry_t;

typedef struct {
    bool connected;
    bool connecting;
    char ssid[33];
    char ip[16];
    int8_t rssi;
} wifi_manager_status_t;

/* States: connecting, connected, failed, disconnected, forgotten, save_failed.
 * error_code is meaningful for failed and save_failed. */
typedef void (*wifi_manager_event_cb_t)(const char *state, const char *ssid,
                                        const char *ip, const char *error_code);

esp_err_t wifi_manager_init(void);
bool wifi_manager_ready(void);
/* true = WIFI_PS_NONE (low latency, high power; use during WiFi OTA),
 * false = WIFI_PS_MIN_MODEM (power saving). */
esp_err_t wifi_manager_set_low_latency(bool enable);
esp_err_t wifi_manager_scan(wifi_scan_entry_t *out, size_t max, size_t *count);
esp_err_t wifi_manager_connect(const char *ssid, const char *password);
size_t wifi_manager_saved(char (*names)[33], size_t capacity);
esp_err_t wifi_manager_saved_action(const char *ssid, bool forget);
esp_err_t wifi_manager_disconnect(void);
void wifi_manager_get_status(wifi_manager_status_t *out);
void wifi_manager_set_event_callback(wifi_manager_event_cb_t cb);

#ifdef __cplusplus
}
#endif
