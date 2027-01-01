#include "core_package.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "miniz.h"
#include "mbedtls/sha256.h"

#include "board_pins.h"
#include "sd_card.h"
#include "st7735.h"

static const char *TAG = "corepkg";

#define CORES_DIR SD_MOUNT_POINT "/cores"
#define INBOX_DIR SD_MOUNT_POINT "/cores/inbox"
#define TEMP_ZIP SD_MOUNT_POINT "/cores/.download.tmp"

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", msg != NULL ? msg : "Error");
    }
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t *alloc_mem(size_t size, bool prefer_psram)
{
    if (size == 0) {
        size = 1;
    }
    uint8_t *p = NULL;
    if (prefer_psram) {
        p = (uint8_t *)heap_caps_malloc(size,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p != NULL) {
            return p;
        }
    }
    return (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

static void free_mem(void *p)
{
    if (p != NULL) {
        free(p);
    }
}

static bool has_suffix_ci(const char *name, const char *suffix)
{
    size_t n = strlen(name);
    size_t s = strlen(suffix);
    return n >= s && strcasecmp(name + n - s, suffix) == 0;
}

/* ---- Manifest ----------------------------------------------------------- */

bool core_manifest_valid_id(const char *id)
{
    if (id == NULL || id[0] == '\0' || id[0] == '.' || id[0] == '-') {
        return false;
    }
    size_t n = strlen(id);
    if (n >= CORE_ID_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

static bool copy_string_field(cJSON *obj, const char *key, char *out,
                              size_t out_len, bool required,
                              char *err, size_t err_len)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it == NULL || cJSON_IsNull(it)) {
        if (required) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Manifest missing '%s'", key);
            set_err(err, err_len, msg);
            return false;
        }
        out[0] = '\0';
        return true;
    }
    if (!cJSON_IsString(it) || it->valuestring == NULL) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Manifest field '%s' invalid", key);
        set_err(err, err_len, msg);
        return false;
    }
    if (strlen(it->valuestring) >= out_len) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Manifest field '%s' too long", key);
        set_err(err, err_len, msg);
        return false;
    }
    snprintf(out, out_len, "%s", it->valuestring);
    return true;
}

static bool parse_string_list(cJSON *obj, const char *key,
                              char out[][8], int max_items, int *out_count,
                              bool want_dot, char *err, size_t err_len)
{
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) <= 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Manifest missing '%s'", key);
        set_err(err, err_len, msg);
        return false;
    }
    int count = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it) || it->valuestring == NULL ||
            it->valuestring[0] == '\0') {
            set_err(err, err_len, "Manifest list entry invalid");
            return false;
        }
        if (count >= max_items) {
            break;
        }
        const char *s = it->valuestring;
        size_t len = strlen(s);
        if (len >= 8) {
            set_err(err, err_len, "Manifest list entry too long");
            return false;
        }
        char tmp[10];
        size_t o = 0;
        if (want_dot && s[0] != '.') {
            tmp[o++] = '.';
        }
        for (size_t i = 0; i < len && o + 1 < sizeof(tmp); i++) {
            tmp[o++] = (char)tolower((unsigned char)s[i]);
        }
        tmp[o] = '\0';
        if (want_dot && o < 2) {
            set_err(err, err_len, "Manifest extension invalid");
            return false;
        }
        bool dup = false;
        for (int i = 0; i < count; i++) {
            if (strcmp(out[i], tmp) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            snprintf(out[count], 8, "%s", tmp);
            count++;
        }
    }
    if (count <= 0) {
        set_err(err, err_len, "Manifest list empty");
        return false;
    }
    *out_count = count;
    return true;
}

static bool parse_manifest_obj(cJSON *obj, core_manifest_t *out,
                               char *err, size_t err_len)
{
    if (obj == NULL || !cJSON_IsObject(obj)) {
        set_err(err, err_len, "Manifest is not a JSON object");
        return false;
    }
    memset(out, 0, sizeof(*out));

    cJSON *schema = cJSON_GetObjectItemCaseSensitive(obj, "schema");
    if (schema != NULL &&
        (!cJSON_IsNumber(schema) || schema->valueint != 1)) {
        set_err(err, err_len, "Unsupported package schema");
        return false;
    }
    cJSON *abi = cJSON_GetObjectItemCaseSensitive(obj, "abi");
    if (abi != NULL) {
        if (!cJSON_IsNumber(abi) || abi->valueint != 1) {
            set_err(err, err_len, "Unsupported core ABI version");
            return false;
        }
    }
    out->abi = 1;

    if (!copy_string_field(obj, "id", out->id, sizeof(out->id), true,
                           err, err_len) ||
        !copy_string_field(obj, "name", out->name, sizeof(out->name), true,
                           err, err_len) ||
        !copy_string_field(obj, "version", out->version,
                           sizeof(out->version), true, err, err_len) ||
        !copy_string_field(obj, "description", out->description,
                           sizeof(out->description), false, err, err_len)) {
        return false;
    }
    if (!core_manifest_valid_id(out->id)) {
        set_err(err, err_len, "Manifest id invalid");
        return false;
    }

    cJSON *fps = cJSON_GetObjectItemCaseSensitive(obj, "fps_milli");
    if (fps != NULL) {
        if (!cJSON_IsNumber(fps) || fps->valueint < 1000 ||
            fps->valueint > 1000000) {
            set_err(err, err_len, "Manifest fps_milli invalid");
            return false;
        }
        out->fps_milli = (uint32_t)fps->valueint;
    } else {
        out->fps_milli = 59728;
    }

    if (!parse_string_list(obj, "systems", out->systems,
                           CORE_MAX_SYSTEMS, &out->system_count, false,
                           err, err_len)) {
        return false;
    }
    if (!parse_string_list(obj, "extensions", out->extensions,
                           CORE_MAX_EXTENSIONS, &out->ext_count, true,
                           err, err_len)) {
        return false;
    }
    return true;
}

bool core_manifest_parse_json(const char *json, size_t len,
                              core_manifest_t *out,
                              char *err, size_t err_len)
{
    if (json == NULL || out == NULL || len == 0 ||
        len > CORE_MANIFEST_MAX) {
        set_err(err, err_len, "Invalid manifest buffer");
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == NULL) {
        set_err(err, err_len, "Manifest JSON parse failed");
        return false;
    }
    bool ok = parse_manifest_obj(root, out, err, err_len);
    cJSON_Delete(root);
    return ok;
}

/* ---- File helpers ------------------------------------------------------- */

static uint8_t *read_whole_file(const char *path, size_t max_len,
                                size_t *out_len,
                                char *err, size_t err_len, bool prefer_psram)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    st7735_bus_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        st7735_bus_unlock();
        char msg[80];
        snprintf(msg, sizeof(msg), "Cannot open %s", strrchr(path, '/')
                                                         ? strrchr(path, '/') + 1
                                                         : path);
        set_err(err, err_len, msg);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Seek failed");
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (uint64_t)sz > (uint64_t)max_len) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "File size invalid");
        return NULL;
    }
    rewind(f);
    uint8_t *buf = alloc_mem((size_t)sz + 1, prefer_psram);
    if (buf == NULL) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Out of memory reading file");
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    st7735_bus_unlock();
    if (got != (size_t)sz) {
        free_mem(buf);
        set_err(err, err_len, "Read failed");
        return NULL;
    }
    buf[got] = '\0';
    if (out_len != NULL) {
        *out_len = got;
    }
    return buf;
}

static bool write_file_locked(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    size_t put = fwrite(data, 1, len, f);
    int rc = fclose(f);
    return put == len && rc == 0;
}

static bool remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }
    DIR *dir = opendir(path);
    if (dir == NULL) {
        return false;
    }
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[300];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (!remove_tree(child)) {
            ok = false;
        }
    }
    closedir(dir);
    if (rmdir(path) != 0) {
        ok = false;
    }
    return ok;
}

/* ---- ZIP reader --------------------------------------------------------- */

typedef struct {
    uint16_t method;
    uint32_t crc;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t data_off;
} zip_entry_t;

/* Returns 1 when found, 0 when absent, -1 on malformed archive. */
static int zip_find(const uint8_t *zip, size_t zip_len, const char *want,
                    zip_entry_t *out, char *err, size_t err_len)
{
    if (zip == NULL || zip_len < 22) {
        set_err(err, err_len, "Not a valid zip archive");
        return -1;
    }
    size_t min = zip_len > (22u + 65535u) ? zip_len - 22u - 65535u : 0;
    size_t eocd = (size_t)-1;
    for (size_t i = zip_len - 22u + 1u; i > min; i--) {
        size_t pos = i - 1u;
        if (rd32(zip + pos) == 0x06054b50u) {
            eocd = pos;
            break;
        }
    }
    if (eocd == (size_t)-1) {
        set_err(err, err_len, "Not a zip archive (no EOCD)");
        return -1;
    }
    uint16_t entries = rd16(zip + eocd + 10);
    uint32_t cd_size = rd32(zip + eocd + 12);
    uint32_t cd_off = rd32(zip + eocd + 16);
    if ((uint64_t)cd_off + (uint64_t)cd_size > (uint64_t)zip_len ||
        entries == 0 || entries == 0xFFFFu) {
        set_err(err, err_len, "Unsupported zip directory");
        return -1;
    }
    size_t pos = (size_t)cd_off;
    size_t end = pos + (size_t)cd_size;
    for (uint16_t i = 0; i < entries; i++) {
        if (pos + 46 > end || rd32(zip + pos) != 0x02014b50u) {
            set_err(err, err_len, "Corrupt zip directory");
            return -1;
        }
        uint16_t flags = rd16(zip + pos + 8);
        uint16_t method = rd16(zip + pos + 10);
        uint32_t crc = rd32(zip + pos + 16);
        uint32_t comp = rd32(zip + pos + 20);
        uint32_t uncomp = rd32(zip + pos + 24);
        uint16_t nlen = rd16(zip + pos + 28);
        uint16_t elen = rd16(zip + pos + 30);
        uint16_t clen = rd16(zip + pos + 32);
        uint32_t lho = rd32(zip + pos + 42);
        if (pos + 46 + nlen + elen + clen > end) {
            set_err(err, err_len, "Corrupt zip entry");
            return -1;
        }
        const char *name = (const char *)(zip + pos + 46);
        if (strlen(want) == nlen && memcmp(name, want, nlen) == 0) {
            if (flags & 1u) {
                set_err(err, err_len, "Encrypted zip entries unsupported");
                return -1;
            }
            if ((uint64_t)lho + 30 > zip_len ||
                rd32(zip + lho) != 0x04034b50u) {
                set_err(err, err_len, "Corrupt zip local header");
                return -1;
            }
            uint16_t lnlen = rd16(zip + lho + 26);
            uint16_t lelen = rd16(zip + lho + 28);
            uint64_t data_off = (uint64_t)lho + 30 + lnlen + lelen;
            if (data_off + comp > zip_len) {
                set_err(err, err_len, "Corrupt zip payload");
                return -1;
            }
            out->method = method;
            out->crc = crc;
            out->comp_size = comp;
            out->uncomp_size = uncomp;
            out->data_off = (uint32_t)data_off;
            return 1;
        }
        pos += 46u + nlen + elen + clen;
    }
    return 0; /* entry not present */
}

static bool zip_extract(const uint8_t *zip, size_t zip_len, const char *name,
                        size_t max_size, uint8_t **out, size_t *out_len,
                        bool *found, char *err, size_t err_len)
{
    *out = NULL;
    *out_len = 0;
    *found = false;
    zip_entry_t e;
    int fr = zip_find(zip, zip_len, name, &e, err, err_len);
    if (fr < 0) {
        return false;
    }
    if (fr == 0) {
        return true;
    }
    *found = true;
    if (e.uncomp_size > max_size) {
        set_err(err, err_len, "Zip entry too large");
        return false;
    }
    uint8_t *buf = alloc_mem((size_t)e.uncomp_size + 1,
                             e.uncomp_size > 4096);
    if (buf == NULL) {
        set_err(err, err_len, "Out of memory unpacking package");
        return false;
    }
    if (e.method == 0) {
        if (e.comp_size != e.uncomp_size) {
            free_mem(buf);
            set_err(err, err_len, "Corrupt stored zip entry");
            return false;
        }
        memcpy(buf, zip + e.data_off, e.uncomp_size);
    } else if (e.method == 8) {
        size_t got = tinfl_decompress_mem_to_mem(
            buf, e.uncomp_size, zip + e.data_off, e.comp_size, 0);
        if (got != (size_t)e.uncomp_size) {
            free_mem(buf);
            set_err(err, err_len, "Zip decompression failed");
            return false;
        }
    } else {
        free_mem(buf);
        set_err(err, err_len, "Unsupported zip compression");
        return false;
    }
    buf[e.uncomp_size] = '\0';
    if (esp_rom_crc32_le(0, buf, e.uncomp_size) != e.crc) {
        free_mem(buf);
        set_err(err, err_len, "Zip CRC mismatch");
        return false;
    }
    *out = buf;
    *out_len = e.uncomp_size;
    return true;
}

bool core_package_peek_zip(const char *zip_path, core_manifest_t *out,
                           char *err, size_t err_len)
{
    if (zip_path == NULL || out == NULL) {
        set_err(err, err_len, "Invalid arguments");
        return false;
    }
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    size_t zip_len = 0;
    uint8_t *zip = read_whole_file(zip_path, CORE_ZIP_MAX_BYTES, &zip_len,
                                   err, err_len, true);
    if (zip == NULL) {
        return false;
    }
    uint8_t *manifest = NULL;
    size_t manifest_len = 0;
    bool found = false;
    bool ok = zip_extract(zip, zip_len, "manifest.json", CORE_MANIFEST_MAX,
                          &manifest, &manifest_len, &found, err, err_len);
    free_mem(zip);
    if (!ok || !found) {
        free_mem(manifest);
        if (ok && !found) {
            set_err(err, err_len, "Package has no manifest.json");
        }
        return false;
    }
    ok = core_manifest_parse_json((const char *)manifest, manifest_len,
                                  out, err, err_len);
    free_mem(manifest);
    return ok;
}

bool core_package_install_zip(const char *zip_path, core_entry_t *out,
                              char *err, size_t err_len)
{
    if (zip_path == NULL || out == NULL) {
        set_err(err, err_len, "Invalid arguments");
        return false;
    }
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (!sd_card_is_mounted()) {
        set_err(err, err_len, "No SD card mounted");
        return false;
    }
    uint64_t total = 0, free_bytes = 0;
    if (sd_card_info(&total, &free_bytes) == ESP_OK && total > 0 &&
        free_bytes < 256u * 1024u) {
        set_err(err, err_len, "Not enough free space on SD card");
        return false;
    }

    size_t zip_len = 0;
    uint8_t *zip = read_whole_file(zip_path, CORE_ZIP_MAX_BYTES, &zip_len,
                                   err, err_len, true);
    if (zip == NULL) {
        return false;
    }

    uint8_t *manifest_raw = NULL;
    size_t manifest_raw_len = 0;
    uint8_t *core_bin = NULL;
    size_t core_len = 0;
    uint8_t *icon = NULL;
    size_t icon_len = 0;
    uint8_t *license = NULL;
    size_t license_len = 0;
    bool found = false;
    bool ok = false;
    core_manifest_t manifest;
    memset(&manifest, 0, sizeof(manifest));

    if (!zip_extract(zip, zip_len, "manifest.json", CORE_MANIFEST_MAX,
                     &manifest_raw, &manifest_raw_len, &found, err, err_len)) {
        goto done;
    }
    if (!found) {
        set_err(err, err_len, "Package has no manifest.json");
        goto done;
    }
    if (!core_manifest_parse_json((const char *)manifest_raw, manifest_raw_len,
                                  &manifest, err, err_len)) {
        goto done;
    }
    if (!zip_extract(zip, zip_len, "core.bin", 2u * 1024u * 1024u,
                     &core_bin, &core_len, &found, err, err_len)) {
        goto done;
    }
    if (!found) {
        set_err(err, err_len, "Package has no core.bin");
        goto done;
    }
    if (core_len < 64 || core_bin[0] != 0x7f || core_bin[1] != 'E' ||
        core_bin[2] != 'L' || core_bin[3] != 'F' ||
        core_bin[4] != 1 || core_bin[5] != 1) {
        set_err(err, err_len, "core.bin is not a 32-bit ELF");
        goto done;
    }
    uint16_t e_type = rd16(core_bin + 16);
    uint16_t e_machine = rd16(core_bin + 18);
    if (e_type != 3 || e_machine != 94) {
        set_err(err, err_len, "core.bin is not an Xtensa PIE");
        goto done;
    }
    /* Optional files are best effort; a corrupt optional entry is ignored. */
    char opt_err[32] = "";
    (void)zip_extract(zip, zip_len, "icon.png", 256u * 1024u,
                      &icon, &icon_len, &found, opt_err, sizeof(opt_err));
    if (!found) {
        icon = NULL;
        icon_len = 0;
    }
    opt_err[0] = '\0';
    (void)zip_extract(zip, zip_len, "LICENSE", 128u * 1024u,
                      &license, &license_len, &found, opt_err, sizeof(opt_err));
    if (!found) {
        license = NULL;
        license_len = 0;
    }

    char dir[160], tmp_dir[180];
    snprintf(dir, sizeof(dir), "%s/%s", CORES_DIR, manifest.id);
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/.tmp_%s", CORES_DIR, manifest.id);

    st7735_bus_lock();
    (void)mkdir(CORES_DIR, 0775);
    (void)mkdir(INBOX_DIR, 0775);
    remove_tree(tmp_dir);
    bool wrote = (mkdir(tmp_dir, 0775) == 0);
    if (wrote) {
        char path[320];
        snprintf(path, sizeof(path), "%s/manifest.json", tmp_dir);
        wrote = write_file_locked(path, manifest_raw, manifest_raw_len);
    }
    if (wrote) {
        char path[320];
        snprintf(path, sizeof(path), "%s/core.bin", tmp_dir);
        wrote = write_file_locked(path, core_bin, core_len);
    }
    if (wrote && icon != NULL && icon_len > 0) {
        char path[320];
        snprintf(path, sizeof(path), "%s/icon.png", tmp_dir);
        if (!write_file_locked(path, icon, icon_len)) {
            ESP_LOGW(TAG, "icon write failed");
        }
    }
    if (wrote && license != NULL && license_len > 0) {
        char path[320];
        snprintf(path, sizeof(path), "%s/LICENSE", tmp_dir);
        if (!write_file_locked(path, license, license_len)) {
            ESP_LOGW(TAG, "LICENSE write failed");
        }
    }
    if (!wrote) {
        remove_tree(tmp_dir);
        st7735_bus_unlock();
        set_err(err, err_len, "Cannot write core files to SD card");
        sd_card_note_io_failure("core install");
        goto done;
    }
    char old_dir[180];
    snprintf(old_dir, sizeof(old_dir), "%s/.old_%s", CORES_DIR, manifest.id);
    remove_tree(old_dir);
    bool had_old = (rename(dir, old_dir) == 0);
    if (rename(tmp_dir, dir) != 0) {
        if (had_old) {
            (void)rename(old_dir, dir);
        }
        remove_tree(tmp_dir);
        st7735_bus_unlock();
        set_err(err, err_len, "Cannot finalise core install");
        sd_card_note_io_failure("core install rename");
        goto done;
    }
    if (had_old) {
        remove_tree(old_dir);
    }
    st7735_bus_unlock();

    memset(out, 0, sizeof(*out));
    out->manifest = manifest;
    out->installed = true;
    out->valid = true;
    out->builtin = false;
    out->from_inbox = false;
    snprintf(out->dir, sizeof(out->dir), "%s", dir);
    out->core_size = (uint32_t)core_len;
    ok = true;
    ESP_LOGI(TAG, "installed core %s %s (%u bytes core)",
             manifest.id, manifest.version, (unsigned)core_len);

done:
    free_mem(zip);
    free_mem(manifest_raw);
    free_mem(core_bin);
    free_mem(icon);
    free_mem(license);
    return ok;
}

bool core_package_uninstall(const char *id, char *err, size_t err_len)
{
    if (!core_manifest_valid_id(id) || strcmp(id, "gba") == 0) {
        set_err(err, err_len, "Cannot remove built-in core");
        return false;
    }
    if (!sd_card_is_mounted()) {
        set_err(err, err_len, "No SD card mounted");
        return false;
    }
    char dir[160];
    snprintf(dir, sizeof(dir), "%s/%s", CORES_DIR, id);
    st7735_bus_lock();
    bool ok = remove_tree(dir);
    st7735_bus_unlock();
    if (!ok) {
        set_err(err, err_len, "Delete failed");
        sd_card_note_io_failure("core uninstall");
        return false;
    }
    ESP_LOGI(TAG, "uninstalled core %s", id);
    return true;
}

bool core_package_delete_inbox(const char *zip_name, char *err, size_t err_len)
{
    if (zip_name == NULL || zip_name[0] == '\0' ||
        strchr(zip_name, '/') != NULL || strchr(zip_name, '\\') != NULL ||
        strcmp(zip_name, ".") == 0 || strcmp(zip_name, "..") == 0) {
        set_err(err, err_len, "Invalid package name");
        return false;
    }
    if (!sd_card_is_mounted()) {
        set_err(err, err_len, "No SD card mounted");
        return false;
    }
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", INBOX_DIR, zip_name);
    st7735_bus_lock();
    int rc = unlink(path);
    st7735_bus_unlock();
    if (rc != 0) {
        set_err(err, err_len, "Delete failed");
        return false;
    }
    return true;
}

/* ---- Store scan --------------------------------------------------------- */

static int ext_compare(const void *a, const void *b)
{
    const core_entry_t *ca = (const core_entry_t *)a;
    const core_entry_t *cb = (const core_entry_t *)b;
    return strcasecmp(ca->manifest.name, cb->manifest.name);
}

static void add_builtin_gba(core_list_t *list)
{
    if (list->count >= CORE_MAX_ENTRIES) {
        return;
    }
    core_entry_t *e = &list->items[list->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->manifest.id, sizeof(e->manifest.id), "gba");
    snprintf(e->manifest.name, sizeof(e->manifest.name), "Game Boy Advance");
    snprintf(e->manifest.version, sizeof(e->manifest.version), "built-in");
    snprintf(e->manifest.description, sizeof(e->manifest.description),
             "Built-in GBA core");
    e->manifest.abi = 1;
    e->manifest.fps_milli = 59728;
    snprintf(e->manifest.systems[0], sizeof(e->manifest.systems[0]), "gba");
    e->manifest.system_count = 1;
    snprintf(e->manifest.extensions[0], sizeof(e->manifest.extensions[0]),
             ".gba");
    e->manifest.ext_count = 1;
    e->builtin = true;
    e->installed = true;
    e->valid = true;
    snprintf(e->dir, sizeof(e->dir), "firmware");
}

static void scan_installed(core_list_t *list)
{
    DIR *dir = opendir(CORES_DIR);
    if (dir == NULL) {
        return;
    }
    int external_start = list->count;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && list->count < CORE_MAX_ENTRIES) {
        if (de->d_name[0] == '.' || strcmp(de->d_name, "inbox") == 0) {
            continue;
        }
        char dir_path[224];
        snprintf(dir_path, sizeof(dir_path), "%s/%.31s", CORES_DIR, de->d_name);
        struct stat st;
        if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        core_entry_t *e = &list->items[list->count];
        memset(e, 0, sizeof(*e));
        e->installed = true;
        snprintf(e->manifest.id, sizeof(e->manifest.id), "%.31s", de->d_name);
        snprintf(e->manifest.name, sizeof(e->manifest.name), "%.47s",
                 de->d_name);
        snprintf(e->dir, sizeof(e->dir), "%s", dir_path);

        char manifest_path[260];
        snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json",
                 dir_path);
        char core_path[260];
        snprintf(core_path, sizeof(core_path), "%s/core.bin", dir_path);
        struct stat cst;
        if (stat(core_path, &cst) == 0) {
            e->core_size = (uint32_t)cst.st_size;
        }

        size_t mlen = 0;
        char errbuf[64] = "";
        uint8_t *raw = read_whole_file(manifest_path, CORE_MANIFEST_MAX,
                                       &mlen, errbuf, sizeof(errbuf), false);
        if (raw == NULL) {
            snprintf(e->error, sizeof(e->error), "Missing manifest");
            e->valid = false;
        } else {
            core_manifest_t m;
            if (core_manifest_parse_json((const char *)raw, mlen, &m,
                                         errbuf, sizeof(errbuf))) {
                e->manifest = m;
                e->valid = true;
            } else {
                snprintf(e->error, sizeof(e->error), "%s", errbuf);
                e->valid = false;
            }
            free_mem(raw);
        }
        list->count++;
    }
    closedir(dir);
    int ext_count = list->count - external_start;
    if (ext_count > 1) {
        qsort(&list->items[external_start], (size_t)ext_count,
              sizeof(list->items[0]), ext_compare);
    }
}

static void add_inbox_entry(core_list_t *list, const char *name)
{
    if (list->count >= CORE_MAX_ENTRIES) {
        return;
    }
    core_entry_t *e = &list->items[list->count];
    memset(e, 0, sizeof(*e));
    e->from_inbox = true;
    e->installed = false;
    e->builtin = false;
    snprintf(e->zip_name, sizeof(e->zip_name), "%s", name);
    snprintf(e->zip_path, sizeof(e->zip_path), "%s/%s", INBOX_DIR, name);
    struct stat st;
    if (stat(e->zip_path, &st) == 0) {
        e->core_size = (uint32_t)st.st_size;
    }
    char errbuf[64] = "";
    if (core_package_peek_zip(e->zip_path, &e->manifest, errbuf,
                              sizeof(errbuf))) {
        e->valid = true;
        e->installed = false;
    } else {
        e->valid = false;
        snprintf(e->manifest.id, sizeof(e->manifest.id), "inbox");
        snprintf(e->manifest.name, sizeof(e->manifest.name), "%.47s", name);
        snprintf(e->manifest.version, sizeof(e->manifest.version), "INBOX");
        snprintf(e->error, sizeof(e->error), "%s", errbuf);
    }
    list->count++;
    list->inbox_count++;
}

static void scan_inbox(core_list_t *list)
{
    DIR *dir = opendir(INBOX_DIR);
    if (dir == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.' || !has_suffix_ci(de->d_name, ".zip")) {
            continue;
        }
        add_inbox_entry(list, de->d_name);
    }
    closedir(dir);
}

void core_store_scan(core_list_t *list)
{
    if (list == NULL) {
        return;
    }
    memset(list, 0, sizeof(*list));
    add_builtin_gba(list);
    if (!sd_card_is_mounted()) {
        return;
    }
    st7735_bus_lock();
    (void)mkdir(CORES_DIR, 0775);
    (void)mkdir(INBOX_DIR, 0775);
    scan_installed(list);
    scan_inbox(list);
    st7735_bus_unlock();
    ESP_LOGI(TAG, "store: %d entries (%d inbox)", list->count,
             list->inbox_count);
}

const core_entry_t *core_store_find(const core_list_t *list, const char *id)
{
    if (list == NULL || id == NULL) {
        return NULL;
    }
    for (int i = 0; i < list->count; i++) {
        const core_entry_t *e = &list->items[i];
        if (e->installed && e->valid && !e->from_inbox &&
            strcmp(e->manifest.id, id) == 0) {
            return e;
        }
    }
    return NULL;
}

bool core_entry_supports_file(const core_entry_t *e, const char *filename)
{
    if (e == NULL || !e->valid || e->from_inbox || filename == NULL) {
        return false;
    }
    const char *dot = strrchr(filename, '.');
    if (dot == NULL) {
        return false;
    }
    for (int i = 0; i < e->manifest.ext_count; i++) {
        if (strcasecmp(dot, e->manifest.extensions[i]) == 0) {
            return true;
        }
    }
    return false;
}

const core_entry_t *core_store_match_rom(const core_list_t *list,
                                         const char *rom_name)
{
    if (list == NULL || rom_name == NULL) {
        return NULL;
    }
    for (int i = 0; i < list->count; i++) {
        const core_entry_t *e = &list->items[i];
        if (core_entry_supports_file(e, rom_name)) {
            return e;
        }
    }
    return NULL;
}

const char *core_system_for_file(const char *filename)
{
    const char *dot = filename != NULL ? strrchr(filename, '.') : NULL;
    if (dot == NULL) {
        return "?";
    }
    if (strcasecmp(dot, ".gba") == 0) {
        return "GBA";
    }
    if (strcasecmp(dot, ".gbc") == 0) {
        return "GBC";
    }
    if (strcasecmp(dot, ".gb") == 0) {
        return "GB";
    }
    if (strcasecmp(dot, ".nes") == 0) {
        return "NES";
    }
    if (strcasecmp(dot, ".sms") == 0) {
        return "SMS";
    }
    if (strcasecmp(dot, ".gg") == 0) {
        return "GG";
    }
    if (strcasecmp(dot, ".sg") == 0) {
        return "SG-1000";
    }
    if (strcasecmp(dot, ".a26") == 0 || strcasecmp(dot, ".bin") == 0) {
        return "A2600";
    }
    return "?";
}

/* ---- Remote catalog ----------------------------------------------------- */

static bool http_get_to_mem(const char *url, size_t max_len,
                            uint8_t **out, size_t *out_len,
                            char *err, size_t err_len)
{
    *out = NULL;
    *out_len = 0;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        set_err(err, err_len, "HTTP init failed");
        return false;
    }
    esp_http_client_set_header(client, "User-Agent", "retrohandheld");
    esp_err_t herr = esp_http_client_open(client, 0);
    if (herr != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed (%s): %s", esp_err_to_name(herr), url);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Network connect failed");
        return false;
    }
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        char msg[48];
        snprintf(msg, sizeof(msg), "Server returned HTTP %d", status);
        set_err(err, err_len, msg);
        return false;
    }
    if (content_len > (int64_t)max_len) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Response too large");
        return false;
    }
    uint8_t *buf = alloc_mem(max_len + 1, true);
    if (buf == NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Out of memory for response");
        return false;
    }
    size_t total = 0;
    bool ok = true;
    while (total < max_len) {
        int want = (int)((max_len - total) > 4096 ? 4096 : max_len - total);
        int n = esp_http_client_read(client, (char *)buf + total, want);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            ok = false;
            set_err(err, err_len, "Network read failed");
            break;
        }
        total += (size_t)n;
    }
    if (ok && total >= max_len) {
        ok = false;
        set_err(err, err_len, "Response too large");
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (!ok) {
        free_mem(buf);
        return false;
    }
    buf[total] = '\0';
    *out = buf;
    *out_len = total;
    return true;
}

static void hex_digest(const uint8_t digest[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[64] = '\0';
}

static bool download_zip(const char *url, const char *expected_sha,
                         int64_t expected_size, const char *tmp_path,
                         char *err, size_t err_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        set_err(err, err_len, "HTTP init failed");
        return false;
    }
    esp_http_client_set_header(client, "User-Agent", "retrohandheld");
    esp_err_t herr = esp_http_client_open(client, 0);
    if (herr != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed (%s): %s", esp_err_to_name(herr), url);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Network connect failed");
        return false;
    }
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        char msg[48];
        snprintf(msg, sizeof(msg), "Server returned HTTP %d", status);
        set_err(err, err_len, msg);
        return false;
    }
    if (content_len > (int64_t)CORE_ZIP_MAX_BYTES) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Core package too large");
        return false;
    }

    uint8_t *io = alloc_mem(4096, false);
    if (io == NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Out of memory");
        return false;
    }

    st7735_bus_lock();
    FILE *f = fopen(tmp_path, "wb");
    st7735_bus_unlock();
    if (f == NULL) {
        free_mem(io);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        set_err(err, err_len, "Cannot create temp file on SD");
        return false;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    bool ok = true;
    size_t total = 0;
    while (ok) {
        int n = esp_http_client_read(client, (char *)io, 4096);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            ok = false;
            set_err(err, err_len, "Download interrupted");
            break;
        }
        total += (size_t)n;
        if (total > CORE_ZIP_MAX_BYTES) {
            ok = false;
            set_err(err, err_len, "Core package too large");
            break;
        }
        mbedtls_sha256_update(&sha, io, (size_t)n);
        st7735_bus_lock();
        size_t put = fwrite(io, 1, (size_t)n, f);
        st7735_bus_unlock();
        if (put != (size_t)n) {
            ok = false;
            set_err(err, err_len, "SD card write failed");
            sd_card_note_io_failure("core download");
            break;
        }
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);

    st7735_bus_lock();
    int close_rc = fclose(f);
    if (close_rc != 0 && ok) {
        ok = false;
        set_err(err, err_len, "SD card close failed");
    }
    st7735_bus_unlock();
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free_mem(io);

    if (ok && content_len >= 0 && total != (size_t)content_len) {
        ok = false;
        set_err(err, err_len, "Download incomplete");
    }
    if (ok && expected_size >= 0 && (int64_t)total != expected_size) {
        ok = false;
        set_err(err, err_len, "Core package size mismatch");
    }
    if (ok && expected_sha != NULL && expected_sha[0] != '\0') {
        char got[65];
        hex_digest(digest, got);
        if (strcasecmp(got, expected_sha) != 0) {
            ok = false;
            set_err(err, err_len, "SHA-256 checksum mismatch");
        }
    }
    if (!ok) {
        st7735_bus_lock();
        unlink(tmp_path);
        st7735_bus_unlock();
    }
    return ok;
}

static void build_relative_url(const char *base_url, const char *rel,
                               char *out, size_t out_len)
{
    if (strncasecmp(rel, "http://", 7) == 0 ||
        strncasecmp(rel, "https://", 8) == 0) {
        snprintf(out, out_len, "%s", rel);
        return;
    }
    if (rel[0] == '/') {
        const char *scheme = strstr(base_url, "://");
        if (scheme != NULL) {
            const char *host = scheme + 3;
            const char *slash = strchr(host, '/');
            size_t host_len = slash != NULL ? (size_t)(slash - base_url)
                                            : strlen(base_url);
            snprintf(out, out_len, "%.*s%s", (int)host_len, base_url, rel);
            return;
        }
    }
    const char *last = strrchr(base_url, '/');
    size_t dir_len = last != NULL ? (size_t)(last - base_url + 1) : 0;
    snprintf(out, out_len, "%.*s%s", (int)dir_len, base_url, rel);
}

bool core_remote_sync(const char *registry_url,
                      core_sync_progress_cb_t cb, void *ctx,
                      int *installed_count, int *updated_count,
                      char *err, size_t err_len)
{
    if (installed_count != NULL) {
        *installed_count = 0;
    }
    if (updated_count != NULL) {
        *updated_count = 0;
    }
    if (err != NULL && err_len > 0) {
        err[0] = '\0';
    }
    if (!sd_card_is_mounted()) {
        set_err(err, err_len, "No SD card mounted");
        return false;
    }
    if (registry_url == NULL || registry_url[0] == '\0') {
        registry_url = RETRO_CORE_REGISTRY_URL;
    }
    if (cb != NULL) {
        cb("Connecting", 5, ctx);
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (!http_get_to_mem(registry_url, 65536, &raw, &raw_len, err, err_len)) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength((const char *)raw, raw_len);
    free_mem(raw);
    if (root == NULL) {
        set_err(err, err_len, "Registry JSON invalid");
        return false;
    }
    cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
    if (schema != NULL &&
        (!cJSON_IsNumber(schema) || schema->valueint != 1)) {
        cJSON_Delete(root);
        set_err(err, err_len, "Unsupported registry schema");
        return false;
    }
    cJSON *cores = cJSON_GetObjectItemCaseSensitive(root, "cores");
    if (!cJSON_IsArray(cores)) {
        cJSON_Delete(root);
        set_err(err, err_len, "Registry has no cores list");
        return false;
    }

    core_list_t *list = (core_list_t *)alloc_mem(sizeof(core_list_t), true);
    if (list == NULL) {
        cJSON_Delete(root);
        set_err(err, err_len, "Out of memory");
        return false;
    }
    core_store_scan(list);

    int count = cJSON_GetArraySize(cores);
    int did_install = 0;
    int did_update = 0;
    int done = 0;
    bool any_error = false;
    char first_err[96] = "";
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, cores) {
        done++;
        int pct = 10 + (count > 0 ? (done - 1) * 80 / count : 0);
        if (cb != NULL) {
            cb("Checking catalog", pct, ctx);
        }
        if (!cJSON_IsObject(it)) {
            continue;
        }
        core_manifest_t m;
        char perr[80] = "";
        if (!parse_manifest_obj(it, &m, perr, sizeof(perr))) {
            ESP_LOGW(TAG, "registry entry skipped: %s", perr);
            continue;
        }
        if (strcmp(m.id, "gba") == 0) {
            continue; /* built-in */
        }
        cJSON *url_it = cJSON_GetObjectItemCaseSensitive(it, "url");
        cJSON *sha_it = cJSON_GetObjectItemCaseSensitive(it, "sha256");
        cJSON *size_it = cJSON_GetObjectItemCaseSensitive(it, "size");
        if (!cJSON_IsString(url_it) || url_it->valuestring == NULL ||
            url_it->valuestring[0] == '\0') {
            ESP_LOGW(TAG, "registry entry %s missing url", m.id);
            continue;
        }
        if (!cJSON_IsString(sha_it) || sha_it->valuestring == NULL ||
            strlen(sha_it->valuestring) != 64) {
            ESP_LOGW(TAG, "registry entry %s missing/invalid sha256", m.id);
            continue;
        }
        const char *sha = sha_it->valuestring;
        int64_t expected_size = -1;
        if (size_it != NULL) {
            if (!cJSON_IsNumber(size_it) || size_it->valuedouble <= 0 ||
                size_it->valuedouble > (double)CORE_ZIP_MAX_BYTES) {
                ESP_LOGW(TAG, "registry entry %s has invalid size", m.id);
                continue;
            }
            expected_size = (int64_t)size_it->valuedouble;
        }

        const core_entry_t *cur = core_store_find(list, m.id);
        if (cur != NULL && strcmp(cur->manifest.version, m.version) == 0) {
            continue; /* up to date */
        }
        bool updating = (cur != NULL);
        char label[64];
        snprintf(label, sizeof(label), "%s %s",
                 updating ? "Updating" : "Installing", m.name);
        if (cb != NULL) {
            cb(label, pct, ctx);
        }
        char url[320];
        build_relative_url(registry_url, url_it->valuestring, url,
                           sizeof(url));
        char full_err[96] = "";
        if (!download_zip(url, sha, expected_size, TEMP_ZIP, full_err,
                          sizeof(full_err))) {
            ESP_LOGE(TAG, "download %s failed: %s", m.id, full_err);
            if (!any_error) {
                snprintf(first_err, sizeof(first_err), "%s", full_err);
                any_error = true;
            }
            continue;
        }
        core_entry_t installed;
        if (!core_package_install_zip(TEMP_ZIP, &installed, full_err,
                                      sizeof(full_err))) {
            ESP_LOGE(TAG, "install %s failed: %s", m.id, full_err);
            if (!any_error) {
                snprintf(first_err, sizeof(first_err), "%s", full_err);
                any_error = true;
            }
        } else if (updating) {
            did_update++;
        } else {
            did_install++;
        }
        st7735_bus_lock();
        unlink(TEMP_ZIP);
        st7735_bus_unlock();
        /* refresh installed state before the next catalog item */
        core_store_scan(list);
    }
    free_mem(list);
    cJSON_Delete(root);
    if (installed_count != NULL) {
        *installed_count = did_install;
    }
    if (updated_count != NULL) {
        *updated_count = did_update;
    }
    if (cb != NULL) {
        cb("Done", 100, ctx);
    }
    if (any_error && did_install == 0 && did_update == 0) {
        set_err(err, err_len, first_err);
        return false;
    }
    if (any_error) {
        ESP_LOGW(TAG, "sync completed with errors: %s", first_err);
    }
    return true;
}
