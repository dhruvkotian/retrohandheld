/* Save persistence: libretro_save_buf <-> /sdcard/saves/<rom>.sav
 *
 * The GBA core keeps the emulated cartridge save chip entirely inside
 * libretro_save_buf (128KB flash + 8KB EEPROM = 0x22000 bytes).  We checksum
 * that buffer every few seconds and flush via temp+rename only after a change
 * has stayed stable across two checks, so a save caught mid-write is never
 * persisted torn.
 */
#include "save.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "board_pins.h"
#include "sd_card.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "st7735.h"

#include "types.h"
#include "gba.h"
#include "globals.h"

extern "C" void espgba_renderer_after_state_load(void);

#define TAG "SAVE"
#define SAVE_DIR SD_MOUNT_POINT "/saves"
#define SAVE_CHECK_MS 3000

static char gPath[320];
static char gTmp[320];
static bool gEnabled;
static uint32_t gFlushedSum;
static uint32_t gPrevSum;
static bool gPrevDiffers;
static TickType_t gLastCheck;

static uint32_t saveSum(void)
{
    const uint32_t *p = (const uint32_t *)libretro_save_buf;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < LIBRETRO_SAVE_BUF_LEN / 4; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

void saveInit(const char *romName)
{
    gEnabled = false;
    if (!libretro_save_buf) {
        ESP_LOGW(TAG, "no save buffer allocated");
        return;
    }
    if (!sd_card_is_mounted()) {
        ESP_LOGW(TAG, "SD card not mounted: battery saves disabled");
        return;
    }

    char base[256];
    snprintf(base, sizeof(base), "%s", romName);
    char *dot = strrchr(base, '.');
    if (dot) {
        *dot = 0;
    }
    snprintf(gPath, sizeof(gPath), "%s/%s.sav", SAVE_DIR, base);
    snprintf(gTmp, sizeof(gTmp), "%s/%s.tmp", SAVE_DIR, base);

    st7735_bus_lock();
    (void)mkdir(SAVE_DIR, 0775);
    FILE *f = fopen(gPath, "rb");
    if (f) {
        size_t got = fread(libretro_save_buf, 1, LIBRETRO_SAVE_BUF_LEN, f);
        fclose(f);
        ESP_LOGI(TAG, "loaded %u bytes from %s", (unsigned)got, gPath);
    } else {
        ESP_LOGI(TAG, "no existing save at %s", gPath);
    }
    st7735_bus_unlock();

    gEnabled = true;
    gFlushedSum = saveSum();
    gPrevSum = gFlushedSum;
    gPrevDiffers = false;
    gLastCheck = xTaskGetTickCount();
}

bool saveFlush(void)
{
    if (!gEnabled) {
        return false;
    }
    if (!sd_card_is_mounted()) {
        gEnabled = false;
        ESP_LOGE(TAG, "SD card not mounted: battery saves disabled");
        return false;
    }

    st7735_bus_lock();
    uint32_t sum = saveSum();
    const char *fail = NULL;
    FILE *f = fopen(gTmp, "wb");
    if (!f) {
        fail = "open";
    } else {
        size_t put = fwrite(libretro_save_buf, 1, LIBRETRO_SAVE_BUF_LEN, f);
        int close_rc = fclose(f);
        if (put != LIBRETRO_SAVE_BUF_LEN) {
            fail = "write";
            unlink(gTmp);
        } else if (close_rc != 0) {
            fail = "close";
            unlink(gTmp);
        } else {
            unlink(gPath);
            if (rename(gTmp, gPath) != 0) {
                fail = "rename";
                unlink(gTmp);
            }
        }
    }
    st7735_bus_unlock();

    if (fail != NULL) {
        ESP_LOGE(TAG, "battery save %s failed for %s", fail, gTmp);
        sd_card_note_io_failure("battery save");
        if (!sd_card_is_mounted()) {
            gEnabled = false;
            ESP_LOGE(TAG, "SD card lost: battery saves disabled");
        }
        return false;
    }

    gFlushedSum = sum;
    gPrevSum = sum;
    gPrevDiffers = false;
    ESP_LOGI(TAG, "flushed %u bytes to %s", (unsigned)LIBRETRO_SAVE_BUF_LEN,
             gPath);
    return true;
}

void saveTick(void)
{
    if (!gEnabled) {
        return;
    }
    TickType_t now = xTaskGetTickCount();
    if ((now - gLastCheck) * portTICK_PERIOD_MS < SAVE_CHECK_MS) {
        return;
    }
    gLastCheck = now;

    uint32_t sum = saveSum();
    bool differs = sum != gFlushedSum;
    if (differs && gPrevDiffers && sum == gPrevSum) {
        saveFlush();
    } else {
        gPrevSum = sum;
        gPrevDiffers = differs;
    }
}


/* ------------------------------------------------------------------------
 * Save states
 *
 * Core state layout is defined by CPUWriteState() in components/gba/src/
 * gba.cpp. The complete payload is ~680 KB; we stage it in PSRAM and wrap it
 * in a small validated file header. Slot files live in /sdcard/states and
 * are written via temp+rename so a power cut cannot leave a torn state.
 * ---------------------------------------------------------------------- */

#define STATES_DIR SD_MOUNT_POINT "/states"
#define STATE_MAGIC "GBASS01"
#define STATE_FORMAT_VERSION 1u
#define STATE_BUF_CAP (1024u * 1024u)

typedef struct __attribute__((packed)) {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_size;
    uint32_t payload_size;
    uint32_t payload_crc;
    uint32_t core_version;
    uint32_t slot;
    uint32_t timestamp;
    uint8_t rom_id[16];
    char rom_base[48];
} state_header_t;

static char gStateBase[48];
static char gStatePath[320];
static char gStateTmp[340];
static uint8_t *gStateBuf;

static void setErr(char *err, size_t errLen, const char *msg)
{
    if (err != NULL && errLen > 0) {
        snprintf(err, errLen, "%s", msg);
    }
}

static uint32_t crc32_calc(const uint8_t *data, size_t len)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
        }
    }
    return c ^ 0xFFFFFFFFu;
}

static bool stateAllocBuf(char *err, size_t errLen)
{
    if (gStateBuf != NULL) {
        return true;
    }
    gStateBuf = (uint8_t *)heap_caps_malloc(
        STATE_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (gStateBuf == NULL) {
        gStateBuf = (uint8_t *)heap_caps_malloc(
            STATE_BUF_CAP, MALLOC_CAP_8BIT);
    }
    if (gStateBuf == NULL) {
        setErr(err, errLen, "No memory for save-state buffer");
        return false;
    }
    ESP_LOGI(TAG, "state buffer allocated: %p (%u bytes)",
             gStateBuf, (unsigned)STATE_BUF_CAP);
    return true;
}

static bool statePaths(int slot)
{
    if (slot < 1 || slot > SAVE_STATE_SLOTS || gStateBase[0] == 0) {
        return false;
    }
    snprintf(gStatePath, sizeof(gStatePath), "%s/%s.slot%d",
             STATES_DIR, gStateBase, slot);
    snprintf(gStateTmp, sizeof(gStateTmp), "%s.tmp", gStatePath);
    return true;
}

void saveStateInit(const char *romName)
{
    gStateBase[0] = 0;
    if (romName == NULL) {
        return;
    }
    (void)mkdir(STATES_DIR, 0775);

    const char *slash = strrchr(romName, '/');
    const char *base = slash ? slash + 1 : romName;
    snprintf(gStateBase, sizeof(gStateBase), "%s", base);
    char *dot = strrchr(gStateBase, '.');
    if (dot != NULL) {
        *dot = 0;
    }
    ESP_LOGI(TAG, "save-state slots ready under %s for %s",
             STATES_DIR, gStateBase);
}

bool saveStateExists(int slot)
{
    if (!statePaths(slot)) {
        return false;
    }
    st7735_bus_lock();
    struct stat st;
    bool ok = stat(gStatePath, &st) == 0 && st.st_size > 0;
    st7735_bus_unlock();
    return ok;
}

bool saveStateSave(int slot, char *err, size_t errLen)
{
    if (!gEnabled) {
        setErr(err, errLen, "SD card not mounted");
        return false;
    }
    if (!sd_card_is_mounted()) {
        gEnabled = false;
        setErr(err, errLen, "SD card not mounted");
        return false;
    }
    if (!statePaths(slot)) {
        setErr(err, errLen, "Invalid save-state slot");
        return false;
    }
    if (!stateAllocBuf(err, errLen)) {
        return false;
    }
    if (rom == NULL) {
        setErr(err, errLen, "No ROM mapped");
        return false;
    }

    unsigned payloadLen = CPUWriteState(gStateBuf, STATE_BUF_CAP);
    if (payloadLen == 0 || payloadLen > STATE_BUF_CAP) {
        setErr(err, errLen, "Core produced invalid state size");
        return false;
    }

    state_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, STATE_MAGIC, sizeof(hdr.magic));
    hdr.format_version = STATE_FORMAT_VERSION;
    hdr.header_size = (uint32_t)sizeof(hdr);
    hdr.payload_size = payloadLen;
    hdr.payload_crc = crc32_calc(gStateBuf, payloadLen);
    hdr.core_version = SAVE_GAME_VERSION;
    hdr.slot = (uint32_t)slot;
    hdr.timestamp = (uint32_t)time(NULL);
    memcpy(hdr.rom_id, rom + 0xA0, sizeof(hdr.rom_id));
    memcpy(hdr.rom_base, gStateBase, sizeof(hdr.rom_base));

    st7735_bus_lock();
    (void)mkdir(STATES_DIR, 0775);
    FILE *f = fopen(gStateTmp, "wb");
    if (f == NULL) {
        st7735_bus_unlock();
        setErr(err, errLen, "Cannot open save-state temp file");
        return false;
    }
    bool ok = fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
              fwrite(gStateBuf, 1, payloadLen, f) == payloadLen;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (ok) {
        unlink(gStatePath);
        if (rename(gStateTmp, gStatePath) != 0) {
            ok = false;
        }
    }
    if (!ok) {
        unlink(gStateTmp);
    }
    st7735_bus_unlock();

    if (!ok) {
        sd_card_note_io_failure("save state write");
        if (!sd_card_is_mounted()) {
            gEnabled = false;
        }
        setErr(err, errLen, sd_card_is_mounted()
                                ? "SD write failed for save state"
                                : "SD card not mounted");
        return false;
    }
    ESP_LOGI(TAG, "saved state slot %d: %u bytes (crc %08x) -> %s",
             slot, payloadLen, (unsigned)hdr.payload_crc, gStatePath);
    return true;
}

bool saveStateLoad(int slot, char *err, size_t errLen)
{
    if (!gEnabled || !sd_card_is_mounted()) {
        if (!sd_card_is_mounted()) {
            gEnabled = false;
        }
        setErr(err, errLen, "SD card not mounted");
        return false;
    }
    if (!statePaths(slot)) {
        setErr(err, errLen, "Invalid save-state slot");
        return false;
    }
    if (!stateAllocBuf(err, errLen)) {
        return false;
    }
    if (rom == NULL) {
        setErr(err, errLen, "No ROM mapped");
        return false;
    }

    st7735_bus_lock();
    errno = 0;
    FILE *f = fopen(gStatePath, "rb");
    if (f == NULL) {
        int open_errno = errno;
        st7735_bus_unlock();
        if (open_errno != ENOENT) {
            sd_card_note_io_failure("save state open");
            setErr(err, errLen, "SD read failed for save state");
        } else {
            setErr(err, errLen, "Slot is empty");
        }
        return false;
    }
    state_header_t hdr;
    bool ok = fread(&hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    if (!ok) {
        bool read_failed = ferror(f) != 0;
        fclose(f);
        st7735_bus_unlock();
        if (read_failed) {
            sd_card_note_io_failure("save state read");
            setErr(err, errLen, "SD read failed for save state");
        } else {
            setErr(err, errLen, "State file header is truncated");
        }
        return false;
    }
    if (memcmp(hdr.magic, STATE_MAGIC, sizeof(hdr.magic)) != 0 ||
        hdr.format_version != STATE_FORMAT_VERSION ||
        hdr.header_size != sizeof(hdr) ||
        hdr.core_version != SAVE_GAME_VERSION ||
        hdr.slot != (uint32_t)slot) {
        fclose(f);
        st7735_bus_unlock();
        setErr(err, errLen, "Incompatible save-state file");
        return false;
    }
    if (hdr.payload_size == 0 || hdr.payload_size > STATE_BUF_CAP) {
        fclose(f);
        st7735_bus_unlock();
        setErr(err, errLen, "Invalid save-state size");
        return false;
    }
    if (memcmp(hdr.rom_id, rom + 0xA0, sizeof(hdr.rom_id)) != 0) {
        fclose(f);
        st7735_bus_unlock();
        setErr(err, errLen, "State belongs to a different ROM");
        return false;
    }
    size_t got = fread(gStateBuf, 1, hdr.payload_size, f);
    bool payload_read_failed = ferror(f) != 0;
    fclose(f);
    st7735_bus_unlock();

    if (got != hdr.payload_size) {
        if (payload_read_failed) {
            sd_card_note_io_failure("save state read");
            setErr(err, errLen, "SD read failed for save state");
        } else {
            setErr(err, errLen, "State file is truncated");
        }
        return false;
    }
    uint32_t crc = crc32_calc(gStateBuf, hdr.payload_size);
    if (crc != hdr.payload_crc) {
        setErr(err, errLen, "Save-state checksum mismatch");
        return false;
    }
    if (!CPUReadState(gStateBuf, hdr.payload_size)) {
        setErr(err, errLen, "Core rejected save state");
        return false;
    }
    espgba_renderer_after_state_load();
    /* Keep the battery save in sync with the restored cartridge state. */
    saveFlush();
    ESP_LOGI(TAG, "loaded state slot %d: %u bytes (crc %08x)",
             slot, (unsigned)hdr.payload_size, (unsigned)crc);
    return true;
}
