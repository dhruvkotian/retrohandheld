#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool active;
    bool sta;
    bool sd_present;
    bool uploading;
    bool to_flash;
    bool last_ok;
    uint32_t received;
    uint32_t total;
    int pct;
    uint32_t generation;
    char ssid[33];
    char password[65];
    char ip[16];
    char filename[128];
    char last_message[160];
} wifi_portal_status_t;

/* Start the embedded HTTP ROM uploader. If a station SSID is configured it
 * joins that network first and falls back to the SoftAP on failure.
 * sd_present selects whether uploads are stored on the microSD card or
 * sparse-packed into the internal flash rom partition. Safe to call again
 * after wifi_portal_stop(). */
bool wifi_portal_start(bool sd_present);

/* Stop the HTTP server and SoftAP (the WiFi stack stays initialised so the
 * portal can be reopened quickly from the menu). */
void wifi_portal_stop(void);

bool wifi_portal_is_active(void);

/* True when station credentials are available from NVS or the build-time
 * Kconfig defaults (used by Core Manager to explain a sync failure). */
bool wifi_portal_has_sta_config(void);

/* Snapshot the portal state for the on-device status screen. */
void wifi_portal_get_status(wifi_portal_status_t *out);

#ifdef __cplusplus
}
#endif
