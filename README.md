# PB Deck — 7" ESP32 touchscreen stream deck for Bitfocus Companion

![PB Deck](docs/pb-deck-top.jpg)

PB Deck turns an **Elecrow CrowPanel ESP32 HMI 7.0"** display into a 32-key touchscreen control surface for **[Bitfocus Companion](https://bitfocus.io/companion)**. It connects over Wi-Fi as a Companion **Satellite** surface, mirrors your Companion page with live colors and text, and every key works like a Stream Deck button.

It was built for a church sound booth (ATEM Mini Pro, PTZ cameras, lyrics) to replace a flaky tablet setup.

- **3D-printed case (bezel, 25° body, bottom plate, spacers, screen grid test):** [PB Deck on MakerWorld](https://makerworld.com/en/models/3783534-pb-deck-7-inch-esp32-stream-deck-for-companion). There's a **Customize** button there to put your own name on the bezel.
- **This repo:** the firmware, plus the one library patch it needs.

![Exploded view](docs/exploded-view.jpg)

## Hardware
- Elecrow CrowPanel ESP32 HMI 7.0" — **DIS08070H, board V3.0** (ESP32-S3, 800 × 480, GT911 capacitive touch)
- USB-C cable and 5 V power
- The printed case and its screws: 4 × M3 × 20 + 4 M3 nuts, 4 × M3 × 8 self-tapping (see the MakerWorld page)

## Features
- 4 × 8 = 32 keys, each drawn inside one window of the PB Deck bezel
- Live key colors and text from Companion (Satellite API, TCP 16622)
- Wi-Fi setup from your phone (WiFiManager captive portal "PB-Deck-Setup")
- Auto-reconnect to Companion
- Flicker-free drawing while Wi-Fi is busy (see "Why no flicker" below)
- Hold the bottom-right key for 10 seconds to forget Wi-Fi and run setup again

## Build and flash

### 1. Tools
- Arduino IDE 2 (or arduino-cli) with the **esp32 board package 3.x** (tested with 3.3.12)
- Board settings:
  - Board: **ESP32S3 Dev Module**
  - PSRAM: **OPI PSRAM**
  - Flash Size: **4MB**
  - Partition Scheme: **Huge APP (3MB No OTA/1MB SPIFFS)**

  With arduino-cli, the FQBN is `esp32:esp32:esp32s3:PSRAM=opi,FlashSize=4M,PartitionScheme=huge_app`.

### 2. Libraries
Use the libraries from Elecrow's repo for the **V3.0** board:
[Elecrow-RD/CrowPanel-7.0-HMI-ESP32-Display-800x480](https://github.com/Elecrow-RD/CrowPanel-7.0-HMI-ESP32-Display-800x480) → `example/V3.0/Arduino/libraries`.
Copy these into your Arduino `libraries` folder:

- **LovyanGFX** (Elecrow's modified copy)
- **PCA9557**
- **TAMC_GT911**

Then install **WiFiManager** by tzapu (2.0.17) from the Library Manager.

### 3. Apply the display patch
In Elecrow's LovyanGFX, open `src/lgfx/v1/platforms/esp32s3/Bus_RGB.cpp`. Change the bounce buffer from `width() * 10` to `width() * 20`. The exact change is in [`patches/lovyangfx-bus-rgb-bounce-buffer.patch`](patches/lovyangfx-bus-rgb-bounce-buffer.patch).

### 4. Set your Companion address
At the top of [`firmware/pbdeck/pbdeck.ino`](firmware/pbdeck/pbdeck.ino):

```cpp
const char* COMPANION_IP   = "192.168.6.42";   // <-- the computer running Companion
const uint16_t COMPANION_PORT = 16622;          // Companion Satellite port (default)
```

Tip: give that computer a fixed IP (a DHCP reservation in your router).

### 5. Upload
Open `firmware/pbdeck/pbdeck.ino`, pick the USB port, and upload.

**Note:** if arduino-cli fails with a ctags error, build with `TMPDIR=/tmp/`.

## First run
1. Power the panel. It shows **"Wi-Fi setup"**.
2. On your phone, join the Wi-Fi network **PB-Deck-Setup**, pick your network and enter its password.
3. The panel connects to Companion.
4. In Companion (3.x or newer), go to **Surfaces**. A surface called **PB Deck** appears (32 keys, 8 per row).
5. Point it at the page you want, and give your buttons **text**. Picture-only buttons show blank: this firmware draws text and colors, not bitmaps.

## Why no flicker (lessons learned)
The 800 × 480 frame lives in PSRAM, and the display and Wi-Fi fight over it. All of these together fixed it:

1. Pixel clock lowered from 24 to **16 MHz**.
2. Wi-Fi modem power-save left **ON** (`WiFi.setSleep(true)`). Turning it off made the flicker come back.
3. Only the changed rectangle is flushed (`esp_cache_msync` row by row), never the whole 768 KB frame.
4. Each key is drawn into a small **internal-SRAM sprite**, then copied to the framebuffer in one pass.
5. Redraws are paced: at most 4 keys per loop pass.
6. Bounce buffer doubled (the patch above).

Also: Elecrow's LovyanGFX uses the wrong byte order for this panel, so pixels are byte-swapped on the way into the framebuffer.

## License
- Firmware: **MIT** (see [LICENSE](LICENSE)).
- The **PB shield logo** in `pb_logo.h` and the "PB Deck" name are not covered by MIT. Use your own logo if you redistribute.
- The 3D-printed case is on MakerWorld under its Standard Digital File License.

Made by Doug Enger (Papa Bishop) · The Pentecostals, Marathon, Iowa. Inspired by Tikom3D's 7" DIY Stream Deck on MakerWorld.
