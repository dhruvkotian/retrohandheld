/* Cheat file loader and runtime toggle table.
 *
 * File: /sdcard/cheats/<rom>.cht
 *
 * Format (one or more code lines per named cheat):
 *   # comment
 *   [GSAv3] Rare Candy x999
 *   820257BC 03E7
 *   [CBA] Max Money
 *   820257BC 03E7
 *   [RAW] Set HP
 *   020257BC:03E7
 *
 * Supported type tags:
 *   GSAv1 / GameShark  - GameShark/Action Replay v1/v2 (16 hex digits)
 *   GSAv3 / AR         - Action Replay v3 (16 hex digits, encrypted seeds)
 *   CBA / CodeBreaker  - CodeBreaker (8 hex address + 4 hex value)
 *   RAW / VBA          - raw VBA write (8 hex address : 4/8 hex value)
 *
 * Subsequent non-header lines are added to the current named cheat, so
 * multiline codes (notably CodeBreaker) work by listing each line beneath
 * one header. All cheats load enabled; the pause menu toggles them live.
 */
#include "cheats.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "esp_log.h"
#include "sd_card.h"
#include "st7735.h"

#include "gba.h"
#include "globals.h"

#define TAG "CHEATS"
#define CHEAT_DIR SD_MOUNT_POINT "/cheats"
#define MAX_CHEAT_GROUPS 32
#define CHEAT_NAME_LEN 32

typedef enum {
    CT_NONE = 0,
    CT_GSA1,
    CT_GSA3,
    CT_CBA,
    CT_RAW,
} cheat_type_t;

typedef struct {
    char name[CHEAT_NAME_LEN];
    int first;
    int count;
    bool enabled;
} cheat_group_t;

static cheat_group_t sGroups[MAX_CHEAT_GROUPS];
static int sGroupCount;
static char sFilePath[320];

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) {
        *--e = 0;
    }
    return s;
}

static void normalize_token(char *dst, size_t dstLen, const char *src)
{
    size_t n = 0;
    for (; *src && n + 1 < dstLen; src++) {
        if (isalnum((unsigned char)*src)) {
            dst[n++] = (char)toupper((unsigned char)*src);
        }
    }
    dst[n] = 0;
}

static cheat_type_t parse_type(const char *token)
{
    char t[32];
    normalize_token(t, sizeof(t), token);
    if (strcmp(t, "GSA1") == 0 || strcmp(t, "GSAV1") == 0 ||
        strcmp(t, "GAMESHARK") == 0 || strcmp(t, "GAMESHARKV1") == 0 ||
        strcmp(t, "GAMESHARKV2") == 0 || strcmp(t, "V1") == 0 ||
        strcmp(t, "AR1") == 0 || strcmp(t, "AR2") == 0) {
        return CT_GSA1;
    }
    if (strcmp(t, "GSA3") == 0 || strcmp(t, "GSAV3") == 0 ||
        strcmp(t, "AR") == 0 || strcmp(t, "AR3") == 0 ||
        strcmp(t, "ACTIONREPLAY") == 0 ||
        strcmp(t, "ACTIONREPLAYV3") == 0 || strcmp(t, "V3") == 0) {
        return CT_GSA3;
    }
    if (strcmp(t, "CBA") == 0 || strcmp(t, "CB") == 0 ||
        strcmp(t, "CODEBREAKER") == 0) {
        return CT_CBA;
    }
    if (strcmp(t, "RAW") == 0 || strcmp(t, "VBA") == 0 ||
        strcmp(t, "RAM") == 0) {
        return CT_RAW;
    }
    return CT_NONE;
}

static int collect_hex(const char *src, char *dst, size_t dstLen)
{
    int n = 0;
    for (; *src; src++) {
        if (isxdigit((unsigned char)*src)) {
            if ((size_t)n + 1 >= dstLen) {
                return -1;
            }
            dst[n++] = (char)toupper((unsigned char)*src);
        } else if (isspace((unsigned char)*src) || *src == '-' ||
                   *src == '_' || *src == ':' || *src == ' ') {
            continue;
        } else {
            return -1;
        }
    }
    dst[n] = 0;
    return n;
}

static bool add_code_line(cheat_type_t type, const char *line,
                          const char *desc)
{
    if (type == CT_GSA1 || type == CT_GSA3) {
        char hex[24];
        int n = collect_hex(line, hex, sizeof(hex));
        if (n != 16) {
            return false;
        }
        int before = cheatsNumber;
        cheatsAddGSACode(hex, desc, type == CT_GSA3);
        return cheatsNumber > before;
    }
    if (type == CT_CBA) {
        char hex[24];
        int n = collect_hex(line, hex, sizeof(hex));
        if (n != 12) {
            return false;
        }
        char code[16];
        snprintf(code, sizeof(code), "%.8s %.4s", hex, hex + 8);
        int before = cheatsNumber;
        cheatsAddCBACode(code, desc);
        return cheatsNumber > before;
    }
    if (type == CT_RAW) {
        /* Accept "ADDR:VALUE" with optional spaces around the colon. */
        const char *colon = strchr(line, ':');
        if (colon == NULL) {
            return false;
        }
        char left[32], right[32];
        size_t ln = (size_t)(colon - line);
        if (ln >= sizeof(left)) {
            return false;
        }
        memcpy(left, line, ln);
        left[ln] = 0;
        snprintf(right, sizeof(right), "%s", colon + 1);
        char hexL[16], hexR[16];
        if (collect_hex(left, hexL, sizeof(hexL)) != 8 ||
            collect_hex(right, hexR, sizeof(hexR)) <= 0) {
            return false;
        }
        size_t rn = strlen(hexR);
        if (rn != 4 && rn != 8) {
            return false;
        }
        char code[24];
        snprintf(code, sizeof(code), "%s:%s", hexL, hexR);
        int before = cheatsNumber;
        cheatsAddCheatCode(code, desc);
        return cheatsNumber > before;
    }
    return false;
}

static void load_file(void)
{
    st7735_bus_lock();
    errno = 0;
    FILE *f = fopen(sFilePath, "r");
    if (f == NULL) {
        int open_errno = errno;
        st7735_bus_unlock();
        if (open_errno != ENOENT) {
            ESP_LOGE(TAG, "cannot open cheat file %s: %s", sFilePath,
                     strerror(open_errno));
            sd_card_note_io_failure("cheat file open");
        } else {
            ESP_LOGI(TAG, "no cheat file at %s", sFilePath);
        }
        return;
    }

    cheat_type_t pendType = CT_NONE;
    char pendName[CHEAT_NAME_LEN] = "";
    int curGroup = -1;
    char line[160];
    int lineNo = 0;
    int skipped = 0;

    while (fgets(line, sizeof(line), f) != NULL) {
        lineNo++;
        char *s = trim(line);
        if (s[0] == 0 || s[0] == '#' ||
            (s[0] == '/' && s[1] == '/')) {
            continue;
        }
        if (s[0] == '[') {
            char *end = strchr(s, ']');
            if (end == NULL) {
                ESP_LOGW(TAG, "%s:%d: missing ']'", sFilePath, lineNo);
                pendType = CT_NONE;
                curGroup = -1;
                continue;
            }
            *end = 0;
            pendType = parse_type(s + 1);
            char *desc = trim(end + 1);
            if (desc[0] == 0) {
                desc = trim(s + 1);
            }
            snprintf(pendName, sizeof(pendName), "%s", desc);
            curGroup = -1;
            if (pendType == CT_NONE) {
                ESP_LOGW(TAG, "%s:%d: unknown cheat type [%s]",
                         sFilePath, lineNo, s + 1);
            }
            continue;
        }
        if (pendType == CT_NONE) {
            skipped++;
            continue;
        }
        int before = cheatsNumber;
        bool ok = add_code_line(pendType, s, pendName);
        if (!ok) {
            skipped++;
            ESP_LOGW(TAG, "%s:%d: invalid/unhandled code line: %s",
                     sFilePath, lineNo, s);
            continue;
        }
        if (curGroup < 0) {
            if (sGroupCount >= MAX_CHEAT_GROUPS) {
                skipped++;
                continue;
            }
            curGroup = sGroupCount++;
            cheat_group_t *g = &sGroups[curGroup];
            memset(g, 0, sizeof(*g));
            snprintf(g->name, sizeof(g->name), "%s", pendName);
            g->first = before;
            g->count = cheatsNumber - before;
            g->enabled = true;
        } else {
            sGroups[curGroup].count += cheatsNumber - before;
        }
    }
    bool read_failed = ferror(f) != 0;
    fclose(f);
    st7735_bus_unlock();
    if (read_failed) {
        ESP_LOGE(TAG, "error reading cheat file %s", sFilePath);
        sd_card_note_io_failure("cheat file read");
    }

    ESP_LOGI(TAG, "loaded %s: %d cheats / %d core codes (%d skipped)",
             sFilePath, sGroupCount, cheatsNumber, skipped);
    for (int i = 0; i < sGroupCount; i++) {
        ESP_LOGI(TAG, "  [%d] %s (%d codes)", i, sGroups[i].name,
                 sGroups[i].count);
    }
}

void cheatsInit(const char *romName)
{
    sGroupCount = 0;
    memset(sGroups, 0, sizeof(sGroups));
    sFilePath[0] = 0;
    if (romName == NULL) {
        return;
    }
    const char *slash = strrchr(romName, '/');
    const char *base = slash ? slash + 1 : romName;
    char name[64];
    snprintf(name, sizeof(name), "%s", base);
    char *dot = strrchr(name, '.');
    if (dot != NULL) {
        *dot = 0;
    }
    snprintf(sFilePath, sizeof(sFilePath), "%s/%s.cht", CHEAT_DIR, name);
    ESP_LOGI(TAG, "looking for cheats at %s", sFilePath);
    load_file();
}

int cheatsGroupCount(void)
{
    return sGroupCount;
}

const char *cheatsGroupName(int index)
{
    if (index < 0 || index >= sGroupCount) {
        return "";
    }
    return sGroups[index].name;
}

bool cheatsGroupEnabled(int index)
{
    if (index < 0 || index >= sGroupCount) {
        return false;
    }
    return sGroups[index].enabled;
}

void cheatsGroupSetEnabled(int index, bool enabled)
{
    if (index < 0 || index >= sGroupCount) {
        return;
    }
    cheat_group_t *g = &sGroups[index];
    g->enabled = enabled;
    for (int i = 0; i < g->count; i++) {
        int coreIdx = g->first + i;
        if (coreIdx < 0 || coreIdx >= cheatsNumber) {
            continue;
        }
        if (enabled) {
            cheatsEnable(coreIdx);
        } else {
            cheatsDisable(coreIdx);
        }
    }
    ESP_LOGI(TAG, "cheat '%s' %s", g->name, enabled ? "ON" : "OFF");
}

const char *cheatsFilePath(void)
{
    return sFilePath;
}
