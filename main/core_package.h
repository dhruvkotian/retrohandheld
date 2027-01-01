#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Core package format (schema 1): a .core.zip containing manifest.json,
 * core.bin, optional icon.png and LICENSE.  Installed packages live under
 * /sdcard/cores/<id>/; pending packages live in /sdcard/cores/inbox/. */

#define CORE_ID_MAX 32
#define CORE_NAME_MAX 48
#define CORE_VER_MAX 24
#define CORE_MAX_SYSTEMS 4
#define CORE_MAX_EXTENSIONS 6
#define CORE_MAX_ENTRIES 24
#define CORE_MAX_INBOX 8
#define CORE_MANIFEST_MAX 8192
#define CORE_ZIP_MAX_BYTES (4u * 1024u * 1024u)

#ifndef RETRO_CORE_REGISTRY_URL
#define RETRO_CORE_REGISTRY_URL \
    "https://dhruvkotian.dev/retrohandheld/cores/registry.json"
#endif

typedef struct {
    char id[CORE_ID_MAX];
    char name[CORE_NAME_MAX];
    char version[CORE_VER_MAX];
    uint32_t abi;
    uint32_t fps_milli;
    char systems[CORE_MAX_SYSTEMS][8];
    int system_count;
    char extensions[CORE_MAX_EXTENSIONS][8];
    int ext_count;
    char description[96];
} core_manifest_t;

typedef struct {
    core_manifest_t manifest;
    bool builtin;
    bool installed;   /* present and usable under /sdcard/cores/<id> */
    bool from_inbox;  /* pending .core.zip in /sdcard/cores/inbox */
    bool valid;       /* manifest parsed successfully */
    char dir[224];    /* installed directory, or "firmware" for built-in */
    char zip_path[192];
    char zip_name[128];
    char error[64];
    uint32_t core_size;
} core_entry_t;

typedef struct {
    core_entry_t items[CORE_MAX_ENTRIES];
    int count;
    int inbox_count;
} core_list_t;

/* Parse and validate a manifest JSON document (schema 1). */
bool core_manifest_parse_json(const char *json, size_t len,
                              core_manifest_t *out,
                              char *err, size_t err_len);

/* Inspect a .core.zip manifest without installing it. */
bool core_package_peek_zip(const char *zip_path, core_manifest_t *out,
                           char *err, size_t err_len);

/* Validate and install a .core.zip into /sdcard/cores/<id>/. Existing
 * installs of the same id are replaced only after the package has fully
 * validated. */
bool core_package_install_zip(const char *zip_path, core_entry_t *out,
                              char *err, size_t err_len);

bool core_package_uninstall(const char *id, char *err, size_t err_len);
bool core_package_delete_inbox(const char *zip_name, char *err, size_t err_len);

/* Scan built-in GBA, installed external cores, and inbox packages. */
void core_store_scan(core_list_t *list);

const core_entry_t *core_store_find(const core_list_t *list, const char *id);

/* Return the installed core that should handle a ROM filename, or NULL. */
const core_entry_t *core_store_match_rom(const core_list_t *list,
                                         const char *rom_name);

bool core_entry_supports_file(const core_entry_t *e, const char *filename);
const char *core_system_for_file(const char *filename);
bool core_manifest_valid_id(const char *id);

/* Fetch the static registry.json catalog and install missing/updated cores.
 * Progress callback receives short status labels and 0..100 percentages. */
typedef void (*core_sync_progress_cb_t)(const char *label, int pct, void *ctx);
bool core_remote_sync(const char *registry_url,
                      core_sync_progress_cb_t cb, void *ctx,
                      int *installed_count, int *updated_count,
                      char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
