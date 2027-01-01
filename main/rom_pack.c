#include "rom_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_pins.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sd_card.h"
#include "esp_mmu_map.h"
#include "esp32s3/rom/cache.h"
#include "soc/ext_mem_defs.h"
#include "spi_flash_mmap.h"

static const char *TAG = "rom_pack";

#define ROM_PAGE 65536u
#define ROM_MAX_PAGES 512u
#define MAP_ZERO 0xFFFFu
#define ESPGBA_M4A_FREQ_IDX 2u

#define NVS_NS "espgba"
#define NVS_KEY_NAME "romname"
#define NVS_KEY_CODE "romcode"
#define RP_KEY_ROM_SIZE "romsize"
#define NVS_KEY_MAP "rommap"
#define NVS_KEY_PAGES "rompages"
#define NVS_KEY_ZSLOT "romzslot"
#define NVS_KEY_M4A "m4afreq"

static uint16_t s_map[ROM_MAX_PAGES];
static uint16_t s_check_map[ROM_MAX_PAGES];
static int s_map_pages[ROM_MAX_PAGES];
static void *s_mapped_ptr;
static bool s_mapped;

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", msg);
    }
}

#define WRITE_CHUNK 8192u

/* Flash writes/reads must not use a PSRAM source/destination directly: the
 * flash driver considers GPSPI able to DMA from any mapped address and runs
 * with the cache (and thus octal PSRAM access) suspended. Stage through a
 * small internal-RAM buffer in bounded chunks instead. */
static esp_err_t flash_write_page(const esp_partition_t *part, uint32_t slot,
                                  const uint8_t *src, uint8_t *wbuf)
{
    size_t base = (size_t)slot * ROM_PAGE;
    for (size_t off = 0; off < ROM_PAGE; off += WRITE_CHUNK) {
        memcpy(wbuf, src + off, WRITE_CHUNK);
        esp_err_t err = esp_partition_write(part, base + off, wbuf, WRITE_CHUNK);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static bool flash_page_equals(const esp_partition_t *part, uint32_t slot,
                              const uint8_t *expect, uint8_t *wbuf)
{
    size_t base = (size_t)slot * ROM_PAGE;
    for (size_t off = 0; off < ROM_PAGE; off += WRITE_CHUNK) {
        if (esp_partition_read(part, base + off, wbuf, WRITE_CHUNK) != ESP_OK) {
            return false;
        }
        if (memcmp(wbuf, expect + off, WRITE_CHUNK) != 0) {
            return false;
        }
    }
    return true;
}

static uint32_t patch_m4a_page(uint8_t *buf)
{
    uint32_t hits = 0;
    uint32_t *w = (uint32_t *)buf;
    for (uint32_t i = 0; i < ROM_PAGE / 4; i++) {
        if (w[i] == 0x0094C500u) {
            w[i] = 0x0090C500u | ((uint32_t)ESPGBA_M4A_FREQ_IDX << 16);
            hits++;
        }
    }
    return hits;
}

static void progress(rom_progress_cb_t cb, void *ctx, const char *label, int pct)
{
    if (cb != NULL) {
        cb(label, pct, ctx);
    }
}

void rom_invalidate_flashed(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, NVS_KEY_NAME);
    nvs_erase_key(h, NVS_KEY_CODE);
    nvs_erase_key(h, RP_KEY_ROM_SIZE);
    nvs_erase_key(h, NVS_KEY_MAP);
    nvs_erase_key(h, NVS_KEY_PAGES);
    nvs_erase_key(h, NVS_KEY_ZSLOT);
    nvs_erase_key(h, NVS_KEY_M4A);
    nvs_commit(h);
    nvs_close(h);
}

uint32_t rom_get_flashed_size(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    uint32_t v = 0;
    nvs_get_u32(h, RP_KEY_ROM_SIZE, &v);
    nvs_close(h);
    return v;
}

/* Return true if NVS contains a complete, self-consistent packed ROM record
 * and the first page in flash still carries a valid matching GBA header. */
static bool flash_record_valid(const esp_partition_t *part,
                               char *out_name, size_t out_name_len,
                               uint32_t *out_size)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    char stored_name[128] = {0};
    char stored_code[8] = {0};
    size_t nsz = sizeof(stored_name);
    size_t csz = sizeof(stored_code);
    uint32_t stored_size = 0;
    uint32_t n_pages = 0;
    uint32_t zero_slot = 0;
    uint8_t m4a = 4;
    size_t msz = sizeof(s_check_map);

    esp_err_t e_name = nvs_get_str(h, NVS_KEY_NAME, stored_name, &nsz);
    esp_err_t e_code = nvs_get_str(h, NVS_KEY_CODE, stored_code, &csz);
    esp_err_t e_size = nvs_get_u32(h, RP_KEY_ROM_SIZE, &stored_size);
    esp_err_t e_m4a = nvs_get_u8(h, NVS_KEY_M4A, &m4a);
    esp_err_t e_pages = nvs_get_u32(h, NVS_KEY_PAGES, &n_pages);
    esp_err_t e_zslot = nvs_get_u32(h, NVS_KEY_ZSLOT, &zero_slot);
    esp_err_t e_map = nvs_get_blob(h, NVS_KEY_MAP, s_check_map, &msz);
    nvs_close(h);

    if (e_name != ESP_OK || e_code != ESP_OK || e_size != ESP_OK ||
        e_m4a != ESP_OK || e_pages != ESP_OK || e_zslot != ESP_OK ||
        e_map != ESP_OK) {
        return false;
    }
    if (stored_name[0] == '\0' || strlen(stored_code) < 4 ||
        stored_size < 0xC0 || stored_size > ROM_MAX_PAGES * ROM_PAGE ||
        m4a != ESPGBA_M4A_FREQ_IDX || n_pages == 0 ||
        n_pages > ROM_MAX_PAGES ||
        n_pages != (stored_size + ROM_PAGE - 1) / ROM_PAGE ||
        msz < n_pages * sizeof(uint16_t)) {
        return false;
    }
    uint32_t max_slots = (uint32_t)(part->size / ROM_PAGE);
    for (uint32_t i = 0; i < n_pages; i++) {
        uint16_t slot = s_check_map[i];
        if (slot == 0) {
            continue;
        }
        if (slot == MAP_ZERO) {
            if (zero_slot == 0 || zero_slot >= max_slots) {
                return false;
            }
            continue;
        }
        if ((uint32_t)slot >= max_slots) {
            return false;
        }
    }
    uint32_t slot0 = (uint32_t)s_check_map[0] * ROM_PAGE;
    if (s_check_map[0] == 0 || s_check_map[0] == MAP_ZERO ||
        (uint32_t)s_check_map[0] >= max_slots) {
        return false;
    }
    uint8_t hdr_code[4] = {0};
    uint8_t fixed = 0;
    if (esp_partition_read(part, slot0 + 0xAC, hdr_code, sizeof(hdr_code)) != ESP_OK ||
        esp_partition_read(part, slot0 + 0xB2, &fixed, 1) != ESP_OK) {
        return false;
    }
    if (fixed != 0x96 || memcmp(hdr_code, stored_code, 4) != 0) {
        return false;
    }
    if (out_name != NULL && out_name_len > 0) {
        snprintf(out_name, out_name_len, "%s", stored_name);
    }
    if (out_size != NULL) {
        *out_size = stored_size;
    }
    return true;
}

bool rom_flashed_info(char *name, size_t name_len, uint32_t *size_out)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "rom");
    if (part == NULL) {
        return false;
    }
    return flash_record_valid(part, name, name_len, size_out);
}

static bool flash_record_matches_name(const esp_partition_t *part,
                                      const char *rom_name)
{
    char name[128];
    if (!flash_record_valid(part, name, sizeof(name), NULL)) {
        return false;
    }
    return strcmp(name, rom_name) == 0;
}

/* Return true if NVS describes this exact file and the flash header agrees. */
static bool already_packed(const esp_partition_t *part, const char *name,
                           const char *code, uint32_t size)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    char stored_name[128] = {0};
    char stored_code[8] = {0};
    size_t nsz = sizeof(stored_name);
    size_t csz = sizeof(stored_code);
    uint32_t stored_size = 0;
    uint32_t n_pages = 0;
    uint32_t zero_slot = 0;
    uint8_t m4a = 4;
    size_t msz = sizeof(s_map);

    esp_err_t e_name = nvs_get_str(h, NVS_KEY_NAME, stored_name, &nsz);
    esp_err_t e_code = nvs_get_str(h, NVS_KEY_CODE, stored_code, &csz);
    esp_err_t e_size = nvs_get_u32(h, RP_KEY_ROM_SIZE, &stored_size);
    esp_err_t e_m4a = nvs_get_u8(h, NVS_KEY_M4A, &m4a);
    esp_err_t e_pages = nvs_get_u32(h, NVS_KEY_PAGES, &n_pages);
    esp_err_t e_zslot = nvs_get_u32(h, NVS_KEY_ZSLOT, &zero_slot);
    esp_err_t e_map = nvs_get_blob(h, NVS_KEY_MAP, s_map, &msz);
    nvs_close(h);

    if (e_name != ESP_OK || e_code != ESP_OK || e_size != ESP_OK ||
        e_m4a != ESP_OK || e_pages != ESP_OK || e_zslot != ESP_OK ||
        e_map != ESP_OK) {
        return false;
    }
    if (strcmp(stored_name, name) != 0 || strcmp(stored_code, code) != 0 ||
        stored_size != size || m4a != ESPGBA_M4A_FREQ_IDX) {
        return false;
    }
    if (n_pages == 0 || n_pages > ROM_MAX_PAGES ||
        msz < n_pages * sizeof(uint16_t)) {
        return false;
    }
    if (s_map[0] == 0 || s_map[0] >= part->size / ROM_PAGE) {
        return false;
    }

    uint8_t hdr_code[4] = {0};
    uint8_t fixed = 0;
    uint32_t slot0 = (uint32_t)s_map[0] * ROM_PAGE;
    if (esp_partition_read(part, slot0 + 0xAC, hdr_code, sizeof(hdr_code)) != ESP_OK ||
        esp_partition_read(part, slot0 + 0xB2, &fixed, 1) != ESP_OK) {
        return false;
    }
    return fixed == 0x96 && memcmp(hdr_code, code, 4) == 0;
}

bool rom_pack_prepare(const char *rom_name, rom_progress_cb_t cb, void *ctx,
                      char *err, size_t err_len)
{
    if (rom_name == NULL || rom_name[0] == '\0') {
        set_err(err, err_len, "No ROM selected");
        return false;
    }

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "rom");
    if (part == NULL) {
        set_err(err, err_len, "No 'rom' flash partition");
        return false;
    }

    char path[sizeof(SD_MOUNT_POINT) + 280];
    snprintf(path, sizeof(path), "%s/roms/%s", SD_MOUNT_POINT, rom_name);
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        if (flash_record_matches_name(part, rom_name)) {
            /* No SD file needed: the same ROM is already installed in the
             * flash rom partition (e.g. uploaded over WiFi). */
            ESP_LOGI(TAG, "%s already in flash, skipping copy (no SD needed)",
                     rom_name);
            progress(cb, ctx, "Already in flash", 100);
            return true;
        }
        set_err(err, err_len, "Cannot open ROM on SD card");
        sd_card_note_io_failure("ROM open");
        return false;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        set_err(err, err_len, "SD seek failed");
        sd_card_note_io_failure("ROM seek");
        return false;
    }
    long fsz = ftell(f);
    if (fsz <= 0 || (uint64_t)fsz > (uint64_t)ROM_MAX_PAGES * ROM_PAGE) {
        fclose(f);
        set_err(err, err_len, "ROM size unsupported (max 32 MB)");
        return false;
    }
    uint32_t size = (uint32_t)fsz;
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        set_err(err, err_len, "SD seek failed");
        sd_card_note_io_failure("ROM seek");
        return false;
    }

    uint8_t hdr[0xC0];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        bool read_failed = ferror(f) != 0;
        fclose(f);
        set_err(err, err_len, read_failed ? "SD read error"
                                           : "ROM too short for GBA header");
        if (read_failed) {
            sd_card_note_io_failure("ROM read");
        }
        return false;
    }
    if (hdr[0xB2] != 0x96) {
        fclose(f);
        set_err(err, err_len, "Not a valid GBA ROM");
        return false;
    }
    char code[5];
    memcpy(code, hdr + 0xAC, 4);
    code[4] = '\0';
    for (int i = 0; i < 4; i++) {
        if ((uint8_t)code[i] < 0x20 || (uint8_t)code[i] > 0x7E) {
            code[i] = '_';
        }
    }

    if (already_packed(part, rom_name, code, size)) {
        fclose(f);
        ESP_LOGI(TAG, "%s already in flash, skipping copy", rom_name);
        progress(cb, ctx, "Already in flash", 100);
        return true;
    }

    uint32_t n_pages = (size + ROM_PAGE - 1) / ROM_PAGE;
    uint32_t max_slots = (uint32_t)(part->size / ROM_PAGE);

    uint8_t *buf = (uint8_t *)heap_caps_malloc(ROM_PAGE, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        buf = (uint8_t *)malloc(ROM_PAGE);
    }
    uint8_t *wbuf = (uint8_t *)heap_caps_malloc(
        WRITE_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (wbuf == NULL) {
        wbuf = (uint8_t *)malloc(WRITE_CHUNK);
    }
    if (buf == NULL || wbuf == NULL) {
        free(buf);
        free(wbuf);
        fclose(f);
        set_err(err, err_len, "Out of memory for ROM copy");
        return false;
    }

    ESP_LOGI(TAG, "packing %s: %u pages (%u bytes), max %u slots",
             rom_name, (unsigned)n_pages, (unsigned)size,
             (unsigned)max_slots);
    progress(cb, ctx, "Preparing flash", 0);

    /* Invalidate before touching flash so any interruption cannot leave a
     * stale record pointing at half-written pages. */
    rom_invalidate_flashed();

    esp_err_t werr = esp_partition_erase_range(part, 0, ROM_PAGE);
    if (werr != ESP_OK) {
        ESP_LOGE(TAG, "erase slot 0 failed: %s", esp_err_to_name(werr));
        free(buf);
        free(wbuf);
        fclose(f);
        set_err(err, err_len, "Flash erase failed");
        return false;
    }

    uint32_t next_slot = 1;
    uint32_t zero_slot = 0;
    uint32_t m4a_hits = 0;
    bool ok = true;
    const char *fail_msg = NULL;
    char detail[96] = {0};
    int last_pct = -1;
    /* The header probe above advanced the stream; copy from page 0. */
    bool sd_failed = false;
    if (fseek(f, 0, SEEK_SET) != 0) {
        free(buf);
        free(wbuf);
        fclose(f);
        set_err(err, err_len, "SD seek failed");
        sd_card_note_io_failure("ROM seek");
        return false;
    }

    for (uint32_t i = 0; i < n_pages && ok; i++) {
        size_t got = fread(buf, 1, ROM_PAGE, f);
        if (ferror(f)) {
            sd_failed = true;
            ok = false;
            fail_msg = "SD read error";
            break;
        }
        if (got < ROM_PAGE) {
            memset(buf + got, 0xFF, ROM_PAGE - got);
        }

        bool blank = true, zero = true;
        const uint32_t *w = (const uint32_t *)buf;
        for (uint32_t k = 0; k < ROM_PAGE / 4; k++) {
            if (w[k] != 0xFFFFFFFFu) {
                blank = false;
            }
            if (w[k] != 0u) {
                zero = false;
            }
            if (!blank && !zero) {
                break;
            }
        }

        if (blank) {
            s_map[i] = 0;
        } else if (zero) {
            s_map[i] = (uint16_t)MAP_ZERO;
        } else {
            m4a_hits += patch_m4a_page(buf);
            if (next_slot >= max_slots) {
                snprintf(detail, sizeof(detail), "ROM too big for flash (%u slots)",
                         (unsigned)max_slots);
                fail_msg = detail;
                ok = false;
                break;
            }
            werr = esp_partition_erase_range(part, (size_t)next_slot * ROM_PAGE, ROM_PAGE);
            if (werr == ESP_OK) {
                werr = flash_write_page(part, next_slot, buf, wbuf);
            }
            if (werr != ESP_OK) {
                ESP_LOGE(TAG, "flash write slot %u failed: %s",
                         (unsigned)next_slot, esp_err_to_name(werr));
                fail_msg = "Flash write failed";
                ok = false;
                break;
            }
            s_map[i] = (uint16_t)next_slot++;
        }

        int pct = (int)((uint64_t)(i + 1) * 85 / n_pages);
        if (pct != last_pct) {
            last_pct = pct;
            progress(cb, ctx, "Copying ROM", pct);
        }
    }

    bool any_zero = false;
    if (ok) {
        for (uint32_t i = 0; i < n_pages; i++) {
            if (s_map[i] == MAP_ZERO) {
                any_zero = true;
                break;
            }
        }
        if (any_zero) {
            if (next_slot >= max_slots) {
                fail_msg = "ROM too big for flash (zero slot)";
                ok = false;
            } else {
                zero_slot = next_slot++;
                memset(buf, 0, ROM_PAGE);
                werr = esp_partition_erase_range(part, (size_t)zero_slot * ROM_PAGE, ROM_PAGE);
                if (werr == ESP_OK) {
                    werr = flash_write_page(part, zero_slot, buf, wbuf);
                }
                if (werr != ESP_OK) {
                    ESP_LOGE(TAG, "zero-slot write failed: %s", esp_err_to_name(werr));
                    fail_msg = "Flash write failed";
                    ok = false;
                }
            }
        }
    }

    if (ok) {
        progress(cb, ctx, "Verifying ROM", 85);
        uint32_t last_real = 0;
        for (uint32_t i = 0; i < n_pages; i++) {
            if (s_map[i] != 0) {
                last_real = i;
            }
        }
        for (int k = 0; k <= 8 && ok; k++) {
            uint32_t i = (k == 8) ? last_real
                                  : (uint32_t)((uint64_t)(n_pages - 1) * (uint32_t)k / 7u);
            if (fseek(f, (long)i * (long)ROM_PAGE, SEEK_SET) != 0) {
                sd_failed = true;
                fail_msg = "SD seek failed in verify";
                ok = false;
                break;
            }
            size_t want = size - i * ROM_PAGE;
            if (want > ROM_PAGE) {
                want = ROM_PAGE;
            }
            size_t got = fread(buf, 1, want, f);
            if (got != want) {
                sd_failed = true;
                fail_msg = "SD reread failed in verify";
                ok = false;
                break;
            }
            if (want < ROM_PAGE) {
                memset(buf + want, 0xFF, ROM_PAGE - want);
            }
            patch_m4a_page(buf);

            uint32_t slot = (s_map[i] == MAP_ZERO) ? zero_slot : (uint32_t)s_map[i];
            if (!flash_page_equals(part, slot, buf, wbuf)) {
                ESP_LOGE(TAG, "verify mismatch page %u slot %u", (unsigned)i,
                         (unsigned)slot);
                fail_msg = "ROM verify mismatch";
                ok = false;
                break;
            }
            int pct = 85 + (k + 1) * 15 / 9;
            progress(cb, ctx, "Verifying ROM", pct);
        }
    }

    free(buf);
    free(wbuf);
    fclose(f);
    if (sd_failed) {
        sd_card_note_io_failure("ROM pack");
    }

    if (!ok) {
        rom_invalidate_flashed();
        set_err(err, err_len, fail_msg != NULL ? fail_msg : "ROM copy failed");
        return false;
    }

    nvs_handle_t h;
    esp_err_t nerr = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (nerr == ESP_OK) {
        nerr = nvs_set_blob(h, NVS_KEY_MAP, s_map, n_pages * sizeof(uint16_t));
        if (nerr == ESP_OK) nerr = nvs_set_u32(h, NVS_KEY_PAGES, n_pages);
        if (nerr == ESP_OK) nerr = nvs_set_u32(h, NVS_KEY_ZSLOT, zero_slot);
        if (nerr == ESP_OK) nerr = nvs_set_u8(h, NVS_KEY_M4A, ESPGBA_M4A_FREQ_IDX);
        if (nerr == ESP_OK) nerr = nvs_set_str(h, NVS_KEY_NAME, rom_name);
        if (nerr == ESP_OK) nerr = nvs_set_str(h, NVS_KEY_CODE, code);
        if (nerr == ESP_OK) nerr = nvs_set_u32(h, RP_KEY_ROM_SIZE, size);
        if (nerr == ESP_OK) nerr = nvs_commit(h);
        nvs_close(h);
    }
    if (nerr != ESP_OK) {
        ESP_LOGE(TAG, "NVS commit failed: %s", esp_err_to_name(nerr));
        rom_invalidate_flashed();
        set_err(err, err_len, "NVS save failed");
        return false;
    }

    ESP_LOGI(TAG, "%s packed: %u pages, %u slots used (%.2f MB), m4a patches=%u",
             rom_name, (unsigned)n_pages, (unsigned)next_slot,
             (double)(next_slot * ROM_PAGE) / 1048576.0, (unsigned)m4a_hits);
    progress(cb, ctx, "Done", 100);
    return true;
}

/* ---- Streaming flash packer (WiFi / no-SD upload path) ------------------ */

struct rom_pack_writer {
    const esp_partition_t *part;
    char name[128];
    char code[8];
    char last_err[96];
    uint32_t expected_size;
    uint32_t total;
    uint32_t max_slots;
    uint32_t next_slot;
    uint32_t zero_slot;
    uint32_t m4a_hits;
    uint32_t page_index;
    size_t buf_len;
    bool header_checked;
    bool failed;
    bool any_zero;
    uint16_t *map;
    uint8_t *buf;
    uint8_t *wbuf;
};

static void writer_free(rom_pack_writer_t *w)
{
    if (w == NULL) {
        return;
    }
    free(w->map);
    free(w->buf);
    free(w->wbuf);
    free(w);
}

static bool writer_fail(rom_pack_writer_t *w, char *err, size_t err_len,
                        const char *msg)
{
    w->failed = true;
    if (w->last_err[0] == '\0') {
        snprintf(w->last_err, sizeof(w->last_err), "%s", msg);
    }
    set_err(err, err_len, msg);
    return false;
}

static bool writer_check_header(rom_pack_writer_t *w, char *err, size_t err_len)
{
    if (w->buf[0xB2] != 0x96) {
        return writer_fail(w, err, err_len, "Not a valid GBA ROM");
    }
    memcpy(w->code, w->buf + 0xAC, 4);
    w->code[4] = '\0';
    for (int i = 0; i < 4; i++) {
        if ((uint8_t)w->code[i] < 0x20 || (uint8_t)w->code[i] > 0x7E) {
            w->code[i] = '_';
        }
    }
    w->header_checked = true;
    return true;
}

static bool writer_process_page(rom_pack_writer_t *w, char *err, size_t err_len)
{
    bool blank = true, zero = true;
    const uint32_t *words = (const uint32_t *)w->buf;
    for (uint32_t k = 0; k < ROM_PAGE / 4; k++) {
        if (words[k] != 0xFFFFFFFFu) {
            blank = false;
        }
        if (words[k] != 0u) {
            zero = false;
        }
        if (!blank && !zero) {
            break;
        }
    }

    if (blank) {
        w->map[w->page_index] = 0;
    } else if (zero) {
        w->map[w->page_index] = MAP_ZERO;
        w->any_zero = true;
    } else {
        w->m4a_hits += patch_m4a_page(w->buf);
        if (w->next_slot >= w->max_slots) {
            return writer_fail(w, err, err_len,
                               "ROM too big for internal flash");
        }
        esp_err_t werr = esp_partition_erase_range(
            w->part, (size_t)w->next_slot * ROM_PAGE, ROM_PAGE);
        if (werr == ESP_OK) {
            werr = flash_write_page(w->part, w->next_slot, w->buf, w->wbuf);
        }
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "flash write slot %u failed: %s",
                     (unsigned)w->next_slot, esp_err_to_name(werr));
            return writer_fail(w, err, err_len, "Flash write failed");
        }
        w->map[w->page_index] = (uint16_t)w->next_slot++;
    }
    w->page_index++;
    return true;
}

rom_pack_writer_t *rom_pack_writer_begin(const char *rom_name,
                                         uint32_t expected_size,
                                         char *err, size_t err_len)
{
    if (rom_name == NULL || rom_name[0] == '\0') {
        set_err(err, err_len, "No ROM name");
        return NULL;
    }
    if (strlen(rom_name) >= 128) {
        set_err(err, err_len, "ROM name too long");
        return NULL;
    }
    if (expected_size != 0 &&
        (expected_size < 0xC0 ||
         expected_size > (uint64_t)ROM_MAX_PAGES * ROM_PAGE)) {
        set_err(err, err_len, "ROM size unsupported (max 32 MB)");
        return NULL;
    }

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "rom");
    if (part == NULL) {
        set_err(err, err_len, "No 'rom' flash partition");
        return NULL;
    }

    rom_pack_writer_t *w = (rom_pack_writer_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        set_err(err, err_len, "Out of memory for ROM uploader");
        return NULL;
    }
    w->part = part;
    snprintf(w->name, sizeof(w->name), "%s", rom_name);
    w->expected_size = expected_size;
    w->max_slots = (uint32_t)(part->size / ROM_PAGE);
    w->next_slot = 1;

    w->map = (uint16_t *)calloc(ROM_MAX_PAGES, sizeof(uint16_t));
    w->buf = (uint8_t *)heap_caps_malloc(ROM_PAGE, MALLOC_CAP_SPIRAM);
    if (w->buf == NULL) {
        w->buf = (uint8_t *)malloc(ROM_PAGE);
    }
    w->wbuf = (uint8_t *)heap_caps_malloc(
        WRITE_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (w->wbuf == NULL) {
        w->wbuf = (uint8_t *)malloc(WRITE_CHUNK);
    }
    if (w->map == NULL || w->buf == NULL || w->wbuf == NULL) {
        writer_free(w);
        set_err(err, err_len, "Out of memory for ROM uploader");
        return NULL;
    }

    /* Invalidate immediately so an interrupted upload can never leave a
     * stale NVS record pointing at partially rewritten flash pages. */
    rom_invalidate_flashed();
    esp_err_t werr = esp_partition_erase_range(part, 0, ROM_PAGE);
    if (werr != ESP_OK) {
        ESP_LOGE(TAG, "erase slot 0 failed: %s", esp_err_to_name(werr));
        writer_free(w);
        set_err(err, err_len, "Flash erase failed");
        return NULL;
    }

    ESP_LOGI(TAG, "streaming pack %s (expected %u bytes, max %u slots)",
             rom_name, (unsigned)expected_size, (unsigned)w->max_slots);
    return w;
}

bool rom_pack_writer_write(rom_pack_writer_t *w, const uint8_t *data,
                           size_t len, char *err, size_t err_len)
{
    if (w == NULL) {
        set_err(err, err_len, "No upload in progress");
        return false;
    }
    if (w->failed) {
        set_err(err, err_len, w->last_err[0] ? w->last_err : "Upload failed");
        return false;
    }
    if (data == NULL && len > 0) {
        return writer_fail(w, err, err_len, "Invalid upload buffer");
    }
    if ((uint64_t)w->total + len > (uint64_t)ROM_MAX_PAGES * ROM_PAGE ||
        (w->expected_size != 0 &&
         (uint64_t)w->total + len > w->expected_size)) {
        return writer_fail(w, err, err_len, "ROM upload too large");
    }

    size_t off = 0;
    while (off < len) {
        size_t space = ROM_PAGE - w->buf_len;
        size_t n = len - off;
        if (n > space) {
            n = space;
        }
        memcpy(w->buf + w->buf_len, data + off, n);
        w->buf_len += n;
        w->total += n;
        off += n;

        if (!w->header_checked && w->total >= 0xC0) {
            if (!writer_check_header(w, err, err_len)) {
                return false;
            }
        }
        if (w->buf_len == ROM_PAGE) {
            if (w->page_index == 0 && !w->header_checked) {
                if (!writer_check_header(w, err, err_len)) {
                    return false;
                }
            }
            if (!writer_process_page(w, err, err_len)) {
                return false;
            }
            w->buf_len = 0;
        }
    }
    return true;
}

bool rom_pack_writer_finish(rom_pack_writer_t *w, char *err, size_t err_len)
{
    if (w == NULL) {
        set_err(err, err_len, "No upload in progress");
        return false;
    }
    bool ok = !w->failed;
    if (ok && (w->total < 0xC0 || !w->header_checked)) {
        ok = writer_fail(w, err, err_len, "ROM too short for GBA header");
    }
    if (ok && w->expected_size != 0 && w->total != w->expected_size) {
        ok = writer_fail(w, err, err_len, "Upload incomplete");
    }
    if (ok && w->buf_len > 0) {
        memset(w->buf + w->buf_len, 0xFF, ROM_PAGE - w->buf_len);
        if (!writer_process_page(w, err, err_len)) {
            ok = false;
        }
        w->buf_len = 0;
    }
    if (ok && w->page_index == 0) {
        ok = writer_fail(w, err, err_len, "ROM is empty");
    }
    if (ok && w->any_zero) {
        if (w->next_slot >= w->max_slots) {
            ok = writer_fail(w, err, err_len, "ROM too big for internal flash");
        } else {
            w->zero_slot = w->next_slot++;
            memset(w->buf, 0, ROM_PAGE);
            esp_err_t werr = esp_partition_erase_range(
                w->part, (size_t)w->zero_slot * ROM_PAGE, ROM_PAGE);
            if (werr == ESP_OK) {
                werr = flash_write_page(w->part, w->zero_slot, w->buf, w->wbuf);
            }
            if (werr != ESP_OK) {
                ESP_LOGE(TAG, "zero-slot write failed: %s",
                         esp_err_to_name(werr));
                ok = writer_fail(w, err, err_len, "Flash write failed");
            }
        }
    }
    if (ok) {
        uint32_t slot0 = (uint32_t)w->map[0] * ROM_PAGE;
        uint8_t hdr_code[4] = {0};
        uint8_t fixed = 0;
        if (w->map[0] == 0 || w->map[0] == MAP_ZERO ||
            esp_partition_read(w->part, slot0 + 0xAC, hdr_code, 4) != ESP_OK ||
            esp_partition_read(w->part, slot0 + 0xB2, &fixed, 1) != ESP_OK ||
            fixed != 0x96 || memcmp(hdr_code, w->code, 4) != 0) {
            ok = writer_fail(w, err, err_len, "Flash verify failed");
        }
    }
    if (ok) {
        nvs_handle_t h;
        esp_err_t nerr = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (nerr == ESP_OK) {
            nerr = nvs_set_blob(h, NVS_KEY_MAP, w->map,
                                w->page_index * sizeof(uint16_t));
            if (nerr == ESP_OK) nerr = nvs_set_u32(h, NVS_KEY_PAGES, w->page_index);
            if (nerr == ESP_OK) nerr = nvs_set_u32(h, NVS_KEY_ZSLOT, w->zero_slot);
            if (nerr == ESP_OK) nerr = nvs_set_u8(h, NVS_KEY_M4A, ESPGBA_M4A_FREQ_IDX);
            if (nerr == ESP_OK) nerr = nvs_set_str(h, NVS_KEY_NAME, w->name);
            if (nerr == ESP_OK) nerr = nvs_set_str(h, NVS_KEY_CODE, w->code);
            if (nerr == ESP_OK) nerr = nvs_set_u32(h, RP_KEY_ROM_SIZE, w->total);
            if (nerr == ESP_OK) nerr = nvs_commit(h);
            nvs_close(h);
        }
        if (nerr != ESP_OK) {
            ESP_LOGE(TAG, "NVS commit failed: %s", esp_err_to_name(nerr));
            ok = writer_fail(w, err, err_len, "NVS save failed");
        }
    }

    if (ok) {
        ESP_LOGI(TAG, "%s installed to flash: %u pages, %u slots (%.2f MB), m4a=%u",
                 w->name, (unsigned)w->page_index, (unsigned)w->next_slot,
                 (double)(w->next_slot * ROM_PAGE) / 1048576.0,
                 (unsigned)w->m4a_hits);
    } else {
        rom_invalidate_flashed();
    }
    writer_free(w);
    return ok;
}

void rom_pack_writer_abort(rom_pack_writer_t *w)
{
    if (w == NULL) {
        return;
    }
    rom_invalidate_flashed();
    writer_free(w);
}

bool rom_map_image(const uint8_t **rom_out, uint32_t *mapped_pages,
                   char *err, size_t err_len)
{
    if (s_mapped) {
        set_err(err, err_len, "ROM already mapped");
        return false;
    }
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "rom");
    if (part == NULL) {
        set_err(err, err_len, "No 'rom' flash partition");
        return false;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        set_err(err, err_len, "No packed ROM record");
        return false;
    }
    uint32_t n_pages = 0;
    uint32_t zero_slot = 0;
    size_t msz = sizeof(s_map);
    esp_err_t e_pages = nvs_get_u32(h, NVS_KEY_PAGES, &n_pages);
    esp_err_t e_zslot = nvs_get_u32(h, NVS_KEY_ZSLOT, &zero_slot);
    esp_err_t e_map = nvs_get_blob(h, NVS_KEY_MAP, s_map, &msz);
    nvs_close(h);

    if (e_pages != ESP_OK || e_zslot != ESP_OK || e_map != ESP_OK ||
        n_pages == 0 || n_pages > ROM_MAX_PAGES ||
        msz < n_pages * sizeof(uint16_t)) {
        set_err(err, err_len, "Packed ROM metadata invalid");
        return false;
    }

    uint32_t max_slots = (uint32_t)(part->size / ROM_PAGE);
    uint32_t base_page = part->address / ROM_PAGE;
    for (uint32_t i = 0; i < n_pages; i++) {
        uint32_t slot;
        if (s_map[i] == MAP_ZERO) {
            if (zero_slot == 0 || zero_slot >= max_slots) {
                set_err(err, err_len, "Packed ROM zero page missing");
                return false;
            }
            slot = zero_slot;
        } else {
            slot = s_map[i];
            if (slot >= max_slots) {
                set_err(err, err_len, "Packed ROM page out of range");
                return false;
            }
        }
        s_map_pages[i] = (int)(base_page + slot);
    }

    /* Reserve a contiguous data-window range of n_pages through the MMU
     * driver, but map every virtual page by hand afterwards. The driver
     * refuses to alias one physical page at several virtual addresses, and a
     * sparse ROM repeats the shared blank page dozens of times. Reserving via
     * esp_mmu_map keeps the driver's vaddr bookkeeping consistent; the manual
     * MMU writes then install the true sparse page table (including aliases). */
    void *mapped = NULL;
    esp_err_t ret = esp_mmu_map(0, (size_t)n_pages * ROM_PAGE, MMU_TARGET_FLASH0,
                                MMU_MEM_CAP_READ | MMU_MEM_CAP_8BIT,
                                ESP_MMU_MMAP_FLAG_PADDR_SHARED, &mapped);
    if (ret != ESP_OK) {
        uint32_t free_pages = spi_flash_mmap_get_free_pages(SPI_FLASH_MMAP_DATA);
        ESP_LOGE(TAG, "mmap reserve %u pages failed: %s (free pages=%u)",
                 (unsigned)n_pages, esp_err_to_name(ret), (unsigned)free_pages);
        set_err(err, err_len, "Not enough MMU pages to map ROM");
        return false;
    }

    uint32_t autoload = Cache_Suspend_DCache();
    int rc = 0;
    for (uint32_t i = 0; i < n_pages; i++) {
        uint32_t vaddr = (uint32_t)mapped + i * ROM_PAGE;
        uint32_t paddr = (uint32_t)s_map_pages[i] * ROM_PAGE;
        rc = Cache_Dbus_MMU_Set(SOC_MMU_ACCESS_FLASH, vaddr, paddr, 64, 1, 0);
        if (rc != 0) {
            break;
        }
    }
    Cache_Invalidate_Addr((uint32_t)mapped, n_pages * ROM_PAGE);
    Cache_Resume_DCache(autoload);
    if (rc != 0) {
        esp_mmu_unmap(mapped);
        ESP_LOGE(TAG, "manual MMU mapping failed: rc=%d", rc);
        set_err(err, err_len, "ROM MMU mapping failed");
        return false;
    }

    s_mapped = true;
    s_mapped_ptr = mapped;
    *rom_out = (const uint8_t *)mapped;
    *mapped_pages = n_pages;
    ESP_LOGI(TAG, "mapped %u pages (%u KB) at %p", (unsigned)n_pages,
             (unsigned)(n_pages * ROM_PAGE / 1024u), mapped);
    return true;
}

void rom_unmap_image(void)
{
    if (s_mapped) {
        esp_mmu_unmap(s_mapped_ptr);
        s_mapped = false;
        s_mapped_ptr = NULL;
    }
}
