# Wiring

ESP32-S3 N16R8 development module (16 MB flash, 8 MB octal PSRAM).

Two display profiles are supported. Both share the same SPI2 bus, microSD
wiring, and button layout; they differ only in the LCD controller/panel and
the optional touch panel.

- **`st7735`** — 1.8" ST7735 160×128 TFT, no touch (default profile)
- **`st7796s`** — 4.0" ST7796S 480×320 TFT + XPT2046 touch

Every pin below is configurable in `idf.py menuconfig` under
**Retro Handheld Board Configuration**; the values shown are the defaults.

## Shared SPI bus (SPI2)

The display and the microSD breakout share one SPI bus.

| Signal | ESP32-S3 GPIO |
|---|---|
| SCK  | GPIO12 |
| MOSI | GPIO11 |
| MISO | GPIO13 |

The SPI clock is 40 MHz by default (configurable from 1 to 80 MHz via
`CONFIG_BOARD_LCD_SPI_HZ`). The TFT and SD card must use separate CS lines.

## 1.8" ST7735 TFT (profile `st7735`, 160×128)

| TFT pin | ESP32-S3 |
|---|---|
| VCC / VDD | 3.3 V |
| GND | GND |
| SCK / SCL | GPIO12 |
| MOSI / SDA | GPIO11 |
| CS | GPIO10 |
| DC / A0 (RS) | GPIO9 |
| RST / RESET | GPIO8 |
| LED / BL | 3.3 V (or through the module's backlight circuit) |
| MISO / SDO | Not connected |

Profile defaults: rotation `1`, BGR enabled, color inversion disabled,
backlight GPIO `-1` (tied to 3.3 V), touch disabled.

## 4.0" ST7796S TFT (profile `st7796s`, 480×320 + touch)

| 4.0" module pin | ESP32-S3 | Notes |
|---|---|---|
| VCC | 3.3 V | Check your module; some accept 3.3–5 V |
| GND | GND | Common ground with the ESP32-S3 |
| CS | GPIO10 | LCD chip select |
| RESET | GPIO8 | LCD hardware reset |
| RS / DC | GPIO9 | Register/data select |
| SDA / MOSI | GPIO11 | Shared SPI MOSI |
| SCL / SCK | GPIO12 | Shared SPI SCK |
| BL_EN | GPIO38 | Backlight enable; set `CONFIG_BOARD_LCD_BL=-1` if tied to 3.3 V |
| SDO / MISO | GPIO13 (optional) | Panel SPI output; driver is write-only, so it may be left unconnected. If connected, it shares GPIO13 with SD MISO; separate CS lines avoid bus conflicts. |

`SDO/MISO` on the 4.0" module is the panel's SPI MISO output, not an SD card
signal. The display driver never reads from the panel, so leaving it
unconnected is the safest option.

Profile defaults: rotation `1` (landscape 480×320), BGR enabled, inversion
enabled, 40 MHz SPI, logical UI 240×160 scaled 2×, GBA image 240×160 scaled
2× nearest-neighbour into a PSRAM framebuffer.

If the panel shows inverted/shifted colors or the image is mirrored/offset,
adjust `CONFIG_BOARD_LCD_BGR`, `CONFIG_BOARD_LCD_INVERT`, and
`CONFIG_BOARD_LCD_ROTATION` in menuconfig.

### Touch panel (XPT2046 resistive, profile `st7796s`)

The touch controller is bit-banged on its own GPIOs and does not use the
shared SPI bus. Physical buttons remain the primary gameplay input; touch is
used for menu/detail navigation.

| Touch pin | ESP32-S3 |
|---|---|
| T_DCLK | GPIO39 |
| T_CS | GPIO40 |
| T_DIN | GPIO41 |
| T_DOUT | GPIO42 |
| PENIRQ | Optional, default `-1` (polling) — any free GPIO |

Calibration options: `CONFIG_BOARD_TOUCH_SWAP_XY`,
`CONFIG_BOARD_TOUCH_INVERT_X`, `CONFIG_BOARD_TOUCH_INVERT_Y`. The `st7796s`
profile enables all three for the tested 4.0" module (panel rotated/mirrored
relative to the display). Touch is used for the on-screen bottom buttons
(`UP/DOWN/OPEN/RESCAN/WIFI`, `PLAY/BACK`, `RETRY/WIFI`, `EXIT/RESCAN`) and
for tapping ROM rows directly; PENIRQ is not required. GPIO39–42 are
JTAG pins; they are fine for touch as long as an external JTAG probe is not
attached. Avoid reusing pins already assigned to buttons, SD CS, or LCD
control.

## microSD breakout

| SD pin | ESP32-S3 |
|---|---|
| VCC | 3.3 V |
| GND | GND |
| SCK / CLK | GPIO12 |
| MOSI / DI | GPIO11 |
| MISO / DO | GPIO13 |
| CS | GPIO14 |

Notes:
- Use short wires and fit 10 kOhm pull-ups to 3.3 V on SD CS and SD MISO.
- The card is optional: without a working SD card the firmware still boots,
  can play a ROM uploaded into internal flash, and starts the WiFi uploader
  automatically when no flash ROM is present.
- Firmware probes at 400 kHz, switches to 10 MHz after initialisation, and
  retries the mount up to 8 times with progressive backoff. Mount and VFS
  accesses hold the shared SPI2 lock so they never overlap a display flush.

## Buttons

All ten buttons are active-low: wire one side to the GPIO and the other side
to GND. Internal pull-ups are enabled, so no external resistors are needed.

| Button | GPIO |
|---|---|
| Up | GPIO4 |
| Down | GPIO5 |
| Left | GPIO6 |
| Right | GPIO7 |
| A | GPIO15 |
| B | GPIO16 |
| Select | GPIO17 |
| Start | GPIO18 |
| L | GPIO21 |
| R | GPIO47 |

## Controls

- Menu: Up/Down selects a ROM, A or Start opens the detail screen,
  Select or B rescans the SD card. L opens the WiFi upload portal.
- Detail: A or Start launches the game, B returns to the menu.
- In game:
  - `L + R`: opens the in-game menu (pauses emulation).
  - `L + R + Start`: flushes the save and restarts to the menu.
- In-game menu:
  - `Up/Down` selects an item, `Left/Right` changes the save-state slot
    (1-5) or toggles fast-forward on the Fast-forward item.
  - `A/Start` activates the selected item (Save state, Load state, Cheats,
    Fast-forward ON/OFF, Resume, Save & Exit).
  - Cheats submenu: `Up/Down` selects a loaded cheat, `A/Start` toggles it
    live, `B/Select` returns to the game menu.
  - `B/Select` resumes the game.
  - Fast-forward is a latched ON/OFF mode (skips real-time pacing and
    renders every fourth emulated frame); its state is stored in NVS and
    survives reboots. An `FF` badge is shown on the game image when active.
- SD mount error screen: A or Start retries mounting the card.
- WiFi portal screen: L or Start leaves the portal and returns to the menu.

## Building for a profile

```bash
. /path/to/esp-idf-v5.4.4/export.sh

# ST7735 160x128
idf.py -B build_18in \
  -D SDKCONFIG=$(pwd)/build_18in/sdkconfig \
  -D SDKCONFIG_DEFAULTS="$(pwd)/sdkconfig.defaults;$(pwd)/sdkconfig.st7735" \
  build flash

# ST7796S 480x320 + touch
idf.py -B build_4in \
  -D SDKCONFIG=$(pwd)/build_4in/sdkconfig \
  -D SDKCONFIG_DEFAULTS="$(pwd)/sdkconfig.defaults;$(pwd)/sdkconfig.st7796s" \
  build flash
```

For custom wiring or WiFi credentials, run `idf.py menuconfig` and edit the
board configuration. Do not commit a personal `sdkconfig`.

## Filesystem layout

- `/sdcard/roms/*.gba` — Game Boy Advance ROMs
- `/sdcard/saves/*.sav` — emulator save files
- `/sdcard/states/<rom>.slot1` ... `.slot5` — save-state slots (full core
  snapshots with header, CRC32 and ROM-header validation)
- `/sdcard/cheats/<rom>.cht` — optional cheat definitions. Example:

```
# comments start with '#'
[GSAv1] Rare Candy x999
<16 hex digits>
[CBA] Max Money
820257BC 03E7
[RAW] HP
020257BC:E703
```

  Supported tags: `GSAv1`/`GameShark` (v1/v2), `GSAv3`/`AR` (v3),
  `CBA`/`CodeBreaker` (8 hex address + 4 hex value), and `RAW`/`VBA`
  (`8-hex-address:4-or-8-hex-value`). Additional code lines directly
  below a header belong to that named cheat; all cheats load enabled and
  can be toggled from the in-game menu.

## WiFi uploader

- Prebuilt firmware starts a SoftAP named `ESP32-GBA` (password
  `retrohandheld`) at <http://192.168.4.1/> when the portal is opened.
- The portal screen renders a QR code for the current upload URL alongside
  the plain URL, so a phone can open the uploader without typing the IP.
- To join an existing 2.4 GHz network instead, set
  `CONFIG_BOARD_WIFI_STA_SSID` / `CONFIG_BOARD_WIFI_STA_PASS` in menuconfig
  before building. The portal prefers station mode and falls back to the
  SoftAP if association times out.
- WiFi transmit power is capped at 10 dBm to avoid brownout resets on weak
  USB power supplies. Use a stable 5 V supply, especially with the 4.0"
  backlight and WiFi active.
