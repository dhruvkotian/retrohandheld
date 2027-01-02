# ESP32-S3 Retro Handheld

A self-contained Game Boy Advance handheld built on an ESP32-S3 (16 MB flash,
8 MB octal PSRAM) running an optimized GBA core on ESP-IDF 5.4.4.

- Prebuilt firmware for two board profiles
- Browser web flasher (ESP Web Tools) and one-command `esptool` script
- Main menu with Game Library, Core Manager, Settings (audio, volume, brightness, and WiFi), and Gallery
- Modular loadable emulator cores: freestanding PIE cores execute from PSRAM through a stable host ABI, with installable `.core.zip` packages from SD or a remote catalog
- Built-in GBA core plus installable Game Boy / Game Boy Color (Peanut-GB), NES (Nofrendo), Sega Master System / Game Gear / SG-1000 (SMS Plus), and Atari 2600 (Stella) cores
- Screenshot capture from the in-game pause menu to `/screenshots/` on SD
- ROM browser with menu/detail screens and launch preview
- Save files, save states, cheats, latched fast-forward, in-game pause menu
- WiFi ROM and core package uploader with on-screen QR code (built-in SoftAP, or station mode on your own 2.4 GHz WiFi)
- No-SD fallback: upload and play a ROM directly from internal flash
- Runtime-selectable I2S audio output (MAX98357A, PCM5102A, ES8311) with volume control
- Backlight PWM brightness control with NVS persistence
- Runtime microSD loss detection, safe unmount/remount, and explicit error reporting
- Configurable board profile (display controller, pins, touch, audio, WiFi) via Kconfig

## Install

### Browser (recommended)

Open the web flasher:

**https://dhruvkotian.dev/retrohandheld/**

Use Chrome or Edge on desktop, connect the board over USB, and pick the profile
matching your display. Web Serial requires HTTPS (or localhost).

The flasher is built from the `docs/` folder and deployed by GitHub Actions
(`.github/workflows/pages.yml`). GitHub Pages redirects the default
`dhruvkotian.github.io/retrohandheld/` URL to the same page on
`dhruvkotian.dev`. To host it under another path, deploy `docs/` and keep the
`firmware/` subfolder next to `index.html`.

### Command line

Prebuilt images are committed under `docs/firmware/<profile>/` and attached to
GitHub Releases:

| Profile | Display | Touch |
|---|---|---|
| `st7735` | 1.8" ST7735 160×128 | none |
| `st7796s` | 4.0" ST7796S 480×320 | XPT2046 |

```bash
# flash bootloader + partition table + app
./scripts/flash.sh st7796s /dev/ttyACM0

# optional: flash the single merged image instead
./scripts/flash.sh st7796s /dev/ttyACM0 --merged
```

The script uses `esptool.py`/`esptool`/`python -m esptool` from your PATH or
Python environment; install with `pip install esptool` if needed. You can also
flash by hand with the offsets in `docs/firmware/<profile>/manifest.json`:

```bash
esptool.py --chip esp32s3 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 retrohandheld.bin
```

## Using the handheld

### ROMs from microSD

Format a card as FAT32 and place ROMs in `/roms/` (`.gba`, `.gb`, `.gbc`,
`.nes`, `.sms`, `.gg`, `.sg`, `.a26`, or `.bin`). GBA ROMs use the built-in
core. Other systems use the matching loadable core, installed from the Core
Manager catalog (for example Peanut-GB for `.gb`/`.gbc`, Nofrendo for `.nes`,
SMS Plus for `.sms`/`.gg`/`.sg`, and Stella for `.a26`/`.bin`). The Peanut-GB
core runs Game Boy Color carts in DMG compatibility mode without CGB
color/speed modes. Saves go to `/saves/` (`<rom>.sav` for GBA,
`<rom>.<core_id>.sav` for external cores), save states to `/states/`,
optional cheat files to `/cheats/*.cht`, and screenshots to
`/screenshots/*.bmp`.

### Core Manager

Core packages are `.core.zip` archives containing `manifest.json`, `core.bin`,
and optional `icon.png` / `LICENSE`. The **Core Manager** item on the main menu
lists built-in cores, installed cores under `/sdcard/cores/<id>/`, and inbox
packages under `/sdcard/cores/inbox/`:

- **Install** an inbox `.core.zip` from the package detail screen
- **Delete / uninstall** installed or inbox packages
- **Sync** with the remote catalog (`registry.json` + `.core.zip` assets) over
  station WiFi; downloads are verified by SHA-256 and size and installed
  atomically. Before the first sync, open **Settings → WiFi** on the device,
  either pick a network from **Scan** or enter its SSID/password with
  **Manual**, and save it. You can also set it in the portal's **Station
  WiFi** card. Then return to **Core Manager → Sync**
- Toggle the optional on-screen touch gamepad per installed core

The portal at <http://192.168.4.1/> also exposes core package management:
upload `.core.zip` files to install immediately, list/delete cores, and trigger
a catalog update check. The **Station WiFi** card saves SSID/password to NVS
(`netcfg/ssid`, `netcfg/pass`) so you do not need to rebuild firmware for a new
network; leaving the SSID blank clears the saved network. The published catalog
contains the Peanut-GB (Game Boy / Game Boy Color), Nofrendo (NES), SMS Plus
(Sega Master System / Game Gear / SG-1000), and Stella (Atari 2600) packages
(plus the built-in GBA core); the prebuilt packages are staged under
`docs/cores/` and served alongside the web installer.

### WiFi uploader

The device runs an HTTP upload portal:

- On demand by pressing **L** in **Game Library** (or on the SD mount-error screen)
- A separate **Core Manager** sync connects in station mode to fetch the core catalog

**SoftAP mode (prebuilt firmware):** join the WiFi network `ESP32-GBA`
(password `retrohandheld`) and open <http://192.168.4.1/>.

**Station mode:** open the portal over `ESP32-GBA`, use the **Station WiFi**
card to save your 2.4 GHz SSID/password on the device, then exit the portal.
Core Manager → Sync joins that network directly. You can also set build-time
defaults under `menuconfig → Retro Handheld board configuration` (or in
`sdkconfig`); runtime NVS credentials take precedence. If association fails the
device falls back to `ESP32-GBA`. ESP32-S3 supports 2.4 GHz only, so use the
2.4 GHz SSID even if your laptop is on 5 GHz.

Uploads go to `/roms/` on the SD card when mounted, otherwise they stream
directly into the internal flash ROM partition (one ROM at a time; uploading
a new one replaces the previous flash ROM). If a card is inserted after boot,
the uploader tries once more to mount it before falling back to internal
flash. The portal screen shows the upload URL as a scannable QR code (plus
the plain URL), storage status, upload progress, and supports listing and
deleting uploaded files.

### Controls

All buttons are active-low to GND.

| Button | Main menu / lists | Settings | Game Library / Gallery | In game | In-game menu |
|---|---|---|---|---|---|
| Up / Down | Select item / row | Select Audio, Volume, Brightness, or WiFi | Select ROM / screenshot | D-pad | Select item |
| Left / Right | — | Adjust value (−/+5%) | — | D-pad | Change slot / FF / volume |
| A / Start | Open / view / confirm | Toggle audio / open WiFi setup | Open detail / view image | A / Start | Activate item / volume +5% |
| B | Back / Home | Back to main menu | Back to main menu | B / Select | Resume |
| Select | — | — | Rescan SD / gallery | — | Resume |
| L | — | — | Open WiFi portal (library) | — | — |
| R | — | — | — | — | — |

- **Main menu:** Game Library, Core Manager, Settings (Audio, Volume, Brightness, and WiFi), and Gallery.
- **Settings:** **Audio** toggles audio output ON/OFF and persists in NVS
  (`espgba/audio_on`); it is OFF by default. **Volume** (0–100%) is only
  adjustable while Audio is ON and persists in NVS (`espgba/vol`).
  **Brightness** (10–100%) adjusts in 5% steps and persists in NVS
  (`espgba/bright`); brightness drives the LCD backlight with PWM when the pin
  supports it. The **WiFi** row opens
  on-device setup: **Scan** lists nearby 2.4 GHz networks; **Manual** opens a
  touch/button keyboard for SSID and password; **Forget** clears the saved
  network. Credentials are tested before being saved to NVS
  (`netcfg/ssid`, `netcfg/pass`).
- **Gallery:** lists BMP screenshots saved in `/screenshots/` on the microSD
  card (newest first), with preview and Prev/Next browsing.
- **L + R** opens the in-game menu (pauses emulation).
- **L + R + Start** flushes the save and restarts to the menu.
- In-game menu items: save state, load state, screenshot, cheats,
  fast-forward, volume, resume, save & exit. Selecting **Screenshot** saves
  the current gameplay frame as `/screenshots/shot_NNNN.bmp`.
  Fast-forward is latched ON/OFF and persists in NVS. Volume is 0-100% in 5%
  steps (default 80%) and also persists in NVS. Volume keys are ignored while
  audio is OFF; enable it in Settings first.
- Touch (4.0" profile) is supported for all menu, Core Manager, settings,
  gallery, detail, and portal screens; physical buttons remain the primary
  gameplay controls. External cores also support an optional touch gamepad
  (toggle per core in Core Manager).

### Audio

Prebuilt images include the **MAX98357A** I2S output driver, but runtime
audio is **OFF by default**: enable it in **Settings → Audio**, then adjust
**Settings → Volume**. No I2S output is started until audio is enabled and a
game is launched. Rebuild with `idf.py menuconfig → Retro Handheld board
configuration → Audio Output` and select **PCM5102A** (such as
0cm5102/GY-PCM5102 modules), **ES8311**, or **None** if you use different
hardware. The firmware drives standard 16-bit stereo I2S at 47.782 kHz
(800 samples per GBA frame) with software volume control; pin defaults and
module wiring are in [WIRING.md](WIRING.md).

Direct Bluetooth audio output is not supported by the ESP32-S3: it has
Bluetooth LE 5.0 only, with no Classic Bluetooth/A2DP and no LE Audio. See
[WIRING.md](WIRING.md) for an external Bluetooth transmitter note.

## Hardware and wiring

See [WIRING.md](WIRING.md) for both display profiles, microSD, buttons, and
touch wiring, plus pin defaults and remapping notes.

- **MCU:** ESP32-S3 N16R8 module (16 MB flash, 8 MB octal PSRAM), 240 MHz
- **1.8" profile:** ST7735 160×128 SPI TFT, 40 MHz SPI, no touch
- **4.0" profile:** ST7796S 480×320 SPI TFT (`VCC`, `GND`, `CS`, `RESET`, `RS`,
  `SDA/MOSI`, `SCL`, `BL_EN`, `SDO/MISO`), XPT2046 touch
  (`T_DCLK`, `T_CS`, `T_DIN`, `T_DOUT`, optional `PENIRQ`)
- **Storage:** microSD breakout on the shared SPI bus (optional)
- **Audio:** optional I2S output — MAX98357A amplifier, PCM5102A DAC, or ES8311
  codec with I2C control (disabled by default; see [WIRING.md](WIRING.md))

> **Performance note:** a 480×320 RGB565 frame is 300 KB. Over a single SPI
> link at 40 MHz the theoretical ceiling is ~16 fps (about 20–30 fps at
> 80 MHz before overhead), so the 4.0" profile is best suited to lighter games
> or partial-update work, not full-speed 60 fps. The animated menus redraw
> and flush only the wave band, and the PSRAM framebuffer is streamed through
> an internal DMA bounce buffer. The 160×128 profile uses a direct
> scanline path and reaches ~60 fps.

### Failure handling and recovery

- **SD card fails to mount:** boot retries the card several times, then continues
  to the main menu. Game Library still shows any flash-packed ROM; the SD error
  screen reports the error code and wiring hints. Insert/reseat the card and
  press `A`/Start (or touch **RETRY**) to mount again without rebooting.
- **SD card disappears after boot:** while idle, the firmware probes a mounted
  card about once per second. If it stops responding, the filesystem is safely
  unmounted, SD-only entries are cleared from the library and gallery, and the
  SD error screen (or Gallery's **SD CARD NOT MOUNTED** view) is shown. Reinsert
  the card and retry/rescan; flash-packed ROMs remain available.
- **Saves, screenshots, and uploads:** failures are reported on screen and in the
  serial log instead of leaving a stale mount or partial file. If the card is
  lost during a game, battery-save retries stop cleanly and the state is saved
  again after relaunching with a working card.
- **Display jitter/random pixels:** all shared-SPI users take the same bus lock,
  pending asynchronous DMA is completed before any synchronous transfer or SD
  access, and PSRAM framebuffers are always streamed through the internal DMA
  bounce buffer. Transfer errors are logged without aborting the firmware.

See the troubleshooting section in [WIRING.md](WIRING.md) for serial-log
messages and hardware checks.

## Build from source

Requirements: ESP-IDF **v5.4.4** (not Arduino).

```bash
. /path/to/esp-idf-v5.4.4/export.sh
cd retrohandheld

# Option A: build a profile from clean defaults
idf.py -B build_4in \
  -D SDKCONFIG=$(pwd)/build_4in/sdkconfig \
  -D SDKCONFIG_DEFAULTS="$(pwd)/sdkconfig.defaults;$(pwd)/sdkconfig.st7796s" \
  build
idf.py -B build_4in -p /dev/ttyACM0 flash

# Option B: interactive configuration (change display, pins, touch, WiFi)
idf.py menuconfig   # → Retro Handheld board configuration
idf.py build flash
```

Board configuration lives in `main/Kconfig.projbuild` and `main/board_pins.h`:
display controller (ST7735/ST7796S), SPI pins and clock, LCD CS/DC/RST/
backlight/rotation/BGR/invert, SD CS, all ten button pins, touch pins and
calibration flags, audio output device and I2S/I2C/PA pins, and SoftAP/STA
WiFi credentials. Prebuilt images contain no WiFi credentials and include the
MAX98357A driver with runtime audio OFF by default; enable it in
**Settings → Audio**. Station WiFi can be configured at runtime through the
device or portal.

### Regenerate release firmware

```bash
. /path/to/esp-idf-v5.4.4/export.sh
./scripts/build_cores.sh
./scripts/build_release.sh
```

`build_cores.sh` compiles the freestanding cores under `core_sdk/cores/*`
against `core_sdk/core.ld`, packages `docs/cores/<id>.core.zip`, and rewrites
`docs/cores/registry.json` with SHA-256 and size metadata. `build_release.sh`
builds both profiles from clean `sdkconfig.defaults` + `sdkconfig.<profile>`
into `build_release/`, stages binaries, manifests, and SHA-256 checksums in
`docs/firmware/`, and can be committed directly for GitHub Pages. Bump
`version.txt` before a release.

## Repository layout

```
main/                  firmware sources (emulator glue, display, touch, portal,
                       SD, flash ROM packer, save states, cheats, core
                       package manager and PSRAM core runtime)
components/gba/        optimized GBA emulator core
core_sdk/              portable core ABI header, linker script, stubs, and
                       external cores (Peanut-GB, Nofrendo, SMS Plus, Stella)
scripts/build_cores.sh     build core packages + registry.json
scripts/build_release.sh   build both profiles + stage web flasher assets
scripts/flash.sh           esptool wrapper for prebuilt binaries
sdkconfig.defaults     base ESP-IDF config (no personal credentials)
sdkconfig.st7735       ................ board profile
sdkconfig.st7796s      ................ board profile
docs/                  GitHub Pages web flasher, firmware assets,
                       core packages and catalog (docs/cores/)
```

Local `sdkconfig`, build directories, and internal working notes are ignored by
Git.

## Flashing notes

- Keep WiFi TX power capped at 10 dBm on weak USB supplies; full-power RF
  association bursts can trigger brownout resets on some boards.
- The prebuilt images target 16 MB QIO flash and 8 MB octal PSRAM modules.
- If flashing fails, hold **BOOT**, tap **RESET**, release **BOOT**, then retry.

## Roadmap

- Additional display controllers behind the same display API: ST7789,
  ILI9341, ILI9488, GC9A01.
- Faster 480×320 presentation with partial-region updates and optional
  higher SPI clocks.
- On-device touch calibration UI.
- Multi-ROM flash browser and OTA firmware updates.

Today, display controller selection, SPI clock, rotation, color order, and
all display/SD/button/touch GPIOs are configurable in
`main/Kconfig.projbuild`; the driver implementation lives in
`main/st7735.c`.

## Credits and license

This project is licensed under the **GNU General Public License v3.0
(GPL-3.0)**; see [`LICENSE`](LICENSE).

The GBA emulation core is derived from VisualBoyAdvance-M and is distributed
under GPL-2.0-or-later / GPL-2.1-or-later terms, which are compatible with
distribution of the combined work under GPL-3.0. No commercial ROMs are
included; only use ROM dumps you legally own.

The external Game Boy core is based on Peanut-GB by Michael Steil / Adrian
Brown, distributed under the MIT license (see
`core_sdk/cores/peanut_gb/LICENSE`). The NES core is based on Nofrendo, the
Sega core on SMS Plus, and the Atari 2600 core on Stella; each is distributed
under GPL-2.0 terms with its license included in the corresponding package
(`core_sdk/cores/nofrendo/COPYING`, `smsplus/COPYING`, `stella/LICENSE`).

The web flasher's ghost-creature pixel sprites are original fan art inspired
by ghost-type Pokémon. Pokémon © Nintendo / Creatures Inc. / GAME FREAK inc.
This project is not affiliated with them.
