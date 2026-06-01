# esp32-ore-display

A standalone ORE mining stats display for the **LilyGo T-Display-S3** (also sold as the *NerdMiner V2* hardware). Polls public APIs and surfaces miner stats, portfolio value, ORE price, and the current motherlode pool on a 1.9" ST7789 screen — no host PC required.

> 🚀 **New here? Start with the [step-by-step setup guide → SETUP.md](SETUP.md#1-what-you-need)** — a zero-experience walkthrough for flashing the firmware (Arduino IDE, libraries, screen config, first boot).

![Miner stats screen](screenshots/01_stats@4x.png)

## Features

- **First-boot Wi-Fi setup** via captive portal — connect your phone to the device's AP, fill in your SSID / password / wallet, hit save.
- **Six pages** cycled with the buttons:
  - **STATS** — rounds played, rounds won, ORE earned, net cost (SOL/ORE).
  - **PORTFOLIO** — USD value, 24 h price-driven $ delta, 24 h ORE-earned delta.
  - **PRICE** — ORE/USD, 24 h change, ORE/SOL ratio.
  - **ML POOL** — current motherlode pool size and its USD value.
  - **MOTHERLODE** — your most recent motherlode win.
  - **TOP MINER** — your most recent top-miner win.
- **Top-button gestures** (action fires on release, hint overlay shows mid-hold):
  - < 1 s → next page
  - 1–3 s → rotate display 180°
  - ≥ 3 s → toggle backlight on/off
- **Bottom button** → previous page.
- **Both buttons 5 s** → factory reset (wipes saved Wi-Fi / wallet, re-enters captive portal).
- **Wake-on-press**: backlight off + any press just turns it back on.
- **Persistent rotation** across reboots (saved to NVS).
- **No hard-coded credentials** in the source — everything user-specific is provisioned at runtime.

## Screens

| | |
|---|---|
| ![Stats](screenshots/01_stats@4x.png) | ![Portfolio](screenshots/02_portfolio@4x.png) |
| **STATS** — rounds played/won, ORE earned, SOL/ORE net cost. | **PORTFOLIO** — USD value, 24 h $ delta, ORE held. |
| ![Price](screenshots/03_price@4x.png) | ![Current Motherlode](screenshots/04_current_motherlode@4x.png) |
| **PRICE** — ORE/USD, 24 h change, ORE/SOL ratio. | **ML POOL** — current motherlode pool size + USD value. |
| ![Motherlode win](screenshots/05_motherlode_win@4x.png) | ![Top miner win](screenshots/06_top_miner@4x.png) |
| **MOTHERLODE** — your most recent motherlode win. | **TOP MINER** — your most recent top-miner win. |

## Hardware

- **LilyGo T-Display-S3** (ESP32-S3, 170×320 ST7789, two side buttons). Identical to the NerdMiner V2 board.
- USB-C cable.

## Software prerequisites

- **Arduino IDE 2.x** with the [ESP32 Arduino core 3.x](https://github.com/espressif/arduino-esp32) installed (tested on 3.3.8).
- Library Manager → install:
  - **TFT_eSPI** by Bodmer (≥ 2.5.x)
  - **ArduinoJson** by Benoit Blanchon (≥ 7.x)
- The remaining libraries (`WiFi`, `HTTPClient`, `WiFiClientSecure`, `Preferences`, `WebServer`, `DNSServer`, `FS`) ship with the ESP32 core.

## Build & flash

1. **Configure TFT_eSPI for the T-Display-S3.** The repo includes a ready-made `User_Setup.h` matching this board. Copy it into your TFT_eSPI library folder, replacing the default file:

   ```
   <Arduino sketchbook>/libraries/TFT_eSPI/User_Setup.h
   ```

   (Or edit `User_Setup_Select.h` in the library to `#include` this repo's file directly.)

2. **Open `esp32-ore-display.ino`** in the Arduino IDE.

3. **Board settings:**
   - Tools → Board → ESP32 Arduino → **LilyGo T-Display-S3**
   - Tools → Partition Scheme → **16M Flash (3MB APP / 9MB FATFS)**
   - Tools → USB Mode → **Hardware CDC and JTAG**
   - Tools → USB CDC On Boot → **Enabled**
   - Tools → Erase All Flash Before Sketch Upload → **Disabled** (so your saved settings survive re-uploads).

4. Hit **Upload**.

## First-time setup (captive portal)

![Setup mode](screenshots/07_setup_mode@4x.png)

On a fresh flash (or after a factory reset) the device boots into setup mode:

1. The screen shows **SETUP MODE** with an SSID like `ORE-Display-AB12` and an IP (`192.168.4.1`).
2. On your phone: connect to that open Wi-Fi network. Most phones will pop a "Sign in to network" banner automatically — tap it.
3. Fill in:
   - Your Wi-Fi **SSID** and **password**
   - The **Solana wallet address** (or managed miner authority) you want to track
4. Hit **Save & Connect**. The device persists everything to NVS and restarts.

On subsequent boots the device skips setup and connects directly.

## Daily use

| Gesture | Action |
| --- | --- |
| **Top button** click (< 1 s) | Next page |
| **Top button** 1–3 s hold | Rotate display 180° (persisted) |
| **Top button** ≥ 3 s hold | Toggle backlight on/off |
| **Bottom button** click | Previous page |
| **Both buttons** 5 s hold | Factory reset (re-enters captive portal) |
| Any press while backlight off | Wake (consumes the press) |

The reset countdown shows on-screen while you hold both buttons; release before 5 s to cancel.

![Factory reset countdown](screenshots/08_reset_overlay@4x.png)

## Configuration

User-tunable values live in [`config.h`](config.h):

- `POLL_*_MS` — API poll intervals.
- `BTN_LEFT_PIN`, `BTN_RIGHT_PIN`, `BACKLIGHT_PIN` — hardware pins.
- `RESET_HOLD_MS`, `ROTATE_HOLD_MS`, `DISPLAY_HOLD_MS` — gesture thresholds.

User-specific values (Wi-Fi, wallet) are **not** in source — they live in NVS and are set via the captive portal.

## Re-uploading firmware

NVS lives in a partition separate from the application binary, so a normal Arduino upload (with *Erase All Flash Before Sketch Upload* set to **Disabled**) leaves your saved settings intact. Three ways to wipe stored data when you want a fresh start:

- Hold both buttons 5 s on the device (factory reset).
- Tools → Erase All Flash Before Sketch Upload → **Enabled** for one upload, then back to Disabled.
- Temporarily add `clearConfig(); ESP.restart();` to the top of `setup()`, flash once, remove.

## APIs used

- [`api.ore-stats.com`](https://api.ore-stats.com) — miner stats, round history, motherlode/top-miner highlights, treasury (current motherlode pool). Maintained by [kriptikz](https://kriptikz.dev).
- [`api.jup.ag`](https://api.jup.ag) — ORE and SOL USD prices via Jupiter aggregator.

Both are public and unauthenticated.

## Files

```
esp32-ore-display.ino   Main firmware (single .ino — pages, polling, portal, gestures).
config.h                Build-time constants (pins, poll intervals, hold thresholds).
User_Setup.h            TFT_eSPI configuration for the T-Display-S3 board.
preview_logo.py         Renders the on-device ORE logo at 1:1 pixels (PIL).
render_screens.py       Renders mock screenshots of every page; pulls live market
                        data from the same APIs the firmware uses. Use --offline
                        to skip the fetch. Mock values for wallet-specific data
                        live at the top of the file.
screenshots/            Output of render_screens.py (native + 4x upscale).
ore_logo_preview.png    Output of preview_logo.py.
```

## Acknowledgements

- API + data: [kriptikz](https://kriptikz.dev) — the round history and treasury endpoints make this possible.
- Hardware: [LilyGo T-Display-S3](https://www.lilygo.cc/products/t-display-s3) / NerdMiner V2.
- Display library: [Bodmer's TFT_eSPI](https://github.com/Bodmer/TFT_eSPI).

## License

[MIT](LICENSE) © 2026 SpuddyA7X
