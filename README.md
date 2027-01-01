# DeskWX

DeskWX is a small desk screen that shows live readings from your own Tempest weather station, with National Weather Service alerts and a forecast. It runs on the ESP32-2432S028R board ("Cheap Yellow Display") and gets its readings over your home WiFi, so the basic display needs no account.

![The five pages, with sample data](images/five-pages.png)

## Parts

- [Tempest Weather Station](https://shop.tempest.earth/products/tempest), with its hub
- [ESP32-2432S028R display board](https://www.amazon.com/dp/B0BVFXR313) (2.8 inch touchscreen, ours is from DIYmall)
- USB cable that carries data, and a USB phone charger
- Optional: a 3D printed case. We used [ESP32 - CYD by Los Makes](https://makerworld.com/en/models/890009-esp32-cyd#profileId-846321)
- Optional: a stand, such as this [Nulaxy folding phone stand](https://www.amazon.com/dp/B07F8S18D5)
- A 2.4 GHz WiFi network, the same one the Tempest hub is on

## Quick start

1. Install the [Arduino IDE](https://www.arduino.cc/en/software).
2. In **File > Preferences**, add this to **Additional boards manager URLs**:

   ```
   https://espressif.github.io/arduino-esp32/package_esp32_index.json
   ```

3. In **Boards Manager**, install **esp32 by Espressif Systems**.
4. In **Library Manager**, install **LovyanGFX** and **ArduinoJson** (version 7).
5. Open `DeskWX/DeskWX.ino` and edit the settings at the top: WiFi name and password, elevation, latitude, longitude and time zone.
6. Plug in the board and set these under **Tools**:
   - **Board:** ESP32 Dev Module
   - **Port:** your COM port
   - **Partition Scheme:** Minimal SPIFFS (1.9MB APP with OTA/128KB SPIFFS)
7. Click **Upload**. The first data can take up to 5 minutes, and a timer on the screen counts while you wait.

If no COM port appears, try another cable, then install the [CH340 driver](https://www.wch-ic.com/downloads/CH341SER_EXE.html).

## Pages

Tap the screen, or press the BOOT button, to move through them.

1. **Full weather**
2. **Storm Stats:** wind and pressure graphs, lightning and rain
3. **Wind**
4. **Weather Alerts** (US only)
5. **Forecast** (needs a Tempest token)

## Optional extras

Open **Tools > Serial Monitor** at 115200 baud and send:

| Send | What it does |
| --- | --- |
| `token YOUR_TOKEN` | Turns on the forecast and fills in missed readings. Create a token at tempestwx.com under Settings > Data Authorizations |
| `update YOUR_PASSWORD` | Turns on wireless updates. Make up a password of 8 to 39 characters, then look for `deskwx` under **Tools > Port** |

Send `token off` or `update off` to remove one. Both are stored on the board, not in the code.

## Back up the original software

Uploading replaces what came on the board. To keep a copy, install Python and run these with your own COM number:

```
py -m pip install esptool
py -m esptool -p COM5 -b 460800 read-flash 0 ALL original-backup.bin
```

To restore it:

```
py -m esptool -p COM5 write-flash 0 original-backup.bin
```

## Good to know

- **Remove your WiFi password and location before you share your copy.**
- Don't rely on this for safety. Alerts can be late, lightning strikes can be missed, and it makes no sound.
- The hub doesn't repeat a broadcast, so missed readings can make rain read low unless you add a token.
- For the token, the display checks the Tempest server's certificate only if the installed esp32 package supports it. The weather alert request isn't checked.

Free to use and change under the MIT License. A hobby project by [our8soft](https://our8soft.com), not affiliated with Tempest, WeatherFlow or the National Weather Service. Questions? Email deskwx@our8soft.com.
