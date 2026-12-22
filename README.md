# esp-slidetag

Push pictures to a **Kodak SlideTag** (the 1.54" six-colour E Ink keychain
tracker) from a $5 **ESP32** — no Kodak Memory Link app.

Flash the ESP32 once, give it your Wi-Fi through its setup page, then use the
photo portal it serves on your own network: pick a photo, upload, send. Your
browser does the image conversion; the ESP32 pushes the slide to the tag
over BLE.

## What you need

* An original ESP32 board (ESP32-D0WD, the common ~$5 dev board)
* A Kodak SlideTag
* [arduino-cli](https://arduino.github.io/arduino-cli/latest/installation/)

## Deploy

```sh
arduino-cli core update-index
arduino-cli core install esp32:esp32@2.0.17
arduino-cli lib install NimBLE-Arduino@1.4.3

arduino-cli compile --fqbn esp32:esp32:esp32 firmware/esp_slidetag
arduino-cli upload -p /dev/cu.usbserial-XXXX --fqbn esp32:esp32:esp32 firmware/esp_slidetag
```

Use your board's serial port (`COMx` on Windows, `/dev/ttyUSBx` on Linux).
No Wi-Fi credentials go in the source — leave `WIFI_SSID` / `WIFI_PASS`
empty; the board asks for them itself, next step.

The portal page itself lives in `firmware/esp_slidetag/portal.h` as a text
block (`PORTAL_HTML`) — edit it there and recompile.

## Use it

1. **First boot — Wi-Fi setup.** The board starts its own network,
   **`esp-slidetag`** (no password). Join it from your phone; the setup page
   pops up by itself, or open <http://192.168.4.1>. Pick your home network,
   type the password, **Save and connect**. Credentials are stored only in
   the board's NVS flash, never in source or anywhere else.
2. **Open the portal.** Back on your home Wi-Fi, go to
   **<http://esp-slidetag.local>**.
3. **Send a photo.** Pick a photo → **Upload to ESP32** → **Send to tag** →
   press the tag's button (blue LED flashing) and keep it near the board.
   The on-page log streams the transfer; ~30 s of flashing ending in a beep
   means the tag redrew.

Sliders adjust brightness / contrast / sharpness / saturation and re-render
live. **Detail** is the best-looking mode; **Compact** makes smaller files.
Either way the portal fits the photo to what the tag can hold — if it had to
reduce quality to fit, it says so.

Good to know:

* Sending **replaces all photos on the tag**. Photos can't be read back off
  the tag, and can't be deleted — only replaced (per Reto's FAQ).
* The button press can't be skipped: the tag only wakes up for updates when
  pressed. Everything after the press is automatic.
* Wrong Wi-Fi? Hold the BOOT button (GPIO0) for 5 s at power-up to forget
  it, or `POST /forget`. `/status` shows mode / IP / last result; `/test`
  sends a built-in test pattern.

## Key facts — measured on real hardware

* **Transport:** the tag needs a big MTU. Call `NimBLEDevice::setMTU(512)`
  before connecting (it negotiates **247**), write pages in **180-byte
  chunks**, and pace the writes — go too fast and the save command returns
  status `0x68` even though every write was acked.
* **The size limit is a page count, not a byte count: 24 pages max.**
  Pages are 1,211 B, so a slide can be up to **29,064 B**. Clear-space
  accepts any length — the refusal only happens at the save command. The
  portal budgets **28,800 B** to stay under it.
* **Conversion runs in CIE Lab space.** Picking inks by RGB distance drops
  neutral tones into the green ink (green-fringed hair, green speckle on
  skin); Lab distance doesn't. Detail mode is Lab Atkinson dithering with
  an automatic strength ladder; Compact is a Lab Bayer ordered dither.
* **The tag uses a rotating BLE address** — discover it by its advertised
  name, `MS01-Find My`, never by MAC.

## Going deeper

The full protocol reference — frames, send sequence, XTEK format:
**[docs/TECHNICAL.md](docs/TECHNICAL.md)**.

The display protocol was reverse engineered by
[umsie121/slidetag-studio](https://github.com/umsie121/slidetag-studio)
(a Web Bluetooth replacement for the Kodak app, MIT).

## Credits & licence

Protocol reverse engineering: umsie121 (MIT). This repo's firmware and
tools: MIT, see `LICENSE`.

Not affiliated with Kodak or Reto. "Kodak" and "SlideTag" are their
trademarks.
