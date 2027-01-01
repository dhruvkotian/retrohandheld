#include "wifi_portal.h"
#include "board_pins.h"
#include "core_package.h"
#include "rom_pack.h"
#include "sd_card.h"
#include "st7735.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip4_addr.h"

static const char *TAG = "wifi_portal";

#define ROMS_DIR SD_MOUNT_POINT "/roms"
#define UPLOAD_CHUNK 4096u
#define MAX_UPLOAD_SIZE ((uint64_t)32 * 1024 * 1024)

static httpd_handle_t s_httpd;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static bool s_stack_inited;
static wifi_portal_status_t s_status;
static SemaphoreHandle_t s_status_lock;
static SemaphoreHandle_t s_got_ip_sem;
static volatile bool s_sta_disconnected;
static char s_sta_ip[16];

static void status_lock(void)
{
    if (s_status_lock != NULL) {
        xSemaphoreTake(s_status_lock, portMAX_DELAY);
    }
}

static void status_unlock(void)
{
    if (s_status_lock != NULL) {
        xSemaphoreGive(s_status_lock);
    }
}

static void ensure_lock(void)
{
    if (s_status_lock == NULL) {
        s_status_lock = xSemaphoreCreateMutex();
    }
}

#define WIFI_NVS_NS "netcfg"
#define WIFI_NVS_KEY_SSID "ssid"
#define WIFI_NVS_KEY_PASS "pass"

/* Community/developer builds are often reflashed with merged.bin, which also
 * overwrites the NVS partition.  Mirror credentials on the SD card (hex encoded
 * so any SSID/password byte survives intact) and fall back to them when NVS has
 * no explicit configuration.  FORGET removes the file. */
#define WIFI_SD_CONFIG SD_MOUNT_POINT "/.retro_wifi"
#define WIFI_SD_CONFIG_TMP SD_MOUNT_POINT "/.retro_wifi.tmp"

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool hex_encode_str(const char *in, char *out, size_t out_len)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = strlen(in);
    if (out_len < n * 2 + 1) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        out[i * 2] = hex[c >> 4];
        out[i * 2 + 1] = hex[c & 0x0F];
    }
    out[n * 2] = '\0';
    return true;
}

static bool hex_decode_str(const char *in, char *out, size_t out_len)
{
    size_t n = strlen(in);
    if ((n & 1u) != 0 || n / 2 >= out_len) {
        return false;
    }
    for (size_t i = 0; i < n / 2; i++) {
        int hi = hex_nibble(in[i * 2]);
        int lo = hex_nibble(in[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (char)((hi << 4) | lo);
    }
    out[n / 2] = '\0';
    return true;
}

static bool load_sd_config(char *ssid, size_t ssid_len, char *pass,
                           size_t pass_len)
{
    if (!sd_card_is_mounted()) {
        return false;
    }
    char buf[512];
    size_t n = 0;
    st7735_bus_lock();
    FILE *f = fopen(WIFI_SD_CONFIG, "rb");
    if (f != NULL) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
    }
    st7735_bus_unlock();
    if (f == NULL || n == 0) {
        return false;
    }
    buf[n] = '\0';

    char ssid_hex[160] = "";
    char pass_hex[160] = "";
    char *line = buf;
    while (line != NULL && line[0] != '\0') {
        char *nl = strchr(line, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' ||
                           line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        if (strncmp(line, "ssid=", 5) == 0) {
            snprintf(ssid_hex, sizeof(ssid_hex), "%s", line + 5);
        } else if (strncmp(line, "pass=", 5) == 0) {
            snprintf(pass_hex, sizeof(pass_hex), "%s", line + 5);
        }
        line = nl != NULL ? nl + 1 : NULL;
    }
    if (ssid_hex[0] == '\0') {
        return false;
    }
    char ssid_dec[33];
    char pass_dec[65] = "";
    if (!hex_decode_str(ssid_hex, ssid_dec, sizeof(ssid_dec)) ||
        ssid_dec[0] == '\0') {
        return false;
    }
    size_t slen = strlen(ssid_dec);
    if (slen > 32) {
        return false;
    }
    if (pass_hex[0] != '\0') {
        if (!hex_decode_str(pass_hex, pass_dec, sizeof(pass_dec))) {
            return false;
        }
        size_t plen = strlen(pass_dec);
        if (plen > 0 && (plen < 8 || plen > 64)) {
            return false;
        }
    }
    snprintf(ssid, ssid_len, "%s", ssid_dec);
    if (pass != NULL && pass_len > 0) {
        snprintf(pass, pass_len, "%s", pass_dec);
    }
    return true;
}

/* Returns true when the SD card is mounted and the config file was updated
 * (or, for an empty SSID, removed).  Returns true when no SD card is present;
 * *attempted is set to false in that case. */
static bool save_sd_config(const char *ssid, const char *pass, bool *attempted)
{
    *attempted = false;
    if (!sd_card_is_mounted()) {
        return true;
    }
    *attempted = true;
    if (ssid == NULL || ssid[0] == '\0') {
        st7735_bus_lock();
        int rc = unlink(WIFI_SD_CONFIG);
        st7735_bus_unlock();
        if (rc != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "WiFi SD config unlink failed: %d", errno);
            return false;
        }
        return true;
    }
    char ssid_hex[160];
    char pass_hex[160];
    hex_encode_str(ssid, ssid_hex, sizeof(ssid_hex));
    hex_encode_str(pass != NULL ? pass : "", pass_hex, sizeof(pass_hex));

    bool ok = false;
    st7735_bus_lock();
    FILE *f = fopen(WIFI_SD_CONFIG_TMP, "wb");
    if (f != NULL) {
        int w = fprintf(f, "ssid=%s\npass=%s\n", ssid_hex, pass_hex);
        bool flushed = (fflush(f) == 0) && (ferror(f) == 0);
        if (fclose(f) != 0) {
            flushed = false;
        }
        if (w > 0 && flushed) {
            /* Some FAT implementations refuse to rename onto an existing
             * file, so remove the old mirror first. */
            (void)unlink(WIFI_SD_CONFIG);
            if (rename(WIFI_SD_CONFIG_TMP, WIFI_SD_CONFIG) == 0) {
                ok = true;
            } else {
                ESP_LOGW(TAG, "WiFi SD config rename failed: %d", errno);
                (void)unlink(WIFI_SD_CONFIG_TMP);
            }
        } else {
            ESP_LOGW(TAG, "WiFi SD config write failed: %d", errno);
            (void)unlink(WIFI_SD_CONFIG_TMP);
        }
    } else {
        ESP_LOGW(TAG, "WiFi SD config open failed: %d", errno);
    }
    st7735_bus_unlock();
    if (!ok) {
        sd_card_note_io_failure("wifi config save");
    }
    return ok;
}

/* Resolve the station credentials: runtime settings saved in NVS take
 * precedence, then the SD-card mirror (survives firmware reflashes), then the
 * optional build-time Kconfig defaults. */
static bool load_sta_config(char *ssid, size_t ssid_len, char *pass,
                            size_t pass_len, bool *from_nvs)
{
    if (ssid == NULL || ssid_len == 0) {
        return false;
    }
    ssid[0] = '\0';
    if (pass != NULL && pass_len > 0) {
        pass[0] = '\0';
    }
    if (from_nvs != NULL) {
        *from_nvs = false;
    }
    bool have = false;
    bool explicit_config = false;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = ssid_len;
        if (nvs_get_str(h, WIFI_NVS_KEY_SSID, ssid, &len) == ESP_OK) {
            explicit_config = true;
            if (ssid[0] != '\0') {
                if (pass != NULL && pass_len > 0) {
                    size_t plen = pass_len;
                    if (nvs_get_str(h, WIFI_NVS_KEY_PASS, pass, &plen) !=
                        ESP_OK) {
                        pass[0] = '\0';
                    }
                }
                have = true;
                if (from_nvs != NULL) {
                    *from_nvs = true;
                }
            }
        }
        nvs_close(h);
    }
    if (!have && !explicit_config) {
        char sd_ssid[33];
        char sd_pass[65];
        if (load_sd_config(sd_ssid, sizeof(sd_ssid), sd_pass,
                           sizeof(sd_pass))) {
            snprintf(ssid, ssid_len, "%s", sd_ssid);
            if (pass != NULL && pass_len > 0) {
                snprintf(pass, pass_len, "%s", sd_pass);
            }
            have = true;
            ESP_LOGI(TAG, "loaded WiFi credentials for '%s' from SD", ssid);
        }
    }
    if (!have && !explicit_config && BOARD_WIFI_STA_SSID[0] != '\0') {
        snprintf(ssid, ssid_len, "%s", BOARD_WIFI_STA_SSID);
        if (pass != NULL && pass_len > 0) {
            snprintf(pass, pass_len, "%s", BOARD_WIFI_STA_PASS);
        }
        have = true;
    }
    if (!have) {
        ssid[0] = '\0';
        if (pass != NULL && pass_len > 0) {
            pass[0] = '\0';
        }
    }
    return have;
}

bool wifi_portal_has_sta_config(void)
{
    char ssid[33], pass[65];
    return load_sta_config(ssid, sizeof(ssid), pass, sizeof(pass), NULL);
}

static bool save_sta_config(const char *ssid, const char *pass,
                            char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (ssid != NULL && ssid[0] != '\0') {
        size_t slen = strlen(ssid);
        size_t plen = pass != NULL ? strlen(pass) : 0;
        if (slen > 32) {
            if (err != NULL && err_len > 0) {
                snprintf(err, err_len, "SSID must be 1-32 bytes");
            }
            return false;
        }
        if (plen > 0 && (plen < 8 || plen > 64)) {
            if (err != NULL && err_len > 0) {
                snprintf(err, err_len, "Password must be 8-64 chars");
            }
            return false;
        }
    }

    nvs_handle_t h;
    esp_err_t e = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "WiFi NVS open failed: %s", esp_err_to_name(e));
    } else {
        if (ssid == NULL || ssid[0] == '\0') {
            /* Store an empty SSID so a build-time Kconfig default does not
             * silently come back after the user forgets the network. */
            e = nvs_set_str(h, WIFI_NVS_KEY_SSID, "");
            if (e == ESP_OK) {
                (void)nvs_erase_key(h, WIFI_NVS_KEY_PASS);
                e = nvs_commit(h);
            }
        } else {
            size_t plen = pass != NULL ? strlen(pass) : 0;
            e = nvs_set_str(h, WIFI_NVS_KEY_SSID, ssid);
            if (e == ESP_OK) {
                if (plen > 0) {
                    e = nvs_set_str(h, WIFI_NVS_KEY_PASS, pass);
                } else {
                    esp_err_t ee = nvs_erase_key(h, WIFI_NVS_KEY_PASS);
                    if (ee == ESP_ERR_NVS_NOT_FOUND) {
                        ee = ESP_OK;
                    }
                    e = ee;
                }
            }
            if (e == ESP_OK) {
                e = nvs_commit(h);
            }
        }
        nvs_close(h);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "WiFi NVS save failed: %s", esp_err_to_name(e));
        }
    }
    bool nvs_ok = (e == ESP_OK);

    bool sd_attempted = false;
    bool sd_ok = save_sd_config(ssid, pass, &sd_attempted);
    if (sd_attempted) {
        ESP_LOGI(TAG, "saved WiFi credentials '%s' (nvs=%s sd=%s)",
                 ssid != NULL ? ssid : "",
                 nvs_ok ? "ok" : "fail", sd_ok ? "ok" : "fail");
    } else if (nvs_ok) {
        ESP_LOGI(TAG, "saved WiFi credentials '%s' (nvs=ok)",
                 ssid != NULL ? ssid : "");
    }
    if (nvs_ok || (sd_attempted && sd_ok)) {
        return true;
    }
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "WiFi save failed");
    }
    return false;
}

static void status_set_message(bool ok, const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    status_lock();
    s_status.last_ok = ok;
    snprintf(s_status.last_message, sizeof(s_status.last_message), "%s", buf);
    status_unlock();
}

static bool has_suffix_ci(const char *name, const char *suffix)
{
    size_t n = strlen(name);
    size_t s = strlen(suffix);
    return n >= s && strcasecmp(name + n - s, suffix) == 0;
}

static bool has_gba_suffix(const char *name)
{
    return has_suffix_ci(name, ".gba");
}

static bool has_gb_suffix(const char *name)
{
    return has_suffix_ci(name, ".gb") || has_suffix_ci(name, ".gbc");
}

static bool has_nes_suffix(const char *name)
{
    return has_suffix_ci(name, ".nes");
}

static bool has_sega_suffix(const char *name)
{
    return has_suffix_ci(name, ".sms") || has_suffix_ci(name, ".gg") ||
           has_suffix_ci(name, ".sg");
}

static bool has_atari_suffix(const char *name)
{
    return has_suffix_ci(name, ".a26") || has_suffix_ci(name, ".bin");
}

static bool has_rom_suffix(const char *name)
{
    return has_gba_suffix(name) || has_gb_suffix(name) ||
           has_nes_suffix(name) || has_sega_suffix(name) ||
           has_atari_suffix(name);
}

/* Percent-decode a query value into a safe basename.  If the decoded name has
 * no extension at all, append default_ext (".gba" for ROMs).  Names with an
 * unsupported extension are rejected. */
static bool sanitize_file_name(const char *raw, char *out, size_t out_len,
                               const char *default_ext, bool allow_any_ext)
{
    if (raw == NULL || raw[0] == '\0' || out_len < 8) {
        return false;
    }
    char decoded[256];
    size_t di = 0;
    for (size_t i = 0; raw[i] != '\0' && di + 1 < sizeof(decoded); i++) {
        char c = raw[i];
        if (c == '%' && isxdigit((unsigned char)raw[i + 1]) &&
            isxdigit((unsigned char)raw[i + 2])) {
            char hex[3] = {raw[i + 1], raw[i + 2], 0};
            c = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (c == '+') {
            c = ' ';
        }
        decoded[di++] = c;
    }
    decoded[di] = '\0';

    const char *base = decoded;
    for (size_t i = 0; decoded[i] != '\0'; i++) {
        if (decoded[i] == '/' || decoded[i] == '\\') {
            base = &decoded[i + 1];
        }
    }
    if (base[0] == '\0' || base[0] == '.') {
        return false;
    }
    char clean[200];
    size_t ci = 0;
    for (size_t i = 0; base[i] != '\0' && ci + 1 < sizeof(clean); i++) {
        unsigned char c = (unsigned char)base[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-' || c == ' ' ||
            c == '(' || c == ')' || c == '[' || c == ']') {
            clean[ci++] = (char)c;
        } else {
            clean[ci++] = '_';
        }
    }
    clean[ci] = '\0';
    while (ci > 0 && clean[ci - 1] == ' ') {
        clean[--ci] = '\0';
    }
    if (ci == 0) {
        return false;
    }
    const char *dot = strrchr(clean, '.');
    bool has_ext = dot != NULL && dot != clean && dot[1] != '\0';
    if (!has_ext) {
        if (default_ext == NULL || default_ext[0] == '\0') {
            return false;
        }
        size_t dl = strlen(default_ext);
        if (ci + dl >= sizeof(clean)) {
            return false;
        }
        memcpy(clean + ci, default_ext, dl + 1);
        ci += dl;
    } else if (!allow_any_ext && !has_rom_suffix(clean)) {
        return false;
    }
    if (ci >= out_len || ci > 120) {
        return false;
    }
    memcpy(out, clean, ci + 1);
    return true;
}

static bool sanitize_rom_name(const char *raw, char *out, size_t out_len)
{
    return sanitize_file_name(raw, out, out_len, ".gba", false);
}

static bool sanitize_pkg_name(const char *raw, char *out, size_t out_len,
                              bool require_core_suffix)
{
    if (!sanitize_file_name(raw, out, out_len, NULL, true)) {
        return false;
    }
    if (require_core_suffix) {
        return has_suffix_ci(out, ".core.zip");
    }
    return has_suffix_ci(out, ".zip");
}

static void json_escape(const char *in, char *out, size_t out_len)
{
    size_t o = 0;
    if (out_len == 0) {
        return;
    }
    for (size_t i = 0; in != NULL && in[i] != '\0' && o + 1 < out_len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') {
            if (o + 2 >= out_len) break;
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (o + 2 >= out_len) break;
            out[o++] = ' ';
        } else if (c < 0x20) {
            if (o + 1 >= out_len) break;
            out[o++] = '?';
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

static esp_err_t send_json(httpd_req_t *req, const char *status,
                           const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

/* ---- Upload to microSD -------------------------------------------------- */

static bool upload_to_sd(httpd_req_t *req, const char *name,
                         char *err, size_t err_len)
{
    snprintf(err, err_len, "Upload failed");
    char path[320], tmp[340];
    snprintf(path, sizeof(path), "%s/%s", ROMS_DIR, name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    uint64_t total = 0, free_bytes = 0;
    if (sd_card_info(&total, &free_bytes) == ESP_OK && total > 0 &&
        (uint64_t)req->content_len + 65536u > free_bytes) {
        snprintf(err, err_len, "Not enough free space on SD card");
        return false;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(
        UPLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        snprintf(err, err_len, "Out of memory for upload buffer");
        return false;
    }

    st7735_bus_lock();
    (void)mkdir(ROMS_DIR, 0775);
    FILE *f = fopen(tmp, "wb");
    st7735_bus_unlock();
    if (f == NULL) {
        free(buf);
        snprintf(err, err_len, "Cannot create file on SD card");
        sd_card_note_io_failure("ROM upload create");
        return false;
    }

    const bool is_gb = has_gb_suffix(name);
    const bool is_gba = has_gba_suffix(name);
    const size_t hdr_required = is_gb ? 0x150u : (is_gba ? 0xC0u : 0u);
    uint8_t hdr[0x150];
    size_t hdr_len = 0;
    bool ok = true;
    bool io_failed = false;
    int remaining = (int)req->content_len;
    uint32_t received = 0;

    while (remaining > 0 && ok) {
        int want = remaining > (int)UPLOAD_CHUNK ? (int)UPLOAD_CHUNK : remaining;
        int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            ok = false;
            snprintf(err, err_len, "Connection interrupted during upload");
            break;
        }
        if (hdr_len < hdr_required) {
            size_t copy = (size_t)n;
            if (copy > hdr_required - hdr_len) {
                copy = hdr_required - hdr_len;
            }
            memcpy(hdr + hdr_len, buf, copy);
            hdr_len += copy;
            if (hdr_len == hdr_required) {
                if (is_gba && hdr[0xB2] != 0x96) {
                    ok = false;
                    snprintf(err, err_len,
                             "Not a valid GBA ROM (bad header)");
                    break;
                }
                if (is_gb) {
                    static const uint8_t logo[48] = {
                        0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B,
                        0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
                        0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
                        0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
                        0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC,
                        0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
                    };
                    if (memcmp(hdr + 0x104, logo, sizeof(logo)) != 0) {
                        ok = false;
                        snprintf(err, err_len,
                                 "Not a valid Game Boy ROM (bad logo)");
                        break;
                    }
                }
            }
        }
        st7735_bus_lock();
        size_t put = fwrite(buf, 1, (size_t)n, f);
        st7735_bus_unlock();
        if (put != (size_t)n) {
            ok = false;
            io_failed = true;
            snprintf(err, err_len, "SD card write failed");
            break;
        }
        received += (uint32_t)n;
        remaining -= n;

        status_lock();
        s_status.received = received;
        s_status.pct = req->content_len > 0
                           ? (int)((uint64_t)received * 100u / req->content_len)
                           : 0;
        status_unlock();
    }

    if (ok && hdr_required > 0 && hdr_len < hdr_required) {
        ok = false;
        snprintf(err, err_len, is_gb ? "ROM too short for Game Boy header"
                                     : "ROM too short for GBA header");
    }

    bool closed;
    st7735_bus_lock();
    closed = (fclose(f) == 0);
    if (ok && closed) {
        unlink(path);
        if (rename(tmp, path) != 0) {
            ok = false;
            io_failed = true;
            snprintf(err, err_len, "Cannot finalise file on SD card");
            unlink(tmp);
        }
    } else if (!ok || !closed) {
        if (!closed) {
            io_failed = true;
            snprintf(err, err_len, "SD card close failed");
        }
        unlink(tmp);
        ok = false;
    }
    st7735_bus_unlock();
    free(buf);
    if (io_failed) {
        sd_card_note_io_failure("ROM upload");
    }
    return ok;
}

/* ---- Upload to internal flash (no SD fallback) -------------------------- */

static bool upload_to_flash(httpd_req_t *req, const char *name,
                            char *err, size_t err_len)
{
    if (!has_gba_suffix(name)) {
        snprintf(err, err_len,
                 "Non-GBA ROMs need the microSD card (flash is GBA only)");
        return false;
    }
    uint8_t *buf = (uint8_t *)heap_caps_malloc(
        UPLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        snprintf(err, err_len, "Out of memory for upload buffer");
        return false;
    }
    rom_pack_writer_t *w = rom_pack_writer_begin(
        name, (uint32_t)req->content_len, err, err_len);
    if (w == NULL) {
        free(buf);
        return false;
    }

    bool ok = true;
    int remaining = (int)req->content_len;
    uint32_t received = 0;
    while (remaining > 0 && ok) {
        int want = remaining > (int)UPLOAD_CHUNK ? (int)UPLOAD_CHUNK : remaining;
        int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            ok = false;
            snprintf(err, err_len, "Connection interrupted during upload");
            break;
        }
        if (!rom_pack_writer_write(w, buf, (size_t)n, err, err_len)) {
            ok = false;
            break;
        }
        received += (uint32_t)n;
        remaining -= n;
        status_lock();
        s_status.received = received;
        s_status.pct = req->content_len > 0
                           ? (int)((uint64_t)received * 100u / req->content_len)
                           : 0;
        status_unlock();
    }
    free(buf);

    if (!ok) {
        rom_pack_writer_abort(w);
        return false;
    }
    if (received != (uint32_t)req->content_len) {
        snprintf(err, err_len, "Upload incomplete");
        rom_pack_writer_abort(w);
        return false;
    }
    if (!rom_pack_writer_finish(w, err, err_len)) {
        /* finish() already released the writer and invalidated the record */
        return false;
    }
    return true;
}

/* ---- HTTP handlers ------------------------------------------------------ */

static const char s_index_html[] =
"<!doctype html><html><head><meta charset=utf-8>\n"
"<meta name=viewport content=\"width=device-width,initial-scale=1\">\n"
"<title>Retro Station OS Portal</title><style>\n"
"body{font-family:system-ui,sans-serif;background:#10141c;color:#e8eef7;margin:0;padding:16px;max-width:760px;margin:auto}\n"
"h1{font-size:1.35rem;margin:8px 0 14px}\n"
"h2{font-size:1.05rem;margin:0 0 10px;color:#8fd3ff}\n"
".card{background:#1b2230;border:1px solid #2c374b;border-radius:10px;padding:14px;margin-bottom:14px}\n"
".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin:6px 0}\n"
"input[type=file]{color:#e8eef7;max-width:100%}\n"
"input[type=text],input[type=password]{background:#0c1018;color:#e8eef7;border:1px solid #2c374b;border-radius:6px;padding:8px;font-size:.95rem;min-width:150px}\n"
"#wmsg{min-height:1.2em;color:#ffd166;font-size:.9rem}\n"
"button{background:#2f7de1;color:#fff;border:0;border-radius:7px;padding:9px 14px;font-size:.95rem;cursor:pointer}\n"
"button.del{background:#8a2b35;padding:5px 9px;font-size:.8rem}\n"
"button.alt{background:#1f5f8f}\n"
"button:disabled{opacity:.5}\n"
".bar{height:12px;background:#0c1018;border-radius:6px;overflow:hidden;margin:8px 0}\n"
"#bar,#cbar{height:100%;width:0;background:#37c978;transition:width .15s}\n"
"#msg,#cmsg{min-height:1.2em;color:#ffd166;font-size:.9rem}\n"
"ul{list-style:none;padding:0;margin:0}\n"
"li{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:8px 0;border-bottom:1px solid #2a3446}\n"
".muted{color:#9aa8bd;font-size:.85rem}\n"
".badge{font-size:.75rem;background:#24344f;border-radius:4px;padding:1px 5px;margin-left:4px}\n"
"code{background:#0c1018;padding:2px 5px;border-radius:4px}\n"
"</style></head><body>\n"
"<h1>Retro Station OS</h1>\n"
"<div class=card id=status>Loading...</div>\n"
"<div class=card><h2>Station WiFi</h2>\n"
"<div class=muted>Join a 2.4 GHz network so Core Manager can sync the core catalog. Credentials are saved on this device. Leave password blank for an open network.</div>\n"
"<div class=row><input type=text id=wssid placeholder=\"WiFi name (SSID)\" maxlength=32><input type=password id=wpass placeholder=\"Password\" maxlength=64><button id=wsave onclick=saveWifi()>Save WiFi</button></div>\n"
"<div id=wmsg></div></div>\n"
"<div class=card><h2>Upload game ROM</h2>\n"
"<div class=muted>Supports .gba, .gb, .gbc, .nes, .sms, .gg, .sg, .a26 and .bin. Uploads go to the microSD card when mounted, otherwise GBA ROMs go to internal flash. Only one flash game fits.</div>\n"
"<div class=row><input type=file id=file accept=\".gba,.gb,.gbc,.nes,.sms,.gg,.sg,.a26,.bin\" multiple>\n"
"<button id=go onclick=upload()>Upload ROM</button></div>\n"
"<div class=bar><div id=bar></div></div><div id=msg></div></div>\n"
"<div class=card><h2>ROMs on microSD</h2><ul id=list></ul></div>\n"
"<div class=card><h2>Core packages</h2>\n"
"<div class=muted>Upload a .core.zip package (manifest.json + core.bin). Packages are validated and installed immediately. The core catalog can also check for updates when the device is joined to WiFi.</div>\n"
"<div class=row><input type=file id=cfile accept=\".zip,.core.zip\" multiple>\n"
"<button id=cgo onclick=uploadCores()>Upload core</button>\n"
"<button class=alt id=upd onclick=checkUpdates()>Check updates</button></div>\n"
"<div class=bar><div id=cbar></div></div><div id=cmsg></div>\n"
"<ul id=cores></ul></div>\n"
"<script>\n"
"const $=id=>document.getElementById(id);\n"
"function fmt(b){return b>1048576?(b/1048576).toFixed(1)+' MB':(b/1024).toFixed(0)+' KB'}\n"
"async function getj(u){const r=await fetch(u);return r.json()}\n"
"async function refresh(){try{\n"
"const s=await getj('/api/status');\n"
"let h=(s.sta?'<b>Joined WiFi:</b> ':'<b>AP SSID:</b> ')+s.ssid+(s.sta?'':' &nbsp; <b>Password:</b> '+s.pass);\n"
"h+='<br><b>Open:</b> http://'+s.ip+'/';\n"
"h+='<br><b>Destination:</b> '+(s.sd?'microSD card ('+fmt(s.free)+' free)':'internal flash'+(s.flash_name?' (current: '+s.flash_name+')':''));\n"
"if(s.uploading){h+='<br><b>Working:</b> '+s.filename+' ('+s.pct+'%)';}\n"
"else if(s.message){h+='<br><b>Last result:</b> '+s.message;}\n"
"$('status').innerHTML=h;\n"
"if(!s.sd){$('list').innerHTML='<li class=muted>No SD card mounted</li>';return}\n"
"const files=await getj('/api/files');\n"
"const ul=$('list');ul.textContent='';\n"
"if(!files.length){ul.innerHTML='<li class=muted>No ROMs yet</li>';return}\n"
"for(const f of files){const li=document.createElement('li');\n"
"const sp=document.createElement('span');sp.textContent=f.name+' ';\n"
"const sz=document.createElement('span');sz.className='muted';sz.textContent=fmt(f.size);sp.appendChild(sz);\n"
"const b=document.createElement('button');b.className='del';b.textContent='Delete';\n"
"b.onclick=async()=>{if(!confirm('Delete '+f.name+'?'))return;\n"
"await fetch('/api/delete?name='+encodeURIComponent(f.name),{method:'POST'});refresh()};\n"
"li.appendChild(sp);li.appendChild(b);ul.appendChild(li);}}\n"
"catch(e){$('status').textContent='Portal busy: '+e}}\n"
"async function refreshCores(){try{\n"
"const j=await getj('/api/cores');const ul=$('cores');ul.textContent='';\n"
"if(!j.cores.length){ul.innerHTML='<li class=muted>No cores found</li>';return}\n"
"for(const c of j.cores){const li=document.createElement('li');\n"
"const sp=document.createElement('span');\n"
"sp.textContent=c.name+' '+c.version+' ';\n"
"const tag=document.createElement('span');tag.className='badge';\n"
"tag.textContent=c.builtin?'built-in':(c.inbox?(c.valid?'inbox':'invalid'):(c.valid?'installed':'invalid'));sp.appendChild(tag);\n"
"const meta=document.createElement('div');meta.className='muted';\n"
"meta.textContent=c.id+' &middot; '+((c.systems||[]).join(', '))+' &middot; '+(c.valid?(c.inbox?'':fmt(c.size)):(c.error||'invalid'));meta.innerHTML=meta.textContent.replace(/&middot;/g,'·');\n"
"const wrap=document.createElement('div');wrap.appendChild(sp);wrap.appendChild(meta);\n"
"li.appendChild(wrap);\n"
"if(!c.builtin){const b=document.createElement('button');b.className='del';b.textContent='Delete';\n"
"b.onclick=async()=>{if(!confirm('Delete core '+c.name+'?'))return;\n"
"const q=c.inbox?('inbox='+encodeURIComponent(c.zip_name)):('id='+encodeURIComponent(c.id));\n"
"await fetch('/api/cores/delete?'+q,{method:'POST'});refreshCores();refresh()};\n"
"li.appendChild(b);}\n"
"ul.appendChild(li);}\n"
"}catch(e){$('cores').innerHTML='<li class=muted>Core list unavailable: '+e+'</li>'}}\n"
"function uploadOne(f,tag){return new Promise(res=>{\n"
"const x=new XMLHttpRequest();const bar=$(tag==='rom'?'bar':'cbar');const msg=$(tag==='rom'?'msg':'cmsg');\n"
"x.open('POST',(tag==='rom'?'/upload?name=':'/api/cores/upload?name=')+encodeURIComponent(f.name));\n"
"x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);bar.style.width=p+'%';msg.textContent='Uploading '+f.name+' '+p+'%'}};\n"
"x.onload=()=>{let r={};try{r=JSON.parse(x.responseText)}catch(e){}\n"
"msg.textContent=(r.ok?r.message:('Error: '+(r.error||x.statusText)));res()};\n"
"x.onerror=()=>{msg.textContent='Network error uploading '+f.name;res()};x.send(f)})}\n"
"async function upload(){const fs=$('file').files;if(!fs.length){$('msg').textContent='Choose a ROM file first';return}\n"
"$('go').disabled=true;for(const f of fs){$('bar').style.width='0%';await uploadOne(f,'rom')}\n"
"$('bar').style.width='0%';$('go').disabled=false;refresh()}\n"
"async function uploadCores(){const fs=$('cfile').files;if(!fs.length){$('cmsg').textContent='Choose a .core.zip package first';return}\n"
"$('cgo').disabled=true;for(const f of fs){$('cbar').style.width='0%';await uploadOne(f,'core')}\n"
"$('cbar').style.width='0%';$('cgo').disabled=false;refreshCores();refresh()}\n"
"async function checkUpdates(){$('upd').disabled=true;$('cmsg').textContent='Checking catalog...';\n"
"try{const r=await fetch('/api/cores/check-updates',{method:'POST'});const j=await r.json();\n"
"$('cmsg').textContent=j.ok?j.message:('Error: '+(j.error||j.message||'sync failed'));refreshCores()}\n"
"catch(e){$('cmsg').textContent='Error: '+e}$('upd').disabled=false;refresh()}\n"
"async function loadWifi(){try{const j=await getj('/api/wifi');if(j.configured){$('wssid').value=j.ssid;$('wmsg').textContent='Saved network: '+j.ssid+' ('+j.source+')'}else{$('wmsg').textContent='No station WiFi configured'}}catch(e){$('wmsg').textContent='Cannot read WiFi settings'}}\n"
"async function saveWifi(){const ssid=$('wssid').value;const pass=$('wpass').value;$('wmsg').textContent='Saving...';\n"
"try{const body='ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass);\n"
"const r=await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});const j=await r.json();\n"
"$('wmsg').textContent=j.ok?j.message:('Error: '+(j.error||'save failed'));if(j.ok){$('wpass').value=''}}catch(e){$('wmsg').textContent='Error: '+e}}\n"
"refresh();refreshCores();loadWifi();\n"
"setInterval(()=>{getj('/api/status').then(s=>{if(s.uploading){\n"
"if(s.filename.indexOf('Core')>=0||s.filename.indexOf('.zip')>=0)$('cmsg').textContent=s.filename+' '+s.pct+'%';\n"
"else $('msg').textContent='Uploading '+s.filename+' '+s.pct+'%';}}).catch(()=>{})},800);\n"
"</script></body></html>\n";

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, s_index_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    wifi_portal_status_t st;
    status_lock();
    st = s_status;
    status_unlock();

    char flash_name[128] = "";
    uint32_t flash_size = 0;
    rom_flashed_info(flash_name, sizeof(flash_name), &flash_size);

    uint64_t total = 0, free_bytes = 0;
    bool sd = sd_card_is_mounted();
    if (sd) {
        if (sd_card_info(&total, &free_bytes) != ESP_OK) {
            total = 0;
            free_bytes = 0;
            sd_card_note_io_failure("portal filesystem info");
            sd = sd_card_is_mounted();
        }
    }

    char ssid[80], pass[130], ip[32], msg[330], fname[270], fcur[270];
    json_escape(st.ssid, ssid, sizeof(ssid));
    json_escape(st.password, pass, sizeof(pass));
    json_escape(st.ip, ip, sizeof(ip));
    json_escape(st.last_message, msg, sizeof(msg));
    json_escape(st.filename, fname, sizeof(fname));
    json_escape(flash_name, fcur, sizeof(fcur));

    char json[1400];
    snprintf(json, sizeof(json),
             "{\"sd\":%s,\"sta\":%s,\"ssid\":\"%s\",\"pass\":\"%s\",\"ip\":\"%s\","
             "\"uploading\":%s,\"to_flash\":%s,\"filename\":\"%s\","
             "\"received\":%lu,\"upload_total\":%lu,\"pct\":%d,"
             "\"message\":\"%s\",\"last_ok\":%s,\"generation\":%lu,"
             "\"flash_name\":\"%s\",\"flash_size\":%lu,"
             "\"total\":%llu,\"free\":%llu}",
             sd ? "true" : "false", st.sta ? "true" : "false", ssid, pass, ip,
             st.uploading ? "true" : "false", st.to_flash ? "true" : "false",
             fname, (unsigned long)st.received, (unsigned long)st.total,
             st.pct, msg, st.last_ok ? "true" : "false",
             (unsigned long)st.generation, fcur, (unsigned long)flash_size,
             (unsigned long long)total, (unsigned long long)free_bytes);
    return send_json(req, "200 OK", json);
}

static bool is_rom_file(const char *name)
{
    return has_rom_suffix(name) && name[0] != '.';
}

static esp_err_t files_get_handler(httpd_req_t *req)
{
    char json[4096];
    size_t off = 0;
    json[off++] = '[';
    bool first = true;

    if (sd_card_is_mounted()) {
        st7735_bus_lock();
        errno = 0;
        DIR *dir = opendir(ROMS_DIR);
        int open_errno = errno;
        bool read_err = false;
        if (dir != NULL) {
            struct dirent *de;
            errno = 0;
            while ((de = readdir(dir)) != NULL) {
                errno = 0;
                if (!is_rom_file(de->d_name)) {
                    continue;
                }
                char full[320];
                snprintf(full, sizeof(full), "%s/%s", ROMS_DIR, de->d_name);
                struct stat st;
                uint32_t size = 0;
                if (stat(full, &st) == 0) {
                    size = (uint32_t)st.st_size;
                }
                char esc[300];
                json_escape(de->d_name, esc, sizeof(esc));
                int n = snprintf(json + off, sizeof(json) - off,
                                 "%s{\"name\":\"%s\",\"size\":%lu}",
                                 first ? "" : ",", esc, (unsigned long)size);
                if (n < 0 || (size_t)n >= sizeof(json) - off) {
                    break;
                }
                off += (size_t)n;
                first = false;
            }
            if (errno != 0) {
                read_err = true;
            }
            closedir(dir);
        }
        st7735_bus_unlock();
        if ((dir == NULL && open_errno != ENOENT) || read_err) {
            sd_card_note_io_failure("portal ROM list");
        }
    }
    if (off + 2 < sizeof(json)) {
        json[off++] = ']';
        json[off] = '\0';
    }
    return send_json(req, "200 OK", json);
}

static esp_err_t delete_post_handler(httpd_req_t *req)
{
    char query[512], raw[200], name[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof(raw)) != ESP_OK ||
        !sanitize_rom_name(raw, name, sizeof(name))) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"Bad file name\"}");
    }
    if (!sd_card_is_mounted()) {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"No SD card mounted\"}");
    }
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", ROMS_DIR, name);
    st7735_bus_lock();
    errno = 0;
    int rc = unlink(path);
    int unlink_errno = errno;
    st7735_bus_unlock();
    if (rc != 0) {
        if (unlink_errno != ENOENT) {
            sd_card_note_io_failure("ROM delete");
        }
        return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"Delete failed\"}");
    }
    status_lock();
    s_status.generation++;
    status_unlock();
    status_set_message(true, "Deleted %s", name);
    return send_json(req, "200 OK", "{\"ok\":true,\"message\":\"Deleted\"}");
}

static esp_err_t upload_post_handler(httpd_req_t *req)
{
    char query[512], raw[200], name[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof(raw)) != ESP_OK ||
        !sanitize_rom_name(raw, name, sizeof(name))) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid file name\"}");
    }
    int min_len = has_gb_suffix(name)
                      ? 0x150
                      : (has_gba_suffix(name) ? 0xC0 : 0x10);
    if (req->content_len <= 0 || (uint64_t)req->content_len > MAX_UPLOAD_SIZE ||
        req->content_len < min_len) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid ROM size\"}");
    }

    bool sd = sd_card_is_mounted();
    status_lock();
    if (s_status.uploading) {
        status_unlock();
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"Upload already in progress\"}");
    }
    s_status.uploading = true;
    s_status.sd_present = sd;
    s_status.to_flash = !sd;
    s_status.received = 0;
    s_status.total = (uint32_t)req->content_len;
    s_status.pct = 0;
    s_status.last_ok = false;
    s_status.last_message[0] = '\0';
    snprintf(s_status.filename, sizeof(s_status.filename), "%s", name);
    status_unlock();

    if (!sd) {
        /* A card inserted after boot (or a marginal contact) can still be
         * picked up here; prefer SD whenever it can be mounted. */
        esp_err_t mount_err = sd_card_mount(NULL);
        if (mount_err == ESP_OK) {
            sd = true;
            status_lock();
            s_status.sd_present = true;
            s_status.to_flash = false;
            status_unlock();
            ESP_LOGI(TAG, "SD mounted for upload");
        }
    }

    status_lock();
    s_status.sd_present = sd;
    s_status.to_flash = !sd;
    status_unlock();

    ESP_LOGI(TAG, "upload start: %s (%u bytes) -> %s", name,
             (unsigned)req->content_len, sd ? "SD" : "flash");

    char err[96] = "Upload failed";
    bool ok = sd ? upload_to_sd(req, name, err, sizeof(err))
                 : upload_to_flash(req, name, err, sizeof(err));

    status_lock();
    s_status.uploading = false;
    s_status.last_ok = ok;
    if (ok) {
        s_status.pct = 100;
        s_status.generation++;
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 sd ? "Saved %s to SD card" : "Installed %s to flash", name);
    } else {
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 "Upload failed: %s", err);
    }
    status_unlock();

    ESP_LOGI(TAG, "upload %s: %s", ok ? "ok" : "failed",
             ok ? name : err);

    char resp[400], eerr[140], ename[140];
    json_escape(err, eerr, sizeof(eerr));
    json_escape(name, ename, sizeof(ename));
    if (ok) {
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"message\":\"Uploaded %s\",\"file\":\"%s\"}",
                 ename, ename);
        return send_json(req, "200 OK", resp);
    }
    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", eerr);
    return send_json(req, "500 Internal Server Error", resp);
}


/* ---- Core manager portal API -------------------------------------------- */

static void status_bump_generation(void)
{
    status_lock();
    s_status.generation++;
    status_unlock();
}

static bool decode_query_simple(const char *raw, char *out, size_t out_len)
{
    if (raw == NULL || out_len == 0) {
        return false;
    }
    size_t o = 0;
    for (size_t i = 0; raw[i] != '\0'; i++) {
        char c = raw[i];
        if (c == '%' && isxdigit((unsigned char)raw[i + 1]) &&
            isxdigit((unsigned char)raw[i + 2])) {
            char hex[3] = {raw[i + 1], raw[i + 2], 0};
            c = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (c == '+') {
            c = ' ';
        }
        if (o + 1 >= out_len) {
            return false;
        }
        out[o++] = c;
    }
    out[o] = '\0';
    return o > 0;
}

static esp_err_t wifi_get_handler(httpd_req_t *req)
{
    char ssid[33], pass[65];
    bool from_nvs = false;
    bool configured = load_sta_config(ssid, sizeof(ssid), pass,
                                      sizeof(pass), &from_nvs);
    char esc_ssid[140];
    json_escape(configured ? ssid : "", esc_ssid, sizeof(esc_ssid));
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"configured\":%s,\"ssid\":\"%s\",\"source\":\"%s\"}",
             configured ? "true" : "false", esc_ssid,
             configured ? (from_nvs ? "nvs" : "build") : "none");
    return send_json(req, "200 OK", resp);
}

static esp_err_t wifi_post_handler(httpd_req_t *req)
{
    char body[512];
    int len = (int)req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid WiFi form\"}");
    }
    int got = 0;
    while (got < len) {
        int n = httpd_req_recv(req, body + got, len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            return send_json(req, "400 Bad Request",
                             "{\"ok\":false,\"error\":\"Incomplete body\"}");
        }
        got += n;
    }
    body[got] = '\0';

    char raw_ssid[200] = "";
    char raw_pass[200] = "";
    char *p = body;
    while (p != NULL && *p != '\0') {
        char *amp = strchr(p, '&');
        if (amp != NULL) {
            *amp = '\0';
        }
        if (strncmp(p, "ssid=", 5) == 0) {
            snprintf(raw_ssid, sizeof(raw_ssid), "%s", p + 5);
        } else if (strncmp(p, "pass=", 5) == 0) {
            snprintf(raw_pass, sizeof(raw_pass), "%s", p + 5);
        }
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }

    char ssid[96];
    char pass[96];
    if (raw_ssid[0] == '\0') {
        ssid[0] = '\0';
    } else if (!decode_query_simple(raw_ssid, ssid, sizeof(ssid))) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid SSID\"}");
    }
    if (raw_pass[0] == '\0') {
        pass[0] = '\0';
    } else if (!decode_query_simple(raw_pass, pass, sizeof(pass))) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid password\"}");
    }

    char err[80] = "";
    if (!save_sta_config(ssid, pass, err, sizeof(err))) {
        char eerr[140], resp[256];
        json_escape(err, eerr, sizeof(eerr));
        snprintf(resp, sizeof(resp),
                 "{\"ok\":false,\"error\":\"%s\"}", eerr);
        return send_json(req, "400 Bad Request", resp);
    }

    char msg[120];
    if (ssid[0] != '\0') {
        snprintf(msg, sizeof(msg), "Saved WiFi %.40s. Exit and Sync", ssid);
    } else {
        snprintf(msg, sizeof(msg), "Cleared saved WiFi settings");
    }
    status_set_message(true, "%s", msg);
    status_bump_generation();

    char essid[140], emsg[180], resp[400];
    json_escape(ssid, essid, sizeof(essid));
    json_escape(msg, emsg, sizeof(emsg));
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"configured\":%s,\"ssid\":\"%s\",\"message\":\"%s\"}",
             ssid[0] != '\0' ? "true" : "false", essid, emsg);
    return send_json(req, "200 OK", resp);
}

static esp_err_t cores_get_handler(httpd_req_t *req)
{
    core_list_t *list = (core_list_t *)heap_caps_calloc(
        1, sizeof(*list), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (list == NULL) {
        list = (core_list_t *)heap_caps_calloc(1, sizeof(*list),
                                               MALLOC_CAP_8BIT);
    }
    char *json = (char *)heap_caps_malloc(32768,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (json == NULL) {
        json = (char *)heap_caps_malloc(32768, MALLOC_CAP_8BIT);
    }
    if (list == NULL || json == NULL) {
        free(list);
        free(json);
        return send_json(req, "500 Internal Server Error",
                         "{\"ok\":false,\"error\":\"Out of memory\"}");
    }
    core_store_scan(list);
    size_t off = 0;
    const size_t cap = 32768;
    json[off++] = '{';
    off += (size_t)snprintf(json + off, cap - off, "\"cores\":[");
    for (int i = 0; i < list->count && off + 512 < cap; i++) {
        const core_entry_t *e = &list->items[i];
        char id[80], name[130], ver[64], desc[260], err[160];
        json_escape(e->manifest.id, id, sizeof(id));
        json_escape(e->manifest.name, name, sizeof(name));
        json_escape(e->manifest.version, ver, sizeof(ver));
        json_escape(e->manifest.description, desc, sizeof(desc));
        json_escape(e->error, err, sizeof(err));
        int n = snprintf(json + off, cap - off,
                         "%s{\"id\":\"%s\",\"name\":\"%s\","
                         "\"version\":\"%s\",\"abi\":%lu,"
                         "\"fps_milli\":%lu,\"description\":\"%s\","
                         "\"builtin\":%s,\"installed\":%s,\"inbox\":%s,"
                         "\"valid\":%s,\"error\":\"%s\",\"size\":%lu,"
                         "\"systems\":[",
                         i > 0 ? "," : "", id, name, ver,
                         (unsigned long)e->manifest.abi,
                         (unsigned long)e->manifest.fps_milli, desc,
                         e->builtin ? "true" : "false",
                         e->installed ? "true" : "false",
                         e->from_inbox ? "true" : "false",
                         e->valid ? "true" : "false", err,
                         (unsigned long)e->core_size);
        if (n < 0 || (size_t)n >= cap - off) {
            break;
        }
        off += (size_t)n;
        for (int sy = 0; sy < e->manifest.system_count; sy++) {
            char sys[24];
            json_escape(e->manifest.systems[sy], sys, sizeof(sys));
            n = snprintf(json + off, cap - off, "%s\"%s\"",
                         sy > 0 ? "," : "", sys);
            if (n < 0 || (size_t)n >= cap - off) break;
            off += (size_t)n;
        }
        n = snprintf(json + off, cap - off, "],\"extensions\":[");
        if (n < 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
        for (int ex = 0; ex < e->manifest.ext_count; ex++) {
            char ext[24];
            json_escape(e->manifest.extensions[ex], ext, sizeof(ext));
            n = snprintf(json + off, cap - off, "%s\"%s\"",
                         ex > 0 ? "," : "", ext);
            if (n < 0 || (size_t)n >= cap - off) break;
            off += (size_t)n;
        }
        n = snprintf(json + off, cap - off, "],\"zip_name\":\"%s\"}",
                     e->from_inbox ? e->zip_name : "");
        if (n < 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
    }
    if (off + 8 >= cap) {
        off = cap - 8;
    }
    snprintf(json + off, cap - off, "]}");
    free(list);
    esp_err_t ret = send_json(req, "200 OK", json);
    free(json);
    return ret;
}

static esp_err_t cores_upload_post_handler(httpd_req_t *req)
{
    char query[512], raw[200], name[140];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof(raw)) != ESP_OK ||
        !sanitize_pkg_name(raw, name, sizeof(name), true)) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid .core.zip name\"}");
    }
    if (req->content_len <= 64 ||
        (uint64_t)req->content_len > CORE_ZIP_MAX_BYTES) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid package size\"}");
    }
    if (!sd_card_is_mounted()) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"No SD card mounted\"}");
    }
    uint64_t total = 0, free_bytes = 0;
    if (sd_card_info(&total, &free_bytes) == ESP_OK && total > 0 &&
        (uint64_t)req->content_len + 524288u > free_bytes) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Not enough free space on SD card\"}");
    }

    status_lock();
    if (s_status.uploading) {
        status_unlock();
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"Busy with another upload\"}");
    }
    s_status.uploading = true;
    s_status.sd_present = true;
    s_status.to_flash = false;
    s_status.received = 0;
    s_status.total = (uint32_t)req->content_len;
    s_status.pct = 0;
    s_status.last_ok = false;
    s_status.last_message[0] = '\0';
    snprintf(s_status.filename, sizeof(s_status.filename), "%.60s", name);
    status_unlock();

    const char *tmp_path = SD_MOUNT_POINT "/cores/.upload.tmp";
    uint8_t *buf = (uint8_t *)heap_caps_malloc(
        UPLOAD_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    char err[96] = "Upload failed";
    bool ok = false;
    bool io_failed = false;
    core_entry_t installed;
    memset(&installed, 0, sizeof(installed));

    if (buf == NULL) {
        snprintf(err, sizeof(err), "Out of memory for upload buffer");
        goto upload_done;
    }
    st7735_bus_lock();
    (void)mkdir(SD_MOUNT_POINT "/cores", 0775);
    (void)mkdir(SD_MOUNT_POINT "/cores/inbox", 0775);
    FILE *f = fopen(tmp_path, "wb");
    st7735_bus_unlock();
    if (f == NULL) {
        snprintf(err, sizeof(err), "Cannot create package temp file");
        io_failed = true;
        goto upload_done;
    }

    int remaining = (int)req->content_len;
    uint32_t received = 0;
    ok = true;
    while (remaining > 0 && ok) {
        int want = remaining > (int)UPLOAD_CHUNK ? (int)UPLOAD_CHUNK
                                                 : remaining;
        int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            ok = false;
            snprintf(err, sizeof(err),
                     "Connection interrupted during upload");
            break;
        }
        st7735_bus_lock();
        size_t put = fwrite(buf, 1, (size_t)n, f);
        st7735_bus_unlock();
        if (put != (size_t)n) {
            ok = false;
            io_failed = true;
            snprintf(err, sizeof(err), "SD card write failed");
            break;
        }
        received += (uint32_t)n;
        remaining -= n;
        status_lock();
        s_status.received = received;
        s_status.pct = req->content_len > 0
                           ? (int)((uint64_t)received * 100u /
                                   (uint64_t)req->content_len)
                           : 0;
        status_unlock();
    }
    st7735_bus_lock();
    bool closed = (fclose(f) == 0);
    st7735_bus_unlock();
    if (ok && !closed) {
        ok = false;
        io_failed = true;
        snprintf(err, sizeof(err), "SD card close failed");
    }
    if (ok && received != (uint32_t)req->content_len) {
        ok = false;
        snprintf(err, sizeof(err), "Upload incomplete");
    }
    if (ok) {
        status_lock();
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 "Installing package...");
        status_unlock();
        if (!core_package_install_zip(tmp_path, &installed, err,
                                      sizeof(err))) {
            ok = false;
        }
    }
    st7735_bus_lock();
    unlink(tmp_path);
    st7735_bus_unlock();

upload_done:
    free(buf);
    if (io_failed) {
        sd_card_note_io_failure("core upload");
    }
    if (!ok && err[0] == '\0') {
        snprintf(err, sizeof(err), "Core install failed");
    }
    status_lock();
    s_status.uploading = false;
    s_status.last_ok = ok;
    if (ok) {
        s_status.pct = 100;
        s_status.generation++;
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 "Installed %s %s", installed.manifest.name,
                 installed.manifest.version);
    } else {
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 "Core upload failed: %s", err);
    }
    status_unlock();

    char resp[512], ename[130], eid[80], ever[64], eerr[180];
    json_escape(name, ename, sizeof(ename));
    json_escape(installed.manifest.name, ename, sizeof(ename));
    json_escape(installed.manifest.id, eid, sizeof(eid));
    json_escape(installed.manifest.version, ever, sizeof(ever));
    json_escape(err, eerr, sizeof(eerr));
    if (ok) {
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"message\":\"Installed %s %s\","
                 "\"id\":\"%s\",\"version\":\"%s\"}",
                 ename, ever, eid, ever);
        return send_json(req, "200 OK", resp);
    }
    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", eerr);
    return send_json(req, "500 Internal Server Error", resp);
}

static esp_err_t cores_delete_post_handler(httpd_req_t *req)
{
    char query[512], raw[200], buf[160];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Missing parameters\"}");
    }
    char err[96] = "";
    bool ok = false;
    char what[140] = "";
    if (httpd_query_key_value(query, "id", raw, sizeof(raw)) == ESP_OK) {
        if (!decode_query_simple(raw, buf, sizeof(buf)) ||
            !core_manifest_valid_id(buf)) {
            return send_json(req, "400 Bad Request",
                             "{\"ok\":false,\"error\":\"Invalid core id\"}");
        }
        snprintf(what, sizeof(what), "%.60s", buf);
        ok = core_package_uninstall(buf, err, sizeof(err));
    } else if (httpd_query_key_value(query, "inbox", raw, sizeof(raw)) ==
               ESP_OK) {
        if (!sanitize_pkg_name(raw, buf, sizeof(buf), false)) {
            return send_json(req, "400 Bad Request",
                             "{\"ok\":false,\"error\":\"Invalid package name\"}");
        }
        snprintf(what, sizeof(what), "%.60s", buf);
        ok = core_package_delete_inbox(buf, err, sizeof(err));
    } else {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Missing id or inbox\"}");
    }
    char resp[420], ewhat[150], eerr[160];
    json_escape(what, ewhat, sizeof(ewhat));
    json_escape(err, eerr, sizeof(eerr));
    if (ok) {
        status_bump_generation();
        status_set_message(true, "Removed %s", what);
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"message\":\"Removed %s\"}", ewhat);
        return send_json(req, "200 OK", resp);
    }
    snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", eerr);
    return send_json(req, "404 Not Found", resp);
}

static void core_sync_progress_cb(const char *label, int pct, void *ctx)
{
    (void)ctx;
    status_lock();
    s_status.pct = pct;
    if (label != NULL) {
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 "%s", label);
    }
    status_unlock();
}

static esp_err_t cores_updates_post_handler(httpd_req_t *req)
{
    if (!sd_card_is_mounted()) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"No SD card mounted\"}");
    }
    status_lock();
    if (s_status.uploading) {
        status_unlock();
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"Portal is busy\"}");
    }
    s_status.uploading = true;
    s_status.to_flash = false;
    s_status.received = 0;
    s_status.total = 0;
    s_status.pct = 0;
    s_status.last_ok = false;
    snprintf(s_status.filename, sizeof(s_status.filename), "Core catalog");
    snprintf(s_status.last_message, sizeof(s_status.last_message),
             "Checking core catalog...");
    status_unlock();

    int installed = 0, updated = 0;
    char err[96] = "";
    bool ok = core_remote_sync(RETRO_CORE_REGISTRY_URL,
                               core_sync_progress_cb, NULL,
                               &installed, &updated, err, sizeof(err));

    char msg[140];
    if (ok) {
        if (installed == 0 && updated == 0) {
            snprintf(msg, sizeof(msg), "Cores up to date");
        } else {
            snprintf(msg, sizeof(msg), "Installed %d, updated %d",
                     installed, updated);
        }
    } else {
        snprintf(msg, sizeof(msg), "Sync failed: %s",
                 err[0] ? err : "network error");
    }
    status_lock();
    s_status.uploading = false;
    s_status.last_ok = ok;
    s_status.pct = ok ? 100 : 0;
    s_status.generation++;
    snprintf(s_status.last_message, sizeof(s_status.last_message), "%s", msg);
    status_unlock();

    char resp[400], emsg[220];
    json_escape(msg, emsg, sizeof(emsg));
    snprintf(resp, sizeof(resp),
             "{\"ok\":%s,\"installed\":%d,\"updated\":%d,\"message\":\"%s\"}",
             ok ? "true" : "false", installed, updated, emsg);
    return send_json(req, ok ? "200 OK" : "502 Bad Gateway", resp);
}

static const httpd_uri_t s_uris[] = {
    { .uri = "/", .method = HTTP_GET, .handler = root_handler },
    { .uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler },
    { .uri = "/api/files", .method = HTTP_GET, .handler = files_get_handler },
    { .uri = "/api/delete", .method = HTTP_POST, .handler = delete_post_handler },
    { .uri = "/upload", .method = HTTP_POST, .handler = upload_post_handler },
    { .uri = "/api/cores", .method = HTTP_GET, .handler = cores_get_handler },
    { .uri = "/api/cores/upload", .method = HTTP_POST, .handler = cores_upload_post_handler },
    { .uri = "/api/cores/delete", .method = HTTP_POST, .handler = cores_delete_post_handler },
    { .uri = "/api/cores/check-updates", .method = HTTP_POST, .handler = cores_updates_post_handler },
    { .uri = "/api/wifi", .method = HTTP_GET, .handler = wifi_get_handler },
    { .uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post_handler },
};

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_sta_disconnected = true;
        ESP_LOGW(TAG, "station disconnected");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "station got IP %s", s_sta_ip);
        if (s_got_ip_sem != NULL) {
            xSemaphoreGive(s_got_ip_sem);
        }
    } else if (base == WIFI_EVENT) {
        ESP_LOGI(TAG, "wifi event %ld", (long)id);
    }
}

static bool start_httpd(void)
{
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.stack_size = 16384;
    hcfg.max_uri_handlers = 12;
    hcfg.lru_purge_enable = true;
    hcfg.server_port = 80;
    esp_err_t err = httpd_start(&s_httpd, &hcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        s_httpd = NULL;
        return false;
    }
    for (size_t i = 0; i < sizeof(s_uris) / sizeof(s_uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &s_uris[i]);
    }
    return true;
}

static bool ensure_wifi_stack(void)
{
    if (s_stack_inited) {
        return true;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
        return false;
    }
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        &wifi_event_handler, NULL, NULL);
    s_stack_inited = true;
    return true;
}

static bool try_connect_sta(const char *ssid, const char *pass,
                            char *ip_out, size_t ip_len)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    if (!ensure_wifi_stack()) {
        return false;
    }
    if (pass == NULL) {
        pass = "";
    }
    if (s_got_ip_sem == NULL) {
        s_got_ip_sem = xSemaphoreCreateBinary();
        if (s_got_ip_sem == NULL) {
            return false;
        }
    }
    xSemaphoreTake(s_got_ip_sem, 0);
    s_sta_disconnected = false;
    s_sta_ip[0] = '\0';
    if (s_sta_netif == NULL) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        if (s_sta_netif == NULL) {
            ESP_LOGE(TAG, "STA netif create failed");
            return false;
        }
    }

    wifi_config_t wc = {0};
    size_t ssid_len = strlen(ssid);
    if (ssid_len > sizeof(wc.sta.ssid)) {
        ssid_len = sizeof(wc.sta.ssid);
    }
    memcpy(wc.sta.ssid, ssid, ssid_len);
    size_t pass_len = strlen(pass);
    if (pass_len >= 8 && pass_len < sizeof(wc.sta.password)) {
        memcpy(wc.sta.password, pass, pass_len);
        wc.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
    } else {
        wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    esp_wifi_stop();
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "STA start failed: %s", esp_err_to_name(err));
        return false;
    }
    /* Keep RF current bursts modest on USB/battery-powered builds. */
    esp_wifi_set_max_tx_power(40); /* 10 dBm */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    ESP_LOGI(TAG, "station joining '%s' ...", ssid);
    for (int i = 0; i < 5; i++) {
        if (esp_wifi_connect() == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    bool got_ip = false;
    TickType_t begin = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(BOARD_WIFI_STA_TIMEOUT_MS);
    while ((xTaskGetTickCount() - begin) < timeout) {
        if (xSemaphoreTake(s_got_ip_sem, pdMS_TO_TICKS(100)) == pdTRUE) {
            got_ip = true;
            break;
        }
        if (s_sta_disconnected) {
            s_sta_disconnected = false;
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_wifi_connect();
        }
    }
    if (!got_ip) {
        ESP_LOGE(TAG, "station join '%s' timed out", ssid);
        esp_wifi_stop();
        return false;
    }
    snprintf(ip_out, ip_len, "%s", s_sta_ip);
    ESP_LOGI(TAG, "station joined '%s' ip=%s", ssid, ip_out);
    return true;
}

bool wifi_portal_start_sta(bool sd_present, char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    ensure_lock();
    if (s_httpd != NULL) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "Portal is active");
        }
        return false;
    }
    if (!ensure_wifi_stack()) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "WiFi init failed");
        }
        return false;
    }
    char ssid[33];
    char pass[65];
    if (!load_sta_config(ssid, sizeof(ssid), pass, sizeof(pass), NULL)) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "Set WiFi in Settings first");
        }
        return false;
    }
    char ip[16];
    if (!try_connect_sta(ssid, pass, ip, sizeof(ip))) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "WiFi join failed");
        }
        return false;
    }

    status_lock();
    memset(&s_status, 0, sizeof(s_status));
    s_status.active = true;
    s_status.sta = true;
    s_status.sd_present = sd_present;
    s_status.last_ok = true;
    snprintf(s_status.ssid, sizeof(s_status.ssid), "%s", ssid);
    snprintf(s_status.ip, sizeof(s_status.ip), "%s", ip);
    snprintf(s_status.last_message, sizeof(s_status.last_message),
             "Connected for core sync");
    status_unlock();
    ESP_LOGI(TAG, "station ready for core sync: SSID=%s ip=%s", ssid, ip);
    return true;
}

bool wifi_portal_start(bool sd_present)
{
    ensure_lock();
    if (s_httpd != NULL) {
        return true;
    }

    if (!ensure_wifi_stack()) {
        return false;
    }

    char ip_str[16] = "192.168.4.1";
    const char *display_ssid = BOARD_WIFI_AP_SSID;
    const char *display_pass = BOARD_WIFI_AP_PASS;
    bool sta_mode = false;

    char sta_ssid[33];
    char sta_pass[65];
    if (load_sta_config(sta_ssid, sizeof(sta_ssid), sta_pass,
                        sizeof(sta_pass), NULL)) {
        sta_mode = try_connect_sta(sta_ssid, sta_pass, ip_str,
                                   sizeof(ip_str));
        if (sta_mode) {
            display_ssid = sta_ssid;
            display_pass = "";
        } else {
            ESP_LOGW(TAG, "station join failed, falling back to SoftAP");
        }
    }

    if (!sta_mode) {
        const char *ssid = BOARD_WIFI_AP_SSID;
        const char *pass = BOARD_WIFI_AP_PASS;
        if (s_ap_netif == NULL) {
            s_ap_netif = esp_netif_create_default_wifi_ap();
            if (s_ap_netif == NULL) {
                ESP_LOGE(TAG, "AP netif create failed");
                return false;
            }
        }
        wifi_config_t wc = {0};
        snprintf((char *)wc.ap.ssid, sizeof(wc.ap.ssid), "%s", ssid);
        wc.ap.ssid_len = (uint8_t)strlen((char *)wc.ap.ssid);
        wc.ap.channel = 1;
        wc.ap.max_connection = 4;
        size_t pass_len = strlen(pass);
        if (pass_len >= 8 && pass_len < sizeof(wc.ap.password)) {
            memcpy(wc.ap.password, pass, pass_len);
            wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
        } else {
            wc.ap.authmode = WIFI_AUTH_OPEN;
            pass = "";
        }

        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_AP, &wc);
        }
        if (err == ESP_OK) {
            err = esp_wifi_start();
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SoftAP start failed: %s", esp_err_to_name(err));
            return false;
        }

        esp_netif_ip_info_t ipinfo;
        if (esp_netif_get_ip_info(s_ap_netif, &ipinfo) == ESP_OK &&
            ipinfo.ip.addr != 0) {
            snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ipinfo.ip));
        }
        display_ssid = ssid;
        display_pass = pass;
    }

    if (!start_httpd()) {
        esp_wifi_stop();
        return false;
    }

    status_lock();
    memset(&s_status, 0, sizeof(s_status));
    s_status.active = true;
    s_status.sta = sta_mode;
    s_status.sd_present = sd_present;
    s_status.last_ok = true;
    snprintf(s_status.ssid, sizeof(s_status.ssid), "%s", display_ssid);
    snprintf(s_status.password, sizeof(s_status.password), "%s", display_pass);
    snprintf(s_status.ip, sizeof(s_status.ip), "%s", ip_str);
    if (sta_mode) {
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 sd_present ? "Joined WiFi. Uploads go to SD card"
                            : "Joined WiFi. Uploads go to flash");
    } else {
        snprintf(s_status.last_message, sizeof(s_status.last_message),
                 sd_present ? "Ready: uploads go to SD card"
                            : "Ready: uploads go to internal flash");
    }
    status_unlock();

    if (sta_mode) {
        ESP_LOGI(TAG, "portal started (STA): SSID=%s ip=%s storage=%s",
                 display_ssid, ip_str, sd_present ? "SD" : "flash");
    } else {
        ESP_LOGI(TAG, "portal started (AP): SSID=%s pass=%s ip=%s storage=%s",
                 display_ssid, display_pass[0] ? display_pass : "(open)", ip_str,
                 sd_present ? "SD" : "flash");
    }
    return true;
}

void wifi_portal_stop(void)
{
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_stack_inited) {
        esp_wifi_stop();
    }
    status_lock();
    s_status.active = false;
    s_status.uploading = false;
    s_status.pct = 0;
    status_unlock();
}

bool wifi_portal_is_active(void)
{
    bool active;
    status_lock();
    active = s_status.active;
    status_unlock();
    return active;
}

void wifi_portal_get_status(wifi_portal_status_t *out)
{
    if (out == NULL) {
        return;
    }
    status_lock();
    *out = s_status;
    status_unlock();
    out->sd_present = sd_card_is_mounted();
}

bool wifi_portal_get_saved(char *ssid, size_t ssid_len, bool *from_nvs)
{
    char pass[65];
    return load_sta_config(ssid, ssid_len, pass, sizeof(pass), from_nvs);
}

bool wifi_portal_get_credentials(char *ssid, size_t ssid_len, char *pass,
                                 size_t pass_len, bool *from_nvs)
{
    return load_sta_config(ssid, ssid_len, pass, pass_len, from_nvs);
}

bool wifi_portal_forget(char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    return save_sta_config("", "", err != NULL ? err : (char[1]){0},
                           err != NULL ? err_len : 0);
}

bool wifi_portal_scan(wifi_scan_list_t *out, char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (out == NULL) {
        return false;
    }
    out->count = 0;
    if (!ensure_wifi_stack()) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "WiFi init failed");
        }
        return false;
    }
    esp_wifi_stop();
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e == ESP_OK) {
        e = esp_wifi_start();
    }
    if (e != ESP_OK) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "WiFi start failed");
        }
        return false;
    }
    wifi_scan_config_t sc = {0};
    sc.show_hidden = false;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 60;
    sc.scan_time.active.max = 120;
    e = esp_wifi_scan_start(&sc, true);
    if (e != ESP_OK) {
        esp_wifi_stop();
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "Scan failed");
        }
        return false;
    }
    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK) {
        num = 0;
    }
    if (num > 32) {
        num = 32;
    }
    wifi_ap_record_t *recs = NULL;
    if (num > 0) {
        recs = (wifi_ap_record_t *)calloc(num, sizeof(*recs));
        if (recs == NULL) {
            esp_wifi_stop();
            if (err != NULL && err_len > 0) {
                snprintf(err, err_len, "Out of memory");
            }
            return false;
        }
        uint16_t got = num;
        if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
            got = 0;
        }
        for (uint16_t i = 0; i < got; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (ssid[0] == '\0') {
                continue;
            }
            int found = -1;
            for (int j = 0; j < out->count; j++) {
                if (strcmp(out->items[j].ssid, ssid) == 0) {
                    found = j;
                    break;
                }
            }
            if (found >= 0) {
                if (recs[i].rssi > out->items[found].rssi) {
                    out->items[found].rssi = recs[i].rssi;
                    out->items[found].authmode = recs[i].authmode;
                }
                continue;
            }
            if (out->count >= WIFI_PORTAL_MAX_SCAN) {
                continue;
            }
            wifi_scan_ap_t *ap = &out->items[out->count++];
            memset(ap, 0, sizeof(*ap));
            snprintf(ap->ssid, sizeof(ap->ssid), "%s", ssid);
            ap->rssi = recs[i].rssi;
            ap->authmode = (uint8_t)recs[i].authmode;
        }
        free(recs);
    }
    esp_wifi_stop();
    /* Sort by signal strength, strongest first. */
    for (int i = 1; i < out->count; i++) {
        wifi_scan_ap_t key = out->items[i];
        int j = i - 1;
        while (j >= 0 && out->items[j].rssi < key.rssi) {
            out->items[j + 1] = out->items[j];
            j--;
        }
        out->items[j + 1] = key;
    }
    return true;
}

bool wifi_portal_connect_save(const char *ssid, const char *pass,
                              char *ip_out, size_t ip_len, char *err,
                              size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (ssid == NULL || ssid[0] == '\0') {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "SSID required");
        }
        return false;
    }
    size_t slen = strlen(ssid);
    if (slen > 32) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "SSID must be 1-32 bytes");
        }
        return false;
    }
    if (pass == NULL) {
        pass = "";
    }
    size_t plen = strlen(pass);
    if (plen > 0 && (plen < 8 || plen > 64)) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "Password must be 8-64 chars");
        }
        return false;
    }
    char ip[16] = "";
    if (!try_connect_sta(ssid, pass, ip, sizeof(ip))) {
        esp_wifi_stop();
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "WiFi join failed");
        }
        return false;
    }
    esp_wifi_stop();
    char save_err[48] = "";
    if (!save_sta_config(ssid, pass, save_err, sizeof(save_err))) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "%s", save_err);
        }
        return false;
    }
    if (ip_out != NULL && ip_len > 0) {
        snprintf(ip_out, ip_len, "%s", ip);
    }
    return true;
}
