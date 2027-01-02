#include "core_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio.h"
#include "board_pins.h"
#include "buttons.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp32s3/rom/cache.h"
#include "esp_log.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "screenshots.h"
#include "sd_card.h"
#include "st7735.h"
#include "touch.h"
#include "../core_sdk/include/retro_core_abi.h"

static const char *TAG = "corert";

#define SAVE_DIR SD_MOUNT_POINT "/saves"
#define ROM_DIR SD_MOUNT_POINT "/roms"
#define CORE_ELF_MAX (2u * 1024u * 1024u)
#define CORE_ROM_MAX (16u * 1024u * 1024u)

typedef struct {
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
} elf_phdr_t;

static st7735_t *s_disp;
static retro_host_api_t s_host;
static const retro_core_api_t *s_api;
static const core_entry_t *s_core;
static char s_core_id[CORE_ID_MAX];

static uint8_t *s_rom;
static uint32_t s_rom_len;
static char s_rom_name[128];
static char s_rom_base[96];
static char s_save_path[260];
static char s_save_tmp[280];

static uint8_t *s_elf;
static size_t s_elf_len;
static uint8_t *s_image;
static size_t s_image_size;
static void *s_exec;
static uint32_t s_exec_bias;

static uint32_t s_input_mask;
static bool s_exit_requested;
static bool s_fatal;
static char s_fatal_msg[96];
static bool s_touch_enabled;
static bool s_touch_prev;
static bool s_lr_prev;
static bool s_async_pending;
static int64_t s_next_frame_us;

static uint16_t *s_last_src;
static int s_last_w;
static int s_last_h;
static uint16_t *s_shot_buf;
static bool s_frame_dirty;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint16_t bswap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", msg != NULL ? msg : "Core error");
    }
}

static void wait_async(void)
{
    if (s_async_pending) {
        st7735_flush_wait();
        s_async_pending = false;
    }
}

static void *alloc_psram(size_t size, bool zero)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (p != NULL && zero) {
        memset(p, 0, size);
    }
    return p;
}

/* ---- Per-core settings (NVS) ------------------------------------------- */

static uint32_t id_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (const char *p = s; p != NULL && *p != '\0'; p++) {
        h ^= (uint8_t)*p;
        h *= 16777619u;
    }
    return h;
}

bool core_runtime_touch_get(const char *core_id)
{
    if (core_id == NULL) {
        return true;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%08lx", (unsigned long)id_hash(core_id));
    nvs_handle_t h;
    uint8_t v = 1;
    if (nvs_open("coreset", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, key, &v) != ESP_OK) {
            v = 1;
        }
        nvs_close(h);
    }
    return v != 0;
}

void core_runtime_touch_set(const char *core_id, bool enabled)
{
    if (core_id == NULL) {
        return;
    }
    char key[16];
    snprintf(key, sizeof(key), "t%08lx", (unsigned long)id_hash(core_id));
    nvs_handle_t h;
    if (nvs_open("coreset", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, key, enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---- Host callbacks ----------------------------------------------------- */

static void host_log(void *ctx, int level, const char *message)
{
    (void)ctx;
    if (message == NULL) {
        return;
    }
    switch (level) {
    case RETRO_LOG_ERROR: ESP_LOGE("core", "%s", message); break;
    case RETRO_LOG_WARN:  ESP_LOGW("core", "%s", message); break;
    case RETRO_LOG_INFO:  ESP_LOGI("core", "%s", message); break;
    default:              ESP_LOGD("core", "%s", message); break;
    }
}

static void render_frame_to_fb(const uint16_t *pixels, int w, int h,
                               int stride)
{
    st7735_t *d = s_disp;
    if (d == NULL || d->fb == NULL || pixels == NULL ||
        w <= 0 || h <= 0 || stride < w) {
        return;
    }
    int pw = (int)d->panel_width;
    int ph = (int)d->panel_height;
    memset(d->fb, 0, (size_t)pw * (size_t)ph * sizeof(uint16_t));

    int dw, dh;
    if ((int64_t)pw * h <= (int64_t)ph * w) {
        dw = pw;
        dh = (h * pw + w / 2) / w;
        if (dh > ph) {
            dh = ph;
        }
    } else {
        dh = ph;
        dw = (w * ph + h / 2) / h;
        if (dw > pw) {
            dw = pw;
        }
    }
    if (dw <= 0 || dh <= 0) {
        return;
    }
    int ox = (pw - dw) / 2;
    int oy = (ph - dh) / 2;
    uint16_t *fb = d->fb;
    for (int dy = 0; dy < dh; dy++) {
        int sy = (int)(((int64_t)dy * h) / dh);
        if (sy >= h) {
            sy = h - 1;
        }
        const uint16_t *src = pixels + (size_t)sy * (size_t)stride;
        uint16_t *dst = fb + (size_t)(oy + dy) * (size_t)pw + ox;
        for (int dx = 0; dx < dw; dx++) {
            int sx = (int)(((int64_t)dx * w) / dw);
            if (sx >= w) {
                sx = w - 1;
            }
            dst[dx] = bswap16(src[sx]);
        }
    }
}

static void host_video_present(void *ctx, const uint16_t *pixels,
                               int width, int height, int stride_pixels)
{
    (void)ctx;
    if (pixels == NULL || width <= 0 || height <= 0 ||
        stride_pixels < width || s_disp == NULL) {
        return;
    }
    wait_async();
    if (width <= 640 && height <= 480) {
        size_t need = (size_t)width * (size_t)height * sizeof(uint16_t);
        if (s_last_src == NULL || s_last_w != width || s_last_h != height) {
            if (s_last_src != NULL) {
                free(s_last_src);
                s_last_src = NULL;
            }
            s_last_src = (uint16_t *)alloc_psram(need, false);
            s_last_w = s_last_src != NULL ? width : 0;
            s_last_h = s_last_src != NULL ? height : 0;
        }
        if (s_last_src != NULL) {
            for (int y = 0; y < height; y++) {
                memcpy(s_last_src + (size_t)y * (size_t)width,
                       pixels + (size_t)y * (size_t)stride_pixels,
                       (size_t)width * sizeof(uint16_t));
            }
        }
    }
    render_frame_to_fb(pixels, width, height, stride_pixels);
    s_frame_dirty = true;
}

static void host_audio_submit(void *ctx, const int16_t *samples, size_t frames)
{
    (void)ctx;
    if (samples != NULL && frames > 0) {
        audio_write_samples(samples, frames * 2);
    }
}

static uint32_t host_input_read(void *ctx)
{
    (void)ctx;
    return s_input_mask;
}

static int host_save_read(void *ctx, const char *name, void *buf,
                          size_t max_len)
{
    (void)ctx;
    (void)name;
    if (buf == NULL || max_len == 0 || !sd_card_is_mounted()) {
        return -1;
    }
    st7735_bus_lock();
    FILE *f = fopen(s_save_path, "rb");
    if (f == NULL) {
        st7735_bus_unlock();
        return -1;
    }
    size_t got = fread(buf, 1, max_len, f);
    fclose(f);
    st7735_bus_unlock();
    return (int)got;
}

static bool host_save_write(void *ctx, const char *name, const void *buf,
                            size_t len)
{
    (void)ctx;
    (void)name;
    if (buf == NULL || len == 0 || !sd_card_is_mounted()) {
        return false;
    }
    st7735_bus_lock();
    (void)mkdir(SAVE_DIR, 0775);
    FILE *f = fopen(s_save_tmp, "wb");
    bool ok = false;
    if (f != NULL) {
        size_t put = fwrite(buf, 1, len, f);
        int rc = fclose(f);
        if (put == len && rc == 0) {
            unlink(s_save_path);
            ok = (rename(s_save_tmp, s_save_path) == 0);
        }
        if (!ok) {
            unlink(s_save_tmp);
        }
    }
    st7735_bus_unlock();
    if (!ok) {
        sd_card_note_io_failure("core save");
    }
    return ok;
}

static bool host_exit_requested(void *ctx)
{
    (void)ctx;
    return s_exit_requested;
}

static void host_fatal(void *ctx, const char *message)
{
    (void)ctx;
    snprintf(s_fatal_msg, sizeof(s_fatal_msg), "%s",
             message != NULL ? message : "Core fatal error");
    ESP_LOGE(TAG, "core fatal: %s", s_fatal_msg);
    s_fatal = true;
    s_exit_requested = true;
}

/* ---- ELF loader --------------------------------------------------------- */

static bool vaddr_to_file_off(const uint8_t *elf, const elf_phdr_t *ph,
                              int phnum, uint32_t vaddr, uint32_t *off)
{
    (void)elf;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type != 1) {
            continue;
        }
        if (vaddr >= ph[i].vaddr &&
            vaddr < ph[i].vaddr + ph[i].filesz) {
            *off = ph[i].offset + (vaddr - ph[i].vaddr);
            return true;
        }
    }
    return false;
}

static bool load_core_elf(const char *path, char *err, size_t err_len)
{
    st7735_bus_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        st7735_bus_unlock();
        set_err(err, err_len, "Cannot open core.bin");
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Core seek failed");
        return false;
    }
    long sz = ftell(f);
    if (sz <= 0 || (uint32_t)sz > CORE_ELF_MAX) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Core ELF size invalid");
        return false;
    }
    rewind(f);
    s_elf = (uint8_t *)alloc_psram((size_t)sz, false);
    if (s_elf == NULL) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Out of memory for core");
        return false;
    }
    size_t got = fread(s_elf, 1, (size_t)sz, f);
    fclose(f);
    st7735_bus_unlock();
    if (got != (size_t)sz) {
        set_err(err, err_len, "Core read failed");
        return false;
    }
    s_elf_len = got;
    const uint8_t *elf = s_elf;

    if (s_elf_len < 52 || elf[0] != 0x7f || elf[1] != 'E' ||
        elf[2] != 'L' || elf[3] != 'F' || elf[4] != 1 || elf[5] != 1 ||
        elf[6] != 1) {
        set_err(err, err_len, "Not a little-endian ELF32 core");
        return false;
    }
    if (rd16(elf + 16) != 3 || rd16(elf + 18) != 94) {
        set_err(err, err_len, "Core is not an Xtensa PIE");
        return false;
    }
    uint32_t entry = rd32(elf + 24);
    uint32_t phoff = rd32(elf + 28);
    uint16_t phentsize = rd16(elf + 42);
    uint16_t phnum = rd16(elf + 44);
    if (phentsize < 32 || phnum == 0 || phnum > 16 ||
        (uint64_t)phoff + (uint64_t)phnum * phentsize > s_elf_len) {
        set_err(err, err_len, "Core program headers invalid");
        return false;
    }
    elf_phdr_t ph[16];
    uint32_t max_end = 0;
    uint32_t data_lo = 0xFFFFFFFFu;
    uint32_t text_hi = 0;
    bool have_data = false;
    int dyn_idx = -1;
    for (int i = 0; i < phnum; i++) {
        const uint8_t *p = elf + phoff + (uint32_t)i * phentsize;
        ph[i].type = rd32(p + 0);
        ph[i].offset = rd32(p + 4);
        ph[i].vaddr = rd32(p + 8);
        ph[i].paddr = rd32(p + 12);
        ph[i].filesz = rd32(p + 16);
        ph[i].memsz = rd32(p + 20);
        ph[i].flags = rd32(p + 24);
        ph[i].align = rd32(p + 28);
        if (ph[i].type == 2) {
            dyn_idx = i;
        }
        if (ph[i].type != 1) {
            continue;
        }
        if (ph[i].memsz < ph[i].filesz ||
            (uint64_t)ph[i].offset + ph[i].filesz > s_elf_len ||
            (uint64_t)ph[i].vaddr + ph[i].memsz > CORE_ELF_MAX) {
            set_err(err, err_len, "Core segment out of range");
            return false;
        }
        uint32_t end = ph[i].vaddr + ph[i].memsz;
        if (end > max_end) {
            max_end = end;
        }
        if (ph[i].flags & 2u) { /* PF_W */
            if (ph[i].vaddr < data_lo) {
                data_lo = ph[i].vaddr;
            }
            have_data = true;
        } else if (end > text_hi) {
            text_hi = end;
        }
    }
    if (max_end == 0 || entry >= max_end) {
        set_err(err, err_len, "Core has no loadable entry");
        return false;
    }
    if (!have_data) {
        data_lo = max_end;
    }
    s_image_size = (max_end + 0xFFFFu) & ~0xFFFFu;
    if (s_image_size == 0 || s_image_size > CORE_ELF_MAX) {
        set_err(err, err_len, "Core image too large");
        return false;
    }
    s_image = (uint8_t *)heap_caps_aligned_alloc(
        0x10000, s_image_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_image == NULL) {
        set_err(err, err_len, "Out of PSRAM for core image");
        return false;
    }
    memset(s_image, 0, s_image_size);
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type != 1 || ph[i].memsz == 0) {
            continue;
        }
        memcpy(s_image + ph[i].vaddr, elf + ph[i].offset, ph[i].filesz);
        if (ph[i].memsz > ph[i].filesz) {
            memset(s_image + ph[i].vaddr + ph[i].filesz, 0,
                   ph[i].memsz - ph[i].filesz);
        }
    }
    (void)esp_cache_msync(s_image, s_image_size,
                          ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    esp_paddr_t pa = 0;
    mmu_target_t tgt = MMU_TARGET_PSRAM0;
    esp_err_t merr = esp_mmu_vaddr_to_paddr(s_image, &pa, &tgt);
    if (merr != ESP_OK) {
        set_err(err, err_len, "Cannot translate core PSRAM");
        return false;
    }
    if ((pa & 0xFFFFu) != 0) {
        set_err(err, err_len, "Core buffer not 64K aligned");
        return false;
    }
    merr = esp_mmu_map(pa, s_image_size, MMU_TARGET_PSRAM0,
                       MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ, 0, &s_exec);
    if (merr != ESP_OK || s_exec == NULL) {
        s_exec = NULL;
        set_err(err, err_len, "Cannot map core executable");
        return false;
    }
    s_exec_bias = (uint32_t)(uintptr_t)s_exec;

    uint32_t rela_off = 0, rela_size = 0, rela_ent = 0;
    uint32_t rel_off = 0, rel_size = 0, rel_ent = 0;
    bool have_rela = false, have_rel = false;
    if (dyn_idx >= 0) {
        const elf_phdr_t *dp = &ph[dyn_idx];
        if ((uint64_t)dp->offset + dp->filesz > s_elf_len) {
            set_err(err, err_len, "Core dynamic section invalid");
            return false;
        }
        for (uint32_t o = 0; o + 8 <= dp->filesz; o += 8) {
            uint32_t tag = rd32(elf + dp->offset + o);
            uint32_t val = rd32(elf + dp->offset + o + 4);
            if (tag == 0) {
                break;
            }
            if (tag == 7) { /* DT_RELA */
                rela_off = val;
                have_rela = true;
            } else if (tag == 8) { /* DT_RELASZ */
                rela_size = val;
            } else if (tag == 9) { /* DT_RELAENT */
                rela_ent = val;
            } else if (tag == 17) { /* DT_REL */
                rel_off = val;
                have_rel = true;
            } else if (tag == 18) { /* DT_RELSZ */
                rel_size = val;
            } else if (tag == 19) { /* DT_RELENT */
                rel_ent = val;
            }
        }
    }

    if (have_rela && rela_size > 0) {
        if (rela_ent < 12) {
            rela_ent = 12;
        }
        uint32_t foff = 0;
        if (!vaddr_to_file_off(elf, ph, phnum, rela_off, &foff) ||
            (uint64_t)foff + rela_size > s_elf_len) {
            set_err(err, err_len, "Core RELA table invalid");
            return false;
        }
        for (uint32_t o = 0; o + 12 <= rela_size; o += rela_ent) {
            const uint8_t *r = elf + foff + o;
            uint32_t roff = rd32(r + 0);
            uint32_t rinfo = rd32(r + 4);
            uint32_t radd = rd32(r + 8);
            uint32_t type = rinfo & 0xFFu;
            if (type != 5) { /* R_XTENSA_RELATIVE */
                char msg[64];
                snprintf(msg, sizeof(msg),
                         "Unsupported relocation type %lu",
                         (unsigned long)type);
                set_err(err, err_len, msg);
                return false;
            }
            if (roff + 4 > max_end) {
                set_err(err, err_len, "Core relocation out of range");
                return false;
            }
            uint32_t slot = rd32(s_image + roff);
            uint32_t addend = slot != 0 ? slot : radd;
            uint32_t val;
            if (addend == 0) {
                val = 0;
            } else if (addend < data_lo) {
                val = s_exec_bias + addend;
            } else {
                uint32_t base = (uint32_t)(uintptr_t)s_image;
                val = base + addend;
            }
            memcpy(s_image + roff, &val, 4);
        }
    }
    if (have_rel && rel_size > 0) {
        if (rel_ent < 8) {
            rel_ent = 8;
        }
        uint32_t foff = 0;
        if (!vaddr_to_file_off(elf, ph, phnum, rel_off, &foff) ||
            (uint64_t)foff + rel_size > s_elf_len) {
            set_err(err, err_len, "Core REL table invalid");
            return false;
        }
        for (uint32_t o = 0; o + 8 <= rel_size; o += rel_ent) {
            const uint8_t *r = elf + foff + o;
            uint32_t roff = rd32(r + 0);
            uint32_t rinfo = rd32(r + 4);
            uint32_t type = rinfo & 0xFFu;
            if (type != 5) {
                char msg[64];
                snprintf(msg, sizeof(msg),
                         "Unsupported relocation type %lu",
                         (unsigned long)type);
                set_err(err, err_len, msg);
                return false;
            }
            if (roff + 4 > max_end) {
                set_err(err, err_len, "Core relocation out of range");
                return false;
            }
            uint32_t addend = rd32(s_image + roff);
            uint32_t val;
            if (addend == 0) {
                val = 0;
            } else if (addend < data_lo) {
                val = s_exec_bias + addend;
            } else {
                uint32_t base = (uint32_t)(uintptr_t)s_image;
                val = base + addend;
            }
            memcpy(s_image + roff, &val, 4);
        }
    }
    (void)esp_cache_msync(s_image, s_image_size,
                          ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    /* Drop any stale instruction-cache lines at the executable alias (it may
     * be reused by a later core without rebooting). */
    (void)Cache_Invalidate_Addr((uint32_t)(uintptr_t)s_exec, s_image_size);
    ESP_LOGI(TAG, "core image loaded: %u bytes, entry=0x%lx exec=%p data=%p",
             (unsigned)s_image_size, (unsigned long)entry, s_exec, s_image);
    (void)entry;
    return true;
}

static void unload_core_elf(void)
{
    if (s_exec != NULL) {
        esp_mmu_unmap(s_exec);
        s_exec = NULL;
    }
    if (s_image != NULL) {
        heap_caps_free(s_image);
        s_image = NULL;
    }
    if (s_elf != NULL) {
        free(s_elf);
        s_elf = NULL;
    }
    s_image_size = 0;
}

/* ---- Display helpers for touch overlay / pause menu -------------------- */

static void draw_blend_box(int x, int y, int w, int h, uint16_t edge,
                           uint16_t fill)
{
    st7735_t *d = s_disp;
    st7735_blend_rect(d, x, y, w, h, edge, 200);
    if (w > 2 && h > 2) {
        st7735_blend_rect(d, x + 1, y + 1, w - 2, h - 2, fill, 150);
    }
}

static void draw_center_label(int cx, int cy, const char *text, uint16_t col)
{
    int len = (int)strlen(text);
    int x = cx - (len * 6) / 2;
    int y = cy - 4;
    st7735_draw_text_trans(s_disp, x, y, text, col, 1);
}

static void draw_touch_overlay(void)
{
    st7735_t *d = s_disp;
    if (d == NULL || !touch_available() || !s_touch_enabled) {
        return;
    }
    int w = (int)d->width;
    int h = (int)d->height;
    uint16_t edge = RGB565(104, 220, 255);
    uint16_t fill = RGB565(16, 28, 54);
    uint16_t ink = RGB565(236, 242, 255);

    /* Pause button, top left. */
    draw_blend_box(1, 1, 22, 12, edge, fill);
    st7735_draw_text_trans(d, 7, 3, "II", ink, 1);

    /* Select / Start, top center. */
    draw_blend_box(w / 2 - 34, 1, 32, 12, edge, fill);
    st7735_draw_text_trans(d, w / 2 - 28, 3, "SEL", ink, 1);
    draw_blend_box(w / 2 + 2, 1, 32, 12, edge, fill);
    st7735_draw_text_trans(d, w / 2 + 8, 3, "STA", ink, 1);

    /* D-pad, bottom left. */
    int cx = 24, cy = h - 32;
    draw_blend_box(cx - 6, cy - 18, 12, 12, edge, fill);
    draw_blend_box(cx - 6, cy + 6, 12, 12, edge, fill);
    draw_blend_box(cx - 18, cy - 6, 12, 12, edge, fill);
    draw_blend_box(cx + 6, cy - 6, 12, 12, edge, fill);
    draw_blend_box(cx - 6, cy - 6, 12, 12, edge, fill);

    /* A / B, bottom right. */
    int ax = w - 22, ay = h - 34;
    int bx = w - 52, by = h - 18;
    draw_blend_box(ax - 9, ay - 9, 18, 18, edge, fill);
    draw_center_label(ax, ay, "A", ink);
    draw_blend_box(bx - 9, by - 9, 18, 18, edge, fill);
    draw_center_label(bx, by, "B", ink);
}

static int pause_bar_hit(int x, int y, int count)
{
    int w = (int)s_disp->width;
    int h = (int)s_disp->height;
    int top = h - 24;
    if (y < top || count <= 0) {
        return -1;
    }
    int gap = 3;
    int margin = 4;
    int avail = w - margin * 2 - (count - 1) * gap;
    int bw = avail / count;
    if (bw < 10) {
        bw = 10;
    }
    for (int i = 0; i < count; i++) {
        int bx = margin + i * (bw + gap);
        if (x >= bx && x < bx + bw) {
            return i;
        }
    }
    return -1;
}

static void draw_pause_bar(const char *const *wide,
                           const char *const *compact, int count)
{
    st7735_t *d = s_disp;
    int w = (int)d->width;
    int h = (int)d->height;
    int top = h - 24;
    st7735_fill_rect(d, 0, top, w, 24, RGB565(8, 14, 31));
    st7735_fill_rect(d, 0, top, w, 1, RGB565(34, 57, 99));
    int gap = 3;
    int margin = 4;
    int avail = w - margin * 2 - (count - 1) * gap;
    int bw = avail / count;
    if (bw < 10) {
        bw = 10;
    }
    bool small = w < 210;
    for (int i = 0; i < count; i++) {
        int bx = margin + i * (bw + gap);
        int by = top + 4;
        int bh = 16;
        bool primary = strcmp(wide[i], "RESUME") == 0;
        uint16_t fill = primary ? RGB565(38, 108, 214)
                                : RGB565(23, 38, 68);
        uint16_t edge = primary ? RGB565(96, 172, 255)
                                : RGB565(42, 68, 114);
        st7735_fill_rect(d, bx, by, bw, bh, fill);
        st7735_fill_rect(d, bx, by, bw, 1, edge);
        st7735_fill_rect(d, bx, by + bh - 1, bw, 1, RGB565(7, 13, 28));
        const char *lbl = small ? compact[i] : wide[i];
        int len = (int)strlen(lbl);
        int tx = bx + (bw - len * 6) / 2;
        if (tx < bx + 1) {
            tx = bx + 1;
        }
        st7735_draw_text_trans(d, tx, by + 4, lbl,
                               RGB565(236, 242, 255), 1);
    }
}

static void draw_pause_menu(const char *status, uint16_t status_col)
{
    st7735_t *d = s_disp;
    int w = (int)d->width;
    int h = (int)d->height;
    st7735_fill_rect(d, 0, 0, w, h, RGB565(7, 11, 26));
    st7735_fill_rect(d, 0, 0, w, 18, RGB565(7, 11, 26));
    st7735_fill_rect(d, 0, 17, w, 1, RGB565(34, 57, 99));
    st7735_fill_rect(d, 4, 4, 3, 10, RGB565(64, 156, 255));
    st7735_draw_text_trans(d, 11, 5, "GAME MENU", RGB565(236, 242, 255), 1);
    const char *right = "PAUSED";
    int rx = w - 4 - (int)strlen(right) * 6;
    if (rx > 80) {
        st7735_draw_text_trans(d, rx, 5, right, RGB565(104, 220, 255), 1);
    }

    int cols = (w - 16) / 6;
    if (cols < 10) {
        cols = 10;
    }
    char line[64];
    int y = 24;
    snprintf(line, sizeof(line), "%.*s", cols, s_rom_name);
    st7735_draw_text_trans(d, 8, y, line, RGB565(104, 220, 255), 1);
    y += 12;
    snprintf(line, sizeof(line), "%.*s %.16s",
             cols > 16 ? cols - 17 : 4,
             s_core != NULL ? s_core->manifest.name : "CORE",
             s_core != NULL ? s_core->manifest.version : "");
    st7735_draw_text_trans(d, 8, y, line, RGB565(236, 242, 255), 1);
    y += 16;
    st7735_fill_rect(d, 8, y - 4, w - 16, 1, RGB565(34, 57, 99));
    if (!audio_hardware_available()) {
        snprintf(line, sizeof(line), "Volume: N/A");
    } else if (!audio_is_enabled()) {
        snprintf(line, sizeof(line), "Volume: OFF");
    } else {
        snprintf(line, sizeof(line), "Volume: %d%%", audio_get_volume());
    }
    st7735_draw_text_trans(d, 8, y, line, RGB565(255, 208, 96), 1);
    y += 12;
    snprintf(line, sizeof(line), "Touch pad: %s",
             s_touch_enabled ? "ON" : "OFF");
    st7735_draw_text_trans(d, 8, y, line, RGB565(138, 158, 196), 1);

    if (status != NULL && status[0] != '\0') {
        int sy = h - 52;
        if (sy < y + 14) {
            sy = y + 14;
        }
        snprintf(line, sizeof(line), "%.*s", cols, status);
        st7735_draw_text_trans(d, 8, sy, line, status_col, 1);
    }
    static const char *const wide[] = {
        "VOL-", "VOL+", "SHOT", "RESUME", "EXIT",
    };
    static const char *const compact[] = {
        "-V", "+V", "SS", "RUN", "EXIT",
    };
    draw_pause_bar(wide, compact, 5);
    st7735_flush(d);
}

static void pause_audio_adjust(int delta, char *status, size_t status_len,
                               uint16_t *color)
{
    if (!audio_hardware_available()) {
        snprintf(status, status_len, "Audio unavailable");
        *color = RGB565(255, 96, 112);
        return;
    }
    if (!audio_is_enabled()) {
        snprintf(status, status_len, "Enable audio in Settings");
        *color = RGB565(255, 208, 96);
        return;
    }
    audio_adjust_volume(delta);
    snprintf(status, status_len, "Volume %d%%", audio_get_volume());
    *color = RGB565(64, 220, 142);
}

static bool snapshot_clean_frame(void)
{
    st7735_t *d = s_disp;
    if (d == NULL || d->fb == NULL) {
        return false;
    }
    wait_async();
    if (s_last_src != NULL && s_last_w > 0 && s_last_h > 0) {
        render_frame_to_fb(s_last_src, s_last_w, s_last_h, s_last_w);
    }
    size_t bytes = (size_t)d->panel_width * (size_t)d->panel_height *
                   sizeof(uint16_t);
    if (s_shot_buf == NULL) {
        s_shot_buf = (uint16_t *)alloc_psram(bytes, false);
    }
    if (s_shot_buf == NULL) {
        return false;
    }
    memcpy(s_shot_buf, d->fb, bytes);
    return true;
}

/* Returns true to resume, false to exit to the launcher. */
static bool run_pause_menu(void)
{
    bool have_shot = snapshot_clean_frame();
    char status[64] = "";
    uint16_t status_col = RGB565(138, 158, 196);
    bool touch_prev = true; /* ignore a touch that opened the menu */
    bool dirty = true;
    while (true) {
        if (dirty) {
            draw_pause_menu(status, status_col);
            dirty = false;
        }
        button_id_t ev = buttons_scan();
        if (ev == BTN_B || ev == BTN_SELECT) {
            return true;
        }
        if (ev == BTN_L) {
            pause_audio_adjust(-5, status, sizeof(status), &status_col);
            dirty = true;
        } else if (ev == BTN_R) {
            pause_audio_adjust(5, status, sizeof(status), &status_col);
            dirty = true;
        } else if (ev == BTN_A || ev == BTN_START) {
            char name[64] = "";
            char serr[64] = "";
            bool ok = have_shot &&
                screenshot_save_bmp(s_shot_buf, (int)s_disp->panel_width,
                                    (int)s_disp->panel_height,
                                    name, sizeof(name),
                                    serr, sizeof(serr));
            if (ok) {
                snprintf(status, sizeof(status), "Saved %.30s", name);
                status_col = RGB565(64, 220, 142);
            } else {
                snprintf(status, sizeof(status), "%s",
                         serr[0] ? serr : "Screenshot failed");
                status_col = RGB565(255, 96, 112);
            }
            dirty = true;
        }
        if (touch_available()) {
            int tx = 0, ty = 0;
            bool touched = touch_poll(&tx, &ty, s_disp->width,
                                      s_disp->height);
            if (touched && !touch_prev) {
                int b = pause_bar_hit(tx, ty, 5);
                if (b == 0) {
                    pause_audio_adjust(-5, status, sizeof(status),
                                       &status_col);
                    dirty = true;
                } else if (b == 1) {
                    pause_audio_adjust(5, status, sizeof(status),
                                       &status_col);
                    dirty = true;
                } else if (b == 2) {
                    char name[64] = "";
                    char serr[64] = "";
                    bool ok = have_shot &&
                        screenshot_save_bmp(
                            s_shot_buf, (int)s_disp->panel_width,
                            (int)s_disp->panel_height, name, sizeof(name),
                            serr, sizeof(serr));
                    if (ok) {
                        snprintf(status, sizeof(status), "Saved %.30s",
                                 name);
                        status_col = RGB565(64, 220, 142);
                    } else {
                        snprintf(status, sizeof(status), "%s",
                                 serr[0] ? serr : "Screenshot failed");
                        status_col = RGB565(255, 96, 112);
                    }
                    dirty = true;
                } else if (b == 3) {
                    return true;
                } else if (b == 4) {
                    return false;
                }
            }
            touch_prev = touched;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ---- Runtime loop ------------------------------------------------------- */

static void map_touch_controls(int x, int y, uint32_t *mask)
{
    int w = (int)s_disp->width;
    int h = (int)s_disp->height;
    int cx = 24, cy = h - 32;
    int dx = x - cx, dy = y - cy;
    if (dx * dx + dy * dy <= 28 * 28) {
        if (abs(dx) > abs(dy)) {
            *mask |= dx < 0 ? RETRO_INPUT_LEFT : RETRO_INPUT_RIGHT;
        } else if (dy != 0) {
            *mask |= dy < 0 ? RETRO_INPUT_UP : RETRO_INPUT_DOWN;
        }
    }
    int ax = w - 22, ay = h - 34;
    dx = x - ax;
    dy = y - ay;
    if (dx * dx + dy * dy <= 15 * 15) {
        *mask |= RETRO_INPUT_A;
    }
    int bx = w - 52, by = h - 18;
    dx = x - bx;
    dy = y - by;
    if (dx * dx + dy * dy <= 15 * 15) {
        *mask |= RETRO_INPUT_B;
    }
    if (y < 16) {
        if (x >= w / 2 - 34 && x < w / 2 - 2) {
            *mask |= RETRO_INPUT_SELECT;
        } else if (x >= w / 2 + 2 && x < w / 2 + 34) {
            *mask |= RETRO_INPUT_START;
        }
    }
}

static uint32_t gather_input(bool *pause_req)
{
    uint32_t mask = 0;
    (void)buttons_scan();
    if (button_is_down(BTN_LEFT))   mask |= RETRO_INPUT_LEFT;
    if (button_is_down(BTN_RIGHT))  mask |= RETRO_INPUT_RIGHT;
    if (button_is_down(BTN_UP))     mask |= RETRO_INPUT_UP;
    if (button_is_down(BTN_DOWN))   mask |= RETRO_INPUT_DOWN;
    if (button_is_down(BTN_A))      mask |= RETRO_INPUT_A;
    if (button_is_down(BTN_B))      mask |= RETRO_INPUT_B;
    if (button_is_down(BTN_SELECT)) mask |= RETRO_INPUT_SELECT;
    if (button_is_down(BTN_START))  mask |= RETRO_INPUT_START;
    if (button_is_down(BTN_L))      mask |= RETRO_INPUT_L;
    if (button_is_down(BTN_R))      mask |= RETRO_INPUT_R;

    bool lr = button_is_down(BTN_L) && button_is_down(BTN_R);
    if (lr && !s_lr_prev) {
        *pause_req = true;
    }
    s_lr_prev = lr;

    if (touch_available()) {
        int tx = 0, ty = 0;
        bool touched = touch_poll(&tx, &ty, s_disp->width, s_disp->height);
        if (touched && !s_touch_prev) {
            if (tx < 38 && ty < 16) {
                *pause_req = true;
            }
        }
        if (touched && s_touch_enabled) {
            map_touch_controls(tx, ty, &mask);
        }
        s_touch_prev = touched;
    }
    return mask;
}

static void pace_frame(uint32_t fps_milli)
{
    if (fps_milli < 1000) {
        fps_milli = 59728;
    }
    int64_t period_us = 1000000LL * 1000LL / (int64_t)fps_milli;
    int64_t now = esp_timer_get_time();
    if (s_next_frame_us == 0) {
        s_next_frame_us = now + period_us;
        return;
    }
    s_next_frame_us += period_us;
    if (s_next_frame_us > now) {
        int64_t wait_us = s_next_frame_us - now;
        if (wait_us > 2500) {
            vTaskDelay(pdMS_TO_TICKS((uint32_t)((wait_us - 800) / 1000)));
        }
        while (esp_timer_get_time() < s_next_frame_us) {
        }
    } else if (now - s_next_frame_us > 150000) {
        s_next_frame_us = now;
    }
}

static uint8_t *load_rom_file(const char *rom_name, uint32_t *out_len,
                              char *err, size_t err_len)
{
    if (strchr(rom_name, '/') != NULL || strchr(rom_name, '\\') != NULL) {
        set_err(err, err_len, "Invalid ROM name");
        return NULL;
    }
    if (!sd_card_is_mounted()) {
        set_err(err, err_len, "SD card not mounted");
        return NULL;
    }
    char path[260];
    snprintf(path, sizeof(path), "%s/%s", ROM_DIR, rom_name);
    st7735_bus_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        st7735_bus_unlock();
        set_err(err, err_len, "Cannot open ROM file");
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "ROM seek failed");
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (uint64_t)sz > CORE_ROM_MAX) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "ROM size invalid");
        return NULL;
    }
    rewind(f);
    uint8_t *buf = (uint8_t *)alloc_psram((size_t)sz, false);
    if (buf == NULL) {
        fclose(f);
        st7735_bus_unlock();
        set_err(err, err_len, "Out of memory for ROM");
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    st7735_bus_unlock();
    if (got != (size_t)sz) {
        free(buf);
        set_err(err, err_len, "ROM read failed");
        return NULL;
    }
    *out_len = (uint32_t)sz;
    return buf;
}

bool core_runtime_run(st7735_t *disp, const core_entry_t *core,
                      const char *rom_name,
                      core_progress_cb_t cb, void *ctx,
                      char *err, size_t err_len)
{
    memset(&s_host, 0, sizeof(s_host));
    s_disp = disp;
    s_core = core;
    s_api = NULL;
    s_rom = NULL;
    s_rom_len = 0;
    s_elf = NULL;
    s_elf_len = 0;
    s_image = NULL;
    s_image_size = 0;
    s_exec = NULL;
    s_exec_bias = 0;
    s_exit_requested = false;
    s_fatal = false;
    s_fatal_msg[0] = '\0';
    s_touch_prev = false;
    s_lr_prev = false;
    s_async_pending = false;
    s_next_frame_us = 0;
    s_last_src = NULL;
    s_last_w = 0;
    s_last_h = 0;
    s_shot_buf = NULL;
    s_frame_dirty = false;
    s_input_mask = 0;

    if (disp == NULL || core == NULL || rom_name == NULL ||
        !core->installed || !core->valid || core->builtin) {
        set_err(err, err_len, "Invalid core launch");
        return false;
    }
    snprintf(s_rom_name, sizeof(s_rom_name), "%s", rom_name);
    snprintf(s_core_id, sizeof(s_core_id), "%s", core->manifest.id);
    snprintf(s_rom_base, sizeof(s_rom_base), "%s", rom_name);
    char *dot = strrchr(s_rom_base, '.');
    if (dot != NULL) {
        *dot = '\0';
    }
    snprintf(s_save_path, sizeof(s_save_path), "%s/%.70s.%s.sav",
             SAVE_DIR, s_rom_base, s_core_id);
    snprintf(s_save_tmp, sizeof(s_save_tmp), "%s.tmp", s_save_path);
    s_touch_enabled = core_runtime_touch_get(s_core_id);

    audio_init();
    if (cb != NULL) {
        cb("Loading ROM", 10, ctx);
    }
    s_rom = load_rom_file(rom_name, &s_rom_len, err, err_len);
    if (s_rom == NULL) {
        return false;
    }

    if (cb != NULL) {
        cb("Loading core", 30, ctx);
    }
    char core_path[260];
    snprintf(core_path, sizeof(core_path), "%s/core.bin", core->dir);
    if (!load_core_elf(core_path, err, err_len)) {
        unload_core_elf();
        free(s_rom);
        s_rom = NULL;
        return false;
    }

    s_host.abi_version = RETRO_CORE_ABI_VERSION;
    s_host.struct_size = sizeof(s_host);
    s_host.ctx = NULL;
    s_host.rom_data = s_rom;
    s_host.rom_size = s_rom_len;
    s_host.rom_name = s_rom_name;
    s_host.log = host_log;
    s_host.video_present = host_video_present;
    s_host.audio_submit = host_audio_submit;
    s_host.input_read = host_input_read;
    s_host.save_read = host_save_read;
    s_host.save_write = host_save_write;
    s_host.exit_requested = host_exit_requested;
    s_host.fatal = host_fatal;

    typedef const retro_core_api_t *(*entry_fn_t)(void);
    entry_fn_t entry = (entry_fn_t)((uintptr_t)s_exec + 0);
    /* Entry point is stored in the ELF header; re-read from image load. */
    {
        uint32_t e_entry = rd32(s_elf + 24);
        entry = (entry_fn_t)((uintptr_t)s_exec + e_entry);
    }
    const retro_core_api_t *api = entry();
    if (api == NULL) {
        set_err(err, err_len, "Core entry returned NULL");
        goto fail_setup;
    }
    if (api->abi_version != RETRO_CORE_ABI_VERSION) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Core ABI v%lu unsupported",
                 (unsigned long)api->abi_version);
        set_err(err, err_len, msg);
        goto fail_setup;
    }
    if (api->init == NULL || api->run_frame == NULL ||
        api->id == NULL || api->name == NULL || api->version == NULL ||
        api->fps_milli < 1000) {
        set_err(err, err_len, "Core API table incomplete");
        goto fail_setup;
    }
    s_api = api;
    if (cb != NULL) {
        cb("Starting core", 55, ctx);
    }
    if (!api->init(&s_host)) {
        set_err(err, err_len, "Core init failed");
        goto fail_setup;
    }
    ESP_LOGI(TAG, "running core %s (%s %s) rom=%s size=%lu",
             api->id, api->name, api->version, s_rom_name,
             (unsigned long)s_rom_len);

    while (!s_exit_requested) {
        bool pause_req = false;
        s_input_mask = gather_input(&pause_req);
        if (pause_req) {
            bool resume = run_pause_menu();
            s_touch_prev = true;
            s_lr_prev = false;
            s_next_frame_us = 0;
            if (!resume) {
                s_exit_requested = true;
                break;
            }
            /* Redraw the next submitted frame fresh. */
            continue;
        }
        s_api->run_frame();
        if (s_frame_dirty) {
            if (s_touch_enabled) {
                draw_touch_overlay();
            }
            st7735_flush_rows_async(s_disp, 0, s_disp->panel_height);
            s_async_pending = true;
            s_frame_dirty = false;
        }
        if (s_exit_requested) {
            break;
        }
        pace_frame(s_api->fps_milli);
    }

    if (s_api != NULL && s_api->deinit != NULL) {
        s_api->deinit();
    }
    wait_async();
    if (s_fatal) {
        set_err(err, err_len, s_fatal_msg);
    }
    unload_core_elf();
    if (s_rom != NULL) {
        free(s_rom);
        s_rom = NULL;
    }
    if (s_last_src != NULL) {
        free(s_last_src);
        s_last_src = NULL;
    }
    if (s_shot_buf != NULL) {
        free(s_shot_buf);
        s_shot_buf = NULL;
    }
    s_api = NULL;
    s_disp = NULL;
    s_core = NULL;
    return !s_fatal;

fail_setup:
    unload_core_elf();
    if (s_rom != NULL) {
        free(s_rom);
        s_rom = NULL;
    }
    if (s_last_src != NULL) {
        free(s_last_src);
        s_last_src = NULL;
    }
    if (s_shot_buf != NULL) {
        free(s_shot_buf);
        s_shot_buf = NULL;
    }
    s_api = NULL;
    s_disp = NULL;
    s_core = NULL;
    return false;
}
