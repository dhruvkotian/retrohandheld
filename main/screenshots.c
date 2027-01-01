#include "screenshots.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sd_card.h"
#include "st7735.h"

static const char *TAG = "screenshots";

typedef struct __attribute__((packed)) {
    uint16_t type;
    uint32_t size;
    uint16_t reserved1;
    uint16_t reserved2;
    uint32_t offset;
} bmp_file_header_t;

typedef struct __attribute__((packed)) {
    uint32_t size;
    int32_t width;
    int32_t height;
    uint16_t planes;
    uint16_t bpp;
    uint32_t compression;
    uint32_t image_size;
    int32_t x_ppm;
    int32_t y_ppm;
    uint32_t colors_used;
    uint32_t colors_important;
} bmp_info_header_t;

static uint16_t bswap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static bool has_bmp_suffix(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".bmp") == 0;
}

static bool safe_name(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return false;
    }
    for (const char *p = name; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            return false;
        }
    }
    return true;
}

static void set_error(char *err, size_t err_len, const char *msg)
{
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", msg);
    }
}

static bool parse_shot_index(const char *name, unsigned *out)
{
    unsigned idx = 0;
    int consumed = 0;
    if (name == NULL || out == NULL) {
        return false;
    }
    if (sscanf(name, "shot_%u.bmp%n", &idx, &consumed) != 1) {
        return false;
    }
    if (name[consumed] != '\0') {
        return false;
    }
    *out = idx;
    return true;
}

static int screenshot_compare(const void *a, const void *b)
{
    const screenshot_entry_t *sa = (const screenshot_entry_t *)a;
    const screenshot_entry_t *sb = (const screenshot_entry_t *)b;
    unsigned ia = 0, ib = 0;
    bool pa = parse_shot_index(sa->name, &ia);
    bool pb = parse_shot_index(sb->name, &ib);
    if (pa && pb && ia != ib) {
        return ia > ib ? -1 : 1; /* newest sequential name first */
    }
    return strcasecmp(sb->name, sa->name);
}

int screenshot_scan(screenshot_list_t *list)
{
    if (list == NULL) {
        return -1;
    }
    memset(list, 0, sizeof(*list));
    if (!sd_card_is_mounted()) {
        return -1;
    }

    st7735_bus_lock();
    bool mkdir_failed = false;
    errno = 0;
    if (mkdir(SCREENSHOT_DIR, 0775) != 0 && errno != EEXIST) {
        ESP_LOGW(TAG, "mkdir %s: %s", SCREENSHOT_DIR, strerror(errno));
        mkdir_failed = true;
    }
    errno = 0;
    DIR *dir = opendir(SCREENSHOT_DIR);
    if (dir == NULL) {
        int err = errno;
        st7735_bus_unlock();
        ESP_LOGE(TAG, "cannot open %s: %s", SCREENSHOT_DIR, strerror(err));
        if (err != ENOENT || mkdir_failed) {
            sd_card_note_io_failure("screenshot scan");
        }
        /* A healthy card with a missing folder simply has no screenshots,
         * but an I/O failure should surface as an error to the caller. */
        return (sd_card_is_mounted() && err == ENOENT && !mkdir_failed) ? 0 : -1;
    }

    struct dirent *de;
    bool read_error = false;
    errno = 0;
    while ((de = readdir(dir)) != NULL) {
        errno = 0;
        if (de->d_name[0] == '.' || !has_bmp_suffix(de->d_name)) {
            continue;
        }
        char full[320];
        snprintf(full, sizeof(full), "%s/%s", SCREENSHOT_DIR, de->d_name);
        struct stat st;
        uint32_t size = 0;
        if (stat(full, &st) == 0) {
            size = (uint32_t)st.st_size;
        }
        list->total++;
        if (list->count < MAX_SCREENSHOTS) {
            screenshot_entry_t *e = &list->items[list->count++];
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            e->size = size;
        }
    }
    if (errno != 0) {
        read_error = true;
        ESP_LOGE(TAG, "reading %s: %s", SCREENSHOT_DIR, strerror(errno));
    }
    closedir(dir);
    st7735_bus_unlock();
    if (read_error) {
        memset(list, 0, sizeof(*list));
        sd_card_note_io_failure("screenshot directory read");
        return -1;
    }

    qsort(list->items, (size_t)list->count, sizeof(list->items[0]),
          screenshot_compare);
    ESP_LOGI(TAG, "%s: %d screenshot(s) (%d stored)", SCREENSHOT_DIR,
             list->total, list->count);
    return list->count;
}

static int next_screenshot_index(void)
{
    int max_idx = 0;
    DIR *dir = opendir(SCREENSHOT_DIR);
    if (dir == NULL) {
        return -1;
    }
    struct dirent *de;
    errno = 0;
    while ((de = readdir(dir)) != NULL) {
        errno = 0;
        unsigned idx = 0;
        if (parse_shot_index(de->d_name, &idx) && idx < 1000000u) {
            if (idx > (unsigned)max_idx) {
                max_idx = (int)idx;
            }
        }
    }
    bool read_err = errno != 0;
    closedir(dir);
    if (read_err || max_idx >= 999999) {
        return -1;
    }
    return max_idx + 1;
}

bool screenshot_save_bmp(const uint16_t *pixels, int width, int height,
                         char *out_name, size_t out_name_len,
                         char *err, size_t err_len)
{
    if (pixels == NULL || width <= 0 || height <= 0 ||
        width > SCREENSHOT_MAX_WIDTH || height > SCREENSHOT_MAX_HEIGHT) {
        set_error(err, err_len, "Invalid screenshot frame");
        return false;
    }
    if (!sd_card_is_mounted()) {
        set_error(err, err_len, "SD card not mounted");
        return false;
    }

    const int row_bytes = width * 3;
    const int stride = (row_bytes + 3) & ~3;
    const uint32_t image_size = (uint32_t)stride * (uint32_t)height;
    const uint32_t file_size = 14u + 40u + image_size;

    uint8_t *row = (uint8_t *)malloc((size_t)stride);
    if (row == NULL) {
        set_error(err, err_len, "No memory for screenshot");
        return false;
    }

    bmp_file_header_t file_hdr;
    bmp_info_header_t info_hdr;
    memset(&file_hdr, 0, sizeof(file_hdr));
    memset(&info_hdr, 0, sizeof(info_hdr));
    file_hdr.type = 0x4D42u; /* "BM" */
    file_hdr.size = file_size;
    file_hdr.offset = 14u + 40u;
    info_hdr.size = 40u;
    info_hdr.width = width;
    info_hdr.height = height;
    info_hdr.planes = 1;
    info_hdr.bpp = 24;
    info_hdr.compression = 0;
    info_hdr.image_size = image_size;

    bool ok = false;
    bool io_failed = false;
    char name[64];
    name[0] = '\0';
    char path[128], tmp[136];

    st7735_bus_lock();
    errno = 0;
    if (mkdir(SCREENSHOT_DIR, 0775) != 0 && errno != EEXIST) {
        io_failed = true;
    }
    int idx = next_screenshot_index();
    if (idx <= 0) {
        set_error(err, err_len, "Cannot scan screenshot folder");
        io_failed = true;
    } else {
        snprintf(name, sizeof(name), "shot_%04d.bmp", idx);
        snprintf(path, sizeof(path), "%s/%s", SCREENSHOT_DIR, name);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);

        FILE *f = fopen(tmp, "wb");
        if (f == NULL) {
            set_error(err, err_len, "Cannot create screenshot file");
            io_failed = true;
        } else {
            ok = true;
            if (fwrite(&file_hdr, 1, sizeof(file_hdr), f) != sizeof(file_hdr) ||
                fwrite(&info_hdr, 1, sizeof(info_hdr), f) != sizeof(info_hdr)) {
                set_error(err, err_len, "Cannot write screenshot header");
                io_failed = true;
                ok = false;
            }
            for (int y = height - 1; y >= 0 && ok; y--) {
                const uint16_t *src = pixels + (size_t)y * (size_t)width;
                for (int x = 0; x < width; x++) {
                    uint16_t c = bswap16(src[x]);
                    unsigned r = (c >> 11) & 0x1Fu;
                    unsigned g = (c >> 5) & 0x3Fu;
                    unsigned b = c & 0x1Fu;
                    row[x * 3 + 0] = (uint8_t)((b << 3) | (b >> 2));
                    row[x * 3 + 1] = (uint8_t)((g << 2) | (g >> 4));
                    row[x * 3 + 2] = (uint8_t)((r << 3) | (r >> 2));
                }
                if (stride > row_bytes) {
                    memset(row + row_bytes, 0, (size_t)(stride - row_bytes));
                }
                if (fwrite(row, 1, (size_t)stride, f) != (size_t)stride) {
                    set_error(err, err_len, "SD card write failed");
                    io_failed = true;
                    ok = false;
                }
            }
            if (fclose(f) != 0 && ok) {
                set_error(err, err_len, "SD card flush failed");
                io_failed = true;
                ok = false;
            }
        }
        if (ok) {
            unlink(path);
            if (rename(tmp, path) != 0) {
                set_error(err, err_len, "Cannot finalise screenshot");
                io_failed = true;
                ok = false;
            }
        }
        if (!ok) {
            unlink(tmp);
        }
    }
    st7735_bus_unlock();
    free(row);
    if (io_failed) {
        sd_card_note_io_failure("screenshot save");
    }

    if (ok) {
        if (out_name != NULL && out_name_len > 0) {
            snprintf(out_name, out_name_len, "%s", name);
        }
        ESP_LOGI(TAG, "saved %s (%dx%d, %u bytes)", name, width, height,
                 (unsigned)file_size);
    } else {
        ESP_LOGE(TAG, "screenshot save failed: %s",
                 err != NULL && err_len > 0 ? err : "unknown");
    }
    return ok;
}

bool screenshot_load_bmp(const char *name, uint16_t *out, int max_w, int max_h,
                         int *out_w, int *out_h, char *err, size_t err_len)
{
    if (!safe_name(name) || out == NULL || max_w <= 0 || max_h <= 0) {
        set_error(err, err_len, "Invalid screenshot");
        return false;
    }
    if (!sd_card_is_mounted()) {
        set_error(err, err_len, "SD card not mounted");
        return false;
    }

    char path[320];
    snprintf(path, sizeof(path), "%s/%s", SCREENSHOT_DIR, name);

    bool ok = false;
    bool io_failed = false;
    uint8_t *row = NULL;
    st7735_bus_lock();
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        int open_errno = errno;
        set_error(err, err_len, open_errno == ENOENT
                                   ? "Screenshot not found"
                                   : "Cannot open screenshot");
        io_failed = open_errno != ENOENT;
        st7735_bus_unlock();
        if (io_failed) {
            sd_card_note_io_failure("screenshot open");
        }
        return false;
    }

    bmp_file_header_t file_hdr;
    bmp_info_header_t info_hdr;
    size_t hdr_got = fread(&file_hdr, 1, sizeof(file_hdr), f);
    size_t info_got = hdr_got == sizeof(file_hdr)
                          ? fread(&info_hdr, 1, sizeof(info_hdr), f)
                          : 0;
    if (ferror(f)) {
        io_failed = true;
    }
    if (hdr_got != sizeof(file_hdr) || info_got != sizeof(info_hdr) ||
        file_hdr.type != 0x4D42u || info_hdr.size < 40 ||
        info_hdr.planes != 1 || info_hdr.bpp != 24 ||
        info_hdr.compression != 0 || info_hdr.width <= 0 ||
        info_hdr.height == 0 || info_hdr.height == INT32_MIN) {
        set_error(err, err_len, "Unsupported BMP file");
    } else {
        int width = info_hdr.width;
        bool top_down = info_hdr.height < 0;
        long abs_h = top_down ? -(long)info_hdr.height
                              : (long)info_hdr.height;
        if (width > max_w || abs_h > max_h ||
            width > SCREENSHOT_MAX_WIDTH || abs_h > SCREENSHOT_MAX_HEIGHT) {
            set_error(err, err_len, "Screenshot too large");
        } else if (file_hdr.offset < 14u + 40u ||
                   file_hdr.offset > 0x7FFFFFFFu) {
            set_error(err, err_len, "Invalid BMP offset");
        } else {
            int height = (int)abs_h;
            int stride = ((width * 3) + 3) & ~3;
            if (fseek(f, (long)file_hdr.offset, SEEK_SET) != 0) {
                set_error(err, err_len, "Invalid BMP offset");
            } else {
                row = (uint8_t *)malloc((size_t)stride);
                if (row == NULL) {
                    set_error(err, err_len, "No memory for screenshot");
                } else {
                    ok = true;
                    for (int i = 0; i < height && ok; i++) {
                        if (fread(row, 1, (size_t)stride, f) !=
                            (size_t)stride) {
                            bool io_err = ferror(f) != 0;
                            io_failed = io_err;
                            set_error(err, err_len, io_err
                                                      ? "SD read failed"
                                                      : "Truncated screenshot");
                            ok = false;
                            break;
                        }
                        int y = top_down ? i : (height - 1 - i);
                        uint16_t *dst = out + (size_t)y * (size_t)width;
                        for (int x = 0; x < width; x++) {
                            unsigned b = row[x * 3 + 0];
                            unsigned g = row[x * 3 + 1];
                            unsigned r = row[x * 3 + 2];
                            dst[x] = (uint16_t)(((r & 0xF8u) << 8) |
                                                ((g & 0xFCu) << 3) |
                                                (b >> 3));
                        }
                    }
                    if (ok) {
                        if (out_w != NULL) *out_w = width;
                        if (out_h != NULL) *out_h = height;
                    }
                }
            }
        }
    }
    fclose(f);
    free(row);
    st7735_bus_unlock();
    if (io_failed) {
        sd_card_note_io_failure("screenshot load");
    }
    if (!ok) {
        ESP_LOGE(TAG, "load %s failed: %s", name,
                 err != NULL && err_len > 0 ? err : "unknown");
    }
    return ok;
}
