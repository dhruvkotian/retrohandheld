# Wiring

ESP32-S3 N16R8 development module (16 MB flash, 8 MB octal PSRAM).

Two display profiles are supported. Both share the same SPI2 bus, microSD
wiring, button layout, and optional audio output; they differ only in the LCD
controller/panel and the optional touch panel.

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
relative to the display). Touch is used for the on-screen bottom buttons on
the main menu, library, settings, gallery, detail, SD-error, and portal
screens (for example `UP/DN/A/B/SC/L` on the library, `−/+` in settings, and
`PREV/BACK/NEXT` in gallery preview), and for tapping menu cards, rows, and
gallery items directly; PENIRQ is not required. GPIO39–42 are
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

## Audio output (optional)

Prebuilt images include the **MAX98357A** I2S driver but start with runtime
audio **OFF**; enable it in **Main menu → Settings → Audio**, then adjust
**Settings → Volume**. No I2S pins are driven until audio is enabled and a
game starts. Select another device in
`idf.py menuconfig` → **Retro Handheld Board Configuration** → **Audio Output**:
MAX98357A, PCM5102A, ES8311, or None. MAX98357A and PCM5102A use only I2S;
ES8311 also needs an I2C control bus. The firmware outputs standard Philips
I2S, 16-bit stereo at 47,782 Hz (800 stereo samples per GBA frame, matching
the GBA refresh rate) and controls volume in software.

Common I2S pins (defaults, all remappable):

| Signal | ESP32-S3 GPIO | Connect to DAC/amp |
|---|---|---|
| BCLK / SCK | GPIO1 | BCLK / BCK |
| WS / LRC | GPIO2 | LRC / WS / LRCK |
| DOUT | GPIO3 | DIN / SDIN |
| MCLK | Not used (`-1`) | Optional; set `CONFIG_BOARD_AUDIO_I2S_MCLK` to a free GPIO |
| GND | GND | Common ground with the ESP32-S3 |

Avoid GPIO33–37 (octal PSRAM), GPIO39–42 (touch/JTAG), and pins already used
by the display, SD, buttons, or USB-UART. GPIO3 is used as the default DOUT
because many ESP32-S3 development boards drive an onboard RGB LED from
GPIO48. GPIO3 is a strapping pin; the firmware logs a harmless warning, and
you can remap `CONFIG_BOARD_AUDIO_I2S_DOUT` to any free GPIO if needed.

### MAX98357A (I2S class-D amplifier)

| MAX98357A pin | ESP32-S3 / connection |
|---|---|
| VIN | 5 V (check module; decouple close to the module) |
| GND | GND |
| BCLK | GPIO1 |
| LRC | GPIO2 |
| DIN | GPIO3 |
| GAIN | Module strap for desired gain |
| SD_MODE | Module strap; selects left/right/mixed mono (see module notes) |
| OUT+ / OUT- | 4–8 Ω speaker (do not connect either side to GND) |

No MCLK is needed; leave `CONFIG_BOARD_AUDIO_I2S_MCLK=-1`. The MAX98357A is a
class-D amplifier: use a clean, well-decoupled 5 V supply and keep the
ground return short and close to the ESP32-S3 and display. Long shared ground
leads or a noisy supply can couple switching noise into the speaker and
cause display glitches; if that happens, disconnect the amp and fix the
power/ground wiring before enabling audio in Settings or rebuilding.

### PCM5102A (I2S DAC, 0cm5102 / GY-PCM5102 modules)

| PCM5102A pin | ESP32-S3 / connection |
|---|---|
| VIN / VCC | 3.3 V |
| GND | GND |
| BCK | GPIO1 |
| LRCK | GPIO2 |
| DIN | GPIO3 |
| SCK | GND for internal PLL (or wire to MCLK GPIO and set config) |
| FMT | GND (I2S format) |
| FLT | GND (normal filter latency) |
| DEMP | GND (de-emphasis off) |
| XSMT | 3.3 V (unmute; some modules pull this up onboard) |
| LOUT / ROUT | Line-level output → amplifier or powered speaker |

No MCLK is needed with SCK grounded; leave `CONFIG_BOARD_AUDIO_I2S_MCLK=-1`.
PCM5102A outputs line level and cannot drive a speaker directly.

### ES8311 (I2S codec with I2C control)

| ES8311 pin | ESP32-S3 / connection |
|---|---|
| VDD / DVDD | 3.3 V (follow the module regulator) |
| GND | GND |
| BCLK / SCLK | GPIO1 |
| LRCK / WS | GPIO2 |
| DIN / DSDIN | GPIO3 |
| MCLK | Optional; leave unconnected or wire to a configured MCLK GPIO |
| SDA | GPIO19 (`CONFIG_BOARD_AUDIO_ES8311_SDA`) |
| SCL | GPIO20 (`CONFIG_BOARD_AUDIO_ES8311_SCL`) |
| AD0 / address | GND for 7-bit address `0x18` (`CONFIG_BOARD_AUDIO_ES8311_ADDR`) |
| PA_EN (if module has an amp) | Optional active-high GPIO (`CONFIG_BOARD_AUDIO_ES8311_PA`) |
| OUTP / OUTN / HP | Analog output → amplifier or headphones |

The firmware configures the ES8311 over I2C as a DAC-only slave. With no MCLK
pin configured, the codec derives its clock from BCLK (32×fs BCLK for 16-bit
stereo I2S), so only BCLK/LRC/DIN plus I2C are required. GPIO19/20 are the
ESP32-S3 native USB pins; they are free when using the board's USB-UART port,
but remap SDA/SCL if you use native USB. If the codec does not respond on I2C,
boot continues with silent audio and an error in the log.

### Audio toggle and volume control

Audio is OFF by default and can be enabled or disabled at runtime from
**Main menu → Settings → Audio** (Left/Right sets OFF/ON, A/Start toggles, or
tap the row). The choice is persisted in NVS (`espgba/audio_on`). While audio
is OFF, the Volume row is disabled and in-game volume keys are ignored.

When audio is ON, volume is 0–100% (default 80%) and is persisted in NVS
(`espgba/vol`). Adjust it in **Main menu → Settings → Volume** (Left/Right, or
the on-screen −/+ buttons) or in the in-game pause menu in 5% steps. The
setting is applied in software on the I2S stream.

Brightness is 10–100% (default 100%) and is persisted in NVS
(`espgba/bright`). Adjust it in **Main menu → Settings → Brightness**. On
boards with a backlight GPIO the driver uses LEDC PWM and preserves the
configured active-high/active-low polarity; without PWM support it falls
back to on/off switching.

### Bluetooth audio

Direct Bluetooth audio output is not possible on the ESP32-S3: it has
Bluetooth LE 5.0 only, with no Classic Bluetooth/A2DP (used by standard
Bluetooth headphones and speakers) and no LE Audio (which needs Bluetooth 5.2
isochronous channels and an LC3/LE Audio stack, not provided for ESP32-S3 in
ESP-IDF 5.4.4). For wireless audio, feed a PCM5102A line output into an
external Bluetooth transmitter module, or use a classic ESP32 board for A2DP.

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

- Main menu: Up/Down selects Game Library, Settings, or Gallery; A/Start
  opens the selection.
- Game Library: Up/Down selects a ROM, A or Start opens the detail screen,
  B returns to the main menu, Select rescans the SD card, and L opens the
  WiFi upload portal.
- Detail: A or Start launches the game, B returns to the library.
- Settings: Up/Down selects Audio, Volume, Brightness, or WiFi. On Audio,
  Left/Right sets OFF/ON and A/Start toggles it; Volume and Brightness adjust
  by 5% with Left/Right (Volume only while Audio is ON). B returns to the main
  menu. Values are stored in NVS and restored on boot.
- Gallery: Up/Down selects a screenshot, A/Start opens the preview,
  Left/Right browses previews, B returns, and Select rescans `/screenshots/`
  (remounting the SD card if it was lost). Screenshots are saved as
  `/screenshots/shot_NNNN.bmp`.
- In game:
  - `L + R`: opens the in-game menu (pauses emulation).
  - `L + R + Start`: flushes the save and restarts to the menu.
- In-game menu:
  - `Up/Down` selects an item, `Left/Right` changes the save-state slot
    (1-5), toggles fast-forward, or adjusts volume by 5% on the Volume item.
  - `A/Start` activates the selected item (Save state, Load state,
    Screenshot, Cheats, Fast-forward ON/OFF, Volume +5%, Resume, Save & Exit).
  - Screenshot saves the current gameplay frame (not the menu overlay) to
    the microSD card as `/screenshots/shot_NNNN.bmp`.
  - Cheats submenu: `Up/Down` selects a loaded cheat, `A/Start` toggles it
    live, `B/Select` returns to the game menu.
  - `B/Select` resumes the game.
  - Fast-forward is a latched ON/OFF mode (skips real-time pacing and
    renders every fourth emulated frame); its state is stored in NVS and
    survives reboots. An `FF` badge is shown on the game image when active.
  - Volume (0-100%, 5% steps) is stored in NVS and restored on boot.
- SD mount error screen: A or Start retries mounting the card (also shown
  automatically if a mounted card stops responding at runtime), L opens the
  WiFi portal, B returns to the main menu.
- WiFi portal screen: B/Select leaves the portal and returns to the previous
  screen; A/Start rescans storage.

## Troubleshooting and failure modes

### microSD mount failure or removal

The card is optional. On boot the firmware retries mounting up to eight times
with progressive delays, then continues to the main menu even if the mount
fails. `Game Library` still lists a ROM already packed into flash. The SD error
screen shows the ESP-IDF error code and the CS/MISO pin numbers.

- **Boot log:** a healthy card prints `sd_card: mounted on attempt N`; failed
  attempts print `sd_card: mount attempt N/8 failed: ...` and a final
  `sd_card: mount failed after 8 attempts`. `ESP_ERR_INVALID_RESPONSE (0x108)`
  usually means a bad contact, missing 10 kOhm pull-up, swapped MISO/MOSI, or a
  brownout on the 3.3 V rail. Reseat the card, shorten wires, verify common GND
  and `CS=GPIO14` / `MISO=GPIO13`.
- **Retry without reboot:** press `A`/Start (touch **RETRY**) on the SD error
  screen, or `Select`/touch **SCAN** in Game Library or Gallery. The firmware
  unmounts any stale FAT/VFS registration before remounting, so retrying after a
  failed attempt or card swap is safe. The WiFi portal also attempts one mount
  before an upload if no card was present at boot.
- **Card removed or failed after boot:** while the main UI is idle, a mounted
  card is checked with a lightweight status command about once per second. If
  it stops responding, the firmware logs
  `sd_card: SD status probe failed ... card lost` and
  `retro: SD card lost at runtime`, unmounts the filesystem safely, clears
  SD-only library/gallery entries, and switches Library/Detail to the SD error
  screen (Gallery returns to its not-mounted view). Reinsert the card and
  press Retry/SCAN to remount; no reboot is required. Flash-packed ROMs remain
  playable.
- **Transient I/O errors:** a failed save, screenshot, upload, or directory read
  probes the card first. If the card still answers, the mount is kept and the
  error is handled as a normal file error (for example a full card or missing
  file). Logs say `... failed; card still responds, keeping mount`. If the probe
  fails, the card is unmounted so the UI reports it as missing.
- **While playing:** if the card disappears during a game, battery-save retries
  stop after the probe fails and save-state/screenshot actions show an error.
  After exiting/restarting, the main menu detects the missing card and offers
  Retry.

### Display jitter, random pixels, or blank panel

- **Blank or dark panel:** the backlight is enabled after panel reset and uses
  PWM with the configured active-high/active-low polarity. If PWM setup fails,
  the log shows `display: backlight PWM init failed; using on/off GPIO` and the
  backlight still switches on/off at full brightness. Check `BL_EN` (GPIO38 on
  the 4.0" profile), panel power, and the reset/CS/DC pins. A loose backlight
  wire can look like a firmware fault.
- **Shared SPI integrity:** the display and microSD share SPI2. The firmware
  completes any pending asynchronous display DMA before a synchronous display
  update or any SD/save operation, and the 480x320 PSRAM framebuffer is copied
  in bounded chunks through an internal DMA bounce buffer. If you still see
  jitter or stray pixels, keep SCK/MOSI/MISO/CS wires short, fit the SD pull-ups,
  and confirm no other device drives the bus. Try a lower
  `CONFIG_BOARD_LCD_SPI_HZ` if the wires are long.
- **SPI transfer errors:** runtime transfers no longer abort on error. A failed
  transaction logs one of `display: SPI short tx failed`,
  `display: SPI DMA tx failed`, `display: SPI async queue failed`, or
  `display: async SPI wait failed`, then recovers at the next redraw. Repeated
  messages point to wiring/power or an SPI clock too high for the panel.
- **Partial menu updates:** animated menus redraw and flush only the wave band,
  with clipping inside the bank. If only the wave area updates, that is expected;
  any full-screen transition flushes the complete panel.

### Console errors and logs

Open the serial monitor at 115200 baud (or capture `/dev/ttyACM0`) to inspect
boot. Healthy markers include:

```
App version: 1.3.0
display: ST7796S initialised: ... (or ST7735 initialised)
sd_card: mounted on attempt 1
sd_card: /sdcard/roms: N .gba file(s) ...
```

Common messages:

- `sd_card: mount attempt ... failed` / `mount failed after 8 attempts` —
  hardware/contact issue; see above.
- `sd_card: unmount failed` — fallback unregisters the VFS path and continues.
- `... failed; card still responds, keeping mount` — file-level error on a
  healthy card; the operation returns a UI error.
- `SD status probe failed ... card lost` — runtime card loss; safe unmount.
- `display: SPI ... failed` — bus transfer error; check wiring/clock.
- `gba: ...` or `systemMessage` — emulator-core diagnostics; a bad cart image
  is invalidated and the device restarts cleanly.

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

For custom wiring, audio hardware, or WiFi credentials, run `idf.py menuconfig`
and edit the board configuration. Do not commit a personal `sdkconfig`.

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
