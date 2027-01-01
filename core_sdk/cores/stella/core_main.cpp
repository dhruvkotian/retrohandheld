/*
 * Stella (Atari 2600) adapter for Retro Station OS core ABI v1.
 * Stella is distributed under the GNU GPL v2 (see COPYING).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "retro_core_abi.h"

#include "OSystem.hxx"
#include "Settings.hxx"
#include "Props.hxx"
#include "PropsSet.hxx"
#include "Cart.hxx"
#include "Console.hxx"
#include "TIA.hxx"
#include "Control.hxx"
#include "Switches.hxx"
#include "SoundSDL.hxx"
#include "Sound.hxx"
#include "Event.hxx"
#include "MD5.hxx"

extern void (*core_stub_log)(int level, const char *msg);

/* Referenced by TIA.cpp in the trimmed Stella source. */
bool RenderFlag = true;

#define A2600_FB_W 160
#define A2600_FB_H 256
#define A2600_VIS_NTSC 192
#define A2600_VIS_PAL 228
#define A2600_OUT_MAX_W 320
#define A2600_OUT_MAX_H 240
#define A2600_SRC_RATE 31400.0f
#define A2600_SRC_MAX 1024

static const retro_host_api_t *g_host;
static OSystem *g_osystem;
static Settings *g_settings;
static Cartridge *g_cart;
static Console *g_console;
static bool g_inited;
static bool g_audio_enabled;
static bool g_log_initialized;

static uint16_t g_palette565[256];
static uint16_t g_rgb[A2600_OUT_MAX_W * A2600_OUT_MAX_H];
static int16_t g_src[A2600_SRC_MAX * 2];
static int16_t g_out[1400 * 2];
static uint32_t g_src_frames;

static bool g_have_prev;
static float g_resample_t;
static float g_prev_l;
static float g_prev_r;

static retro_core_api_t g_api;

static void host_log_bridge(int level, const char *msg)
{
    if (g_host != NULL && g_host->log != NULL && msg != NULL) {
        int lv = RETRO_LOG_INFO;
        if (level <= 1) lv = RETRO_LOG_ERROR;
        else if (level == 2) lv = RETRO_LOG_WARN;
        else if (level >= 4) lv = RETRO_LOG_DEBUG;
        g_host->log(g_host->ctx, lv, msg);
    }
}

static void build_palette(const uint32_t *palette)
{
    for (int i = 0; i < 256; i++) {
        const uint32_t c = palette[i];
        const uint16_t r = (uint16_t)((c >> 16) & 0xFF);
        const uint16_t g = (uint16_t)((c >> 8) & 0xFF);
        const uint16_t b = (uint16_t)(c & 0xFF);
        g_palette565[i] = (uint16_t)(((r << 8) & 0xF800) |
                                     ((g << 3) & 0x07E0) |
                                     (b >> 3));
    }
}

static void map_input(void)
{
    uint32_t m = g_host->input_read != NULL
                     ? g_host->input_read(g_host->ctx)
                     : 0;
    Event &ev = g_osystem->eventHandler().event();
    ev.set(Event::JoystickZeroUp,    (m & RETRO_INPUT_UP)    ? 1 : 0);
    ev.set(Event::JoystickZeroDown,  (m & RETRO_INPUT_DOWN)  ? 1 : 0);
    ev.set(Event::JoystickZeroLeft,  (m & RETRO_INPUT_LEFT)  ? 1 : 0);
    ev.set(Event::JoystickZeroRight, (m & RETRO_INPUT_RIGHT) ? 1 : 0);
    ev.set(Event::JoystickZeroFire,
           (m & (RETRO_INPUT_A | RETRO_INPUT_B)) ? 1 : 0);
    ev.set(Event::ConsoleSelect, (m & RETRO_INPUT_SELECT) ? 1 : 0);
    ev.set(Event::ConsoleReset,  (m & RETRO_INPUT_START)  ? 1 : 0);
}

static void submit_audio(void)
{
    if (!g_audio_enabled || g_src_frames == 0 || g_host == NULL ||
        g_host->audio_submit == NULL) {
        return;
    }
    SoundSDL *sound = static_cast<SoundSDL *>(&g_osystem->sound());
    memset(g_src, 0, (size_t)g_src_frames * 2 * sizeof(int16_t));
    sound->processFragment(g_src, g_src_frames);

    const float step = A2600_SRC_RATE / (float)RETRO_AUDIO_SAMPLE_RATE;
    size_t out_count = 0;
    const size_t out_cap = sizeof(g_out) / (2 * sizeof(int16_t));

    for (uint32_t i = 0; i < g_src_frames && out_count < out_cap; i++) {
        const float cur_l = (float)g_src[i * 2];
        const float cur_r = (float)g_src[i * 2 + 1];
        if (!g_have_prev) {
            g_prev_l = cur_l;
            g_prev_r = cur_r;
            g_have_prev = true;
        }
        while (g_resample_t < 1.0f && out_count < out_cap) {
            const float a = g_resample_t;
            float l = g_prev_l + (cur_l - g_prev_l) * a;
            float r = g_prev_r + (cur_r - g_prev_r) * a;
            if (l > 32767.0f) l = 32767.0f;
            else if (l < -32768.0f) l = -32768.0f;
            if (r > 32767.0f) r = 32767.0f;
            else if (r < -32768.0f) r = -32768.0f;
            g_out[out_count * 2] = (int16_t)l;
            g_out[out_count * 2 + 1] = (int16_t)r;
            out_count++;
            g_resample_t += step;
        }
        g_resample_t -= 1.0f;
        g_prev_l = cur_l;
        g_prev_r = cur_r;
    }
    if (out_count > 0) {
        g_host->audio_submit(g_host->ctx, g_out, out_count);
    }
}

static void shutdown_core(void)
{
    if (g_console != NULL) {
        delete g_console;
        g_console = NULL;
    }
    if (g_cart != NULL) {
        delete g_cart;
        g_cart = NULL;
    }
    if (g_settings != NULL) {
        delete g_settings;
        g_settings = NULL;
    }
    if (g_osystem != NULL) {
        delete g_osystem;
        g_osystem = NULL;
    }
    g_inited = false;
    g_audio_enabled = false;
    g_have_prev = false;
    g_resample_t = 0.0f;
    g_prev_l = g_prev_r = 0.0f;
    g_src_frames = 0;
}

static bool core_fail(void)
{
    shutdown_core();
    g_host = NULL;
    core_stub_log = NULL;
    return false;
}

static bool core_init(const retro_host_api_t *host)
{
    if (host == NULL || host->rom_data == NULL || host->rom_size < 1) {
        return false;
    }
    g_host = host;
    g_log_initialized = true;
    core_stub_log = host_log_bridge;

    shutdown_core();
    g_inited = false;

    string romMd5 = MD5((const uInt8 *)host->rom_data, (uInt32)host->rom_size);

    g_osystem = new OSystem();
    if (g_osystem == NULL) {
        return core_fail();
    }
    g_settings = new Settings(g_osystem);
    if (g_settings == NULL) {
        return core_fail();
    }

    g_settings->setValue("sound", true);
    g_settings->setValue("volume", static_cast<Int32>(80));
    g_settings->setValue("palette", "standard");
    g_settings->setValue("colorloss", false);
    g_settings->setValue("stats", false);
    g_settings->setValue("romloadcount", false);
    g_settings->setValue("tiadriven", false);
    g_settings->setValue("rominfo", false);
    g_settings->setValue("fastscbios", false);
    g_settings->setValue("joyallow4", false);
    g_settings->setValue("freq", static_cast<Int32>(31400));

    Properties props;
    g_osystem->propSet().getMD5(romMd5, props);
    props.set(Cartridge_MD5, romMd5);
    props.set(Cartridge_Name,
              (host->rom_name != NULL && host->rom_name[0])
                  ? string(host->rom_name)
                  : string("Untitled"));

    string cartType = props.get(Cartridge_Type);
    string cartId;

    g_cart = Cartridge::create((const uInt8 *)host->rom_data,
                               (uInt32)host->rom_size,
                               romMd5, cartType, cartId,
                               *g_osystem, *g_settings);
    if (g_cart == NULL) {
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR,
                      "Stella: unsupported Atari 2600 ROM");
        }
        return core_fail();
    }

    g_console = new Console(g_osystem, g_cart, props);
    if (g_console == NULL) {
        return core_fail();
    }
    g_osystem->myConsole = g_console;

    g_console->initializeVideo();
    g_console->initializeAudio();

    TIA &tia = g_console->tia();
    build_palette(g_console->getPalette(0));

    float fps = g_console->getFramerate();
    if (fps <= 0.0f) {
        fps = 59.92f;
    }
    g_src_frames = (uint32_t)(A2600_SRC_RATE / fps + 0.5f);
    if (g_src_frames < 1) g_src_frames = 1;
    if (g_src_frames > A2600_SRC_MAX) g_src_frames = A2600_SRC_MAX;

    g_api.fps_milli = (uint32_t)(fps * 1000.0f + 0.5f);
    g_audio_enabled = g_settings->getBool("sound");

    g_have_prev = false;
    g_resample_t = 0.0f;
    g_prev_l = g_prev_r = 0.0f;
    g_inited = true;

    if (host->log != NULL) {
        char msg[96];
        std::snprintf(msg, sizeof(msg), "Stella ready %dx%d @ %.2f fps",
                      (int)tia.width(), (int)tia.height(), (double)fps);
        host->log(host->ctx, RETRO_LOG_INFO, msg);
    }
    return true;
}

static void core_deinit(void)
{
    shutdown_core();
    g_host = NULL;
    core_stub_log = NULL;
}

static void core_run_frame(void)
{
    if (!g_inited || g_console == NULL) {
        return;
    }
    map_input();
    g_console->controller(Controller::Left).update();
    g_console->controller(Controller::Right).update();
    g_console->switches().update();

    TIA &tia = g_console->tia();
    tia.update();

    const int w = (int)tia.width();
    int h = (int)tia.height();
    if (h > A2600_FB_H) h = A2600_FB_H;
    const bool pal = h > 220 || g_api.fps_milli <= 55000;
    int visH = pal ? A2600_VIS_PAL : A2600_VIS_NTSC;
    if (visH > h) visH = h;
    const int srcY0 = (h - visH) / 2;
    int outW = (visH * 4) / 3;
    if (outW > A2600_OUT_MAX_W) outW = A2600_OUT_MAX_W;
    if (outW < 1) outW = 1;
    if (visH > A2600_OUT_MAX_H) visH = A2600_OUT_MAX_H;
    const uint8_t *fb = tia.currentFrameBuffer();
    for (int y = 0; y < visH; y++) {
        const uint8_t *s = fb + (size_t)(srcY0 + y) * (size_t)w;
        uint16_t *d = g_rgb + (size_t)y * (size_t)outW;
        for (int x = 0; x < outW; x++) {
            int sx = (x * w) / outW;
            if (sx >= w) sx = w - 1;
            d[x] = g_palette565[s[sx]];
        }
    }
    if (g_host->video_present != NULL) {
        g_host->video_present(g_host->ctx, g_rgb, outW, visH, outW);
    }
    submit_audio();
}

extern "C" const retro_core_api_t *retro_core_entry(void)
{
    g_api.abi_version = RETRO_CORE_ABI_VERSION;
    g_api.struct_size = sizeof(retro_core_api_t);
    g_api.id = "stella";
    g_api.name = "Stella A2600";
    g_api.version = "1.0.0";
    g_api.fps_milli = 59920;
    g_api.init = core_init;
    g_api.deinit = core_deinit;
    g_api.run_frame = core_run_frame;
    return &g_api;
}
