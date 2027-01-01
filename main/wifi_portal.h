#pragma once

#include <stdbool.h>
#include <stddef.h>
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

/* Join the saved station network without starting the HTTP uploader server.
 * Used by Core Manager sync so it does not need an uploader task or port 80.
 * Returns false with a short reason in err when no credentials are saved or
 * the station join fails. */
bool wifi_portal_start_sta(bool sd_present, char *err, size_t err_len);

/* Stop the HTTP server and SoftAP (the WiFi stack stays initialised so the
 * portal can be reopened quickly from the menu). */
void wifi_portal_stop(void);

bool wifi_portal_is_active(void);

/* True when station credentials are available from NVS, the SD-card mirror,
 * or the build-time Kconfig defaults (used by Core Manager). */
bool wifi_portal_has_sta_config(void);

/* Snapshot the portal state for the on-device status screen. */
void wifi_portal_get_status(wifi_portal_status_t *out);

#define WIFI_PORTAL_MAX_SCAN 16

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode; /* WIFI_AUTH_* value */
} wifi_scan_ap_t;

typedef struct {
    int count;
    wifi_scan_ap_t items[WIFI_PORTAL_MAX_SCAN];
} wifi_scan_list_t;

/* Scan nearby 2.4 GHz networks (blocking, results sorted by signal). */
bool wifi_portal_scan(wifi_scan_list_t *out, char *err, size_t err_len);

/* Try to join a network and, on success, persist the credentials to NVS and
 * (when mounted) the SD-card mirror. On failure the saved configuration is
 * left untouched. */
bool wifi_portal_connect_save(const char *ssid, const char *pass,
                              char *ip_out, size_t ip_len, char *err,
                              size_t err_len);

/* Read the currently saved station SSID. */
bool wifi_portal_get_saved(char *ssid, size_t ssid_len, bool *from_nvs);

/* Read the saved station SSID and password (NVS, SD mirror, or build default).
 * Either output buffer may be NULL when the caller does not need it. */
bool wifi_portal_get_credentials(char *ssid, size_t ssid_len, char *pass,
                                 size_t pass_len, bool *from_nvs);

/* Clear the saved station credentials (including the SD mirror and overriding
 * build defaults). */
bool wifi_portal_forget(char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
