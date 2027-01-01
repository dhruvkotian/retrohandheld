#include "wifi_portal.h"
#include "board_pins.h"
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

static bool has_gba_suffix(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".gba") == 0;
}

/* Percent-decode a query value and reduce it to a safe basename ending .gba. */
static bool sanitize_rom_name(const char *raw, char *out, size_t out_len)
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
    if (!has_gba_suffix(clean)) {
        if (ci + 4 >= sizeof(clean)) {
            return false;
        }
        memcpy(clean + ci, ".gba", 5);
        ci += 4;
    }
    if (ci >= out_len || ci > 110) {
        return false;
    }
    memcpy(out, clean, ci + 1);
    return true;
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

    uint8_t hdr[0xC0];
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
        if (hdr_len < sizeof(hdr)) {
            size_t copy = (size_t)n;
            if (copy > sizeof(hdr) - hdr_len) {
                copy = sizeof(hdr) - hdr_len;
            }
            memcpy(hdr + hdr_len, buf, copy);
            hdr_len += copy;
            if (hdr_len == sizeof(hdr) && hdr[0xB2] != 0x96) {
                ok = false;
                snprintf(err, err_len, "Not a valid GBA ROM (bad header)");
                break;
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

    if (ok && hdr_len < sizeof(hdr)) {
        ok = false;
        snprintf(err, err_len, "ROM too short for GBA header");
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
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content=\"width=device-width,initial-scale=1\">"
"<title>ESP32-S3 GBA ROM Uploader</title><style>"
"body{font-family:system-ui,sans-serif;background:#10141c;color:#e8eef7;"
"margin:0;padding:16px;max-width:760px;margin:auto}"
"h1{font-size:1.35rem;margin:8px 0 14px}"
"h2{font-size:1.05rem;margin:0 0 10px;color:#8fd3ff}"
".card{background:#1b2230;border:1px solid #2c374b;border-radius:10px;"
"padding:14px;margin-bottom:14px}"
".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin:6px 0}"
"input[type=file]{color:#e8eef7;max-width:100%}"
"button{background:#2f7de1;color:#fff;border:0;border-radius:7px;"
"padding:9px 14px;font-size:0.95rem;cursor:pointer}"
"button.del{background:#8a2b35;padding:5px 9px;font-size:0.8rem}"
"button:disabled{opacity:.5}"
".bar{height:12px;background:#0c1018;border-radius:6px;overflow:hidden;"
"margin:8px 0}"
"#bar{height:100%;width:0;background:#37c978;transition:width .15s}"
"#msg{min-height:1.2em;color:#ffd166;font-size:.9rem}"
"ul{list-style:none;padding:0;margin:0}"
"li{display:flex;justify-content:space-between;align-items:center;"
"gap:8px;padding:8px 0;border-bottom:1px solid #2a3446}"
".muted{color:#9aa8bd;font-size:.85rem}"
"code{background:#0c1018;padding:2px 5px;border-radius:4px}"
"</style></head><body>"
"<h1>ESP32-S3 Retro Handheld</h1>"
"<div class=card id=status>Loading...</div>"
"<div class=card><h2>Upload .gba ROM</h2>"
"<div class=muted>Uploads go to the microSD card when mounted, otherwise "
"they are installed into internal flash. Only one flash game fits.</div>"
"<div class=row><input type=file id=file accept=.gba multiple>"
"<button id=go onclick=upload()>Upload</button></div>"
"<div class=bar><div id=bar></div></div><div id=msg></div></div>"
"<div class=card><h2>ROMs on microSD</h2><ul id=list></ul></div>"
"<script>"
"const $=id=>document.getElementById(id);"
"function fmt(b){return b>1048576?(b/1048576).toFixed(1)+' MB':"
"(b/1024).toFixed(0)+' KB'}"
"async function getj(u){const r=await fetch(u);return r.json()}"
"async function refresh(){try{"
"const s=await getj('/api/status');"
"let h=(s.sta?'<b>Joined WiFi:</b> ':'<b>AP SSID:</b> ')+s.ssid+"
"(s.sta?'':' &nbsp; <b>Password:</b> '+s.pass);"
"h+='<br><b>Open:</b> http://'+s.ip+'/';"
"h+='<br><b>Destination:</b> '+(s.sd?'microSD card ('+fmt(s.free)+' free)':"
"'internal flash'+(s.flash_name?' (current: '+s.flash_name+')':''));"
"if(s.uploading){h+='<br><b>Uploading:</b> '+s.filename+' ('+s.pct+'%)';}"
"else if(s.message){h+='<br><b>Last result:</b> '+s.message;}"
"$('status').innerHTML=h;"
"if(!s.sd){$('list').innerHTML='<li class=muted>No SD card mounted</li>';return}"
"const files=await getj('/api/files');"
"const ul=$('list');ul.textContent='';"
"if(!files.length){ul.innerHTML='<li class=muted>No ROMs yet</li>';return}"
"for(const f of files){const li=document.createElement('li');"
"const sp=document.createElement('span');sp.textContent=f.name+' ';"
"const sz=document.createElement('span');sz.className='muted';"
"sz.textContent=fmt(f.size);sp.appendChild(sz);"
"const b=document.createElement('button');b.className='del';"
"b.textContent='Delete';b.onclick=async()=>{if(!confirm('Delete '+f.name+'?'))return;"
"await fetch('/api/delete?name='+encodeURIComponent(f.name),{method:'POST'});"
"refresh()};"
"li.appendChild(sp);li.appendChild(b);ul.appendChild(li);}"
"}catch(e){$('status').textContent='Portal busy: '+e}}"
"function uploadOne(f){return new Promise(res=>{"
"const x=new XMLHttpRequest();"
"x.open('POST','/upload?name='+encodeURIComponent(f.name));"
"x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);"
"$('bar').style.width=p+'%';$('msg').textContent='Uploading '+f.name+' '+p+'%'}};"
"x.onload=()=>{let r={};try{r=JSON.parse(x.responseText)}catch(e){};"
"$('msg').textContent=(r.ok?r.message:('Error: '+(r.error||x.statusText)));"
"res()};"
"x.onerror=()=>{$('msg').textContent='Network error uploading '+f.name;res()};"
"x.send(f)})}"
"async function upload(){const fs=$('file').files;if(!fs.length){"
"$('msg').textContent='Choose a .gba file first';return}"
"$('go').disabled=true;"
"for(const f of fs){$('bar').style.width='0%';await uploadOne(f)}"
"$('bar').style.width='0%';$('go').disabled=false;refresh()}"
"refresh();setInterval(()=>{if(!$('go').disabled)return;"
"getj('/api/status').then(s=>{if(s.uploading)$('msg').textContent="
"'Uploading '+s.filename+' '+s.pct+'%'}).catch(()=>{})},700);"
"</script></body></html>";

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

static bool is_gba_file(const char *name)
{
    return has_gba_suffix(name) && name[0] != '.';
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
                if (!is_gba_file(de->d_name)) {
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
    if (req->content_len <= 0 || (uint64_t)req->content_len > MAX_UPLOAD_SIZE ||
        req->content_len < 0xC0) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid ROM size\"}");
    }
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof(raw)) != ESP_OK ||
        !sanitize_rom_name(raw, name, sizeof(name))) {
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"Invalid file name\"}");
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

static const httpd_uri_t s_uris[] = {
    { .uri = "/", .method = HTTP_GET, .handler = root_handler },
    { .uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler },
    { .uri = "/api/files", .method = HTTP_GET, .handler = files_get_handler },
    { .uri = "/api/delete", .method = HTTP_POST, .handler = delete_post_handler },
    { .uri = "/upload", .method = HTTP_POST, .handler = upload_post_handler },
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
    hcfg.stack_size = 8192;
    hcfg.max_uri_handlers = 8;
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

static bool try_connect_sta(char *ip_out, size_t ip_len)
{
    const char *ssid = BOARD_WIFI_STA_SSID;
    const char *pass = BOARD_WIFI_STA_PASS;
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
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
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", ssid);
    size_t pass_len = strlen(pass);
    if (pass_len >= 8 && pass_len < sizeof(wc.sta.password)) {
        memcpy(wc.sta.password, pass, pass_len);
        wc.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
    } else {
        wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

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

bool wifi_portal_start(bool sd_present)
{
    ensure_lock();
    if (s_httpd != NULL) {
        return true;
    }

    if (!s_stack_inited) {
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
    }

    char ip_str[16] = "192.168.4.1";
    const char *display_ssid = BOARD_WIFI_AP_SSID;
    const char *display_pass = BOARD_WIFI_AP_PASS;
    bool sta_mode = false;

    if (BOARD_WIFI_STA_SSID[0] != '\0') {
        sta_mode = try_connect_sta(ip_str, sizeof(ip_str));
        if (sta_mode) {
            display_ssid = BOARD_WIFI_STA_SSID;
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
