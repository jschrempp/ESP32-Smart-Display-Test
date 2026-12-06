# ESP32 Smart Display Test

Setup guide for the 2.8" ESP32 smart display (CYD/TFT_eSPI).

Reference manual: https://techbyzhizhu-coder.github.io/esp32-2.8inch-screen--manual/

## Configuring the Arduino IDE

1. Install the `TFT_eSPI` library.
2. Select board type **ESP32 Dev**.
3. Find where your libraries are installed (Arduino / Preferences).
4. Open the file `User_Setup.h`.
5. Comment out the `#define ILI9341_DRIVER` 
6. uncomment the `#ST7789_Driver`.
7. Scroll down to the pin defines. Comment out whatever is there and add this:

   ```cpp
   // #### added by Jim for the ESP32 Smart Display
   #define TFT_MISO 12
   #define TFT_MOSI 13
   #define TFT_SCLK 14
   #define TFT_CS   15
   #define TFT_DC    2
   #define TFT_RST  -1
   #define TFT_BL   21
   #define TFT_BACKLIGHT_ON HIGH
   ```

8. Scroll down near the bottom of `User_Setup.h` and ensure `#define USE_HSPI_PORT` is uncommented (many 2.8" CYD boards require HSPI for pins 12/13/14):

   ```cpp
   #define TFT_WIDTH  240
   #define TFT_HEIGHT 320
   ```

## Configuring with VS Code

1. **Install the Extension:** Open VS Code, go to the Extensions view (`Cmd+Shift+X`), search for **PlatformIO IDE**, and install it.
2. **Create a Project:** Click the PlatformIO alien icon in the left sidebar → **Open** → **New Project**:
   - **Name:** e.g., `esp32-display`
   - **Board:** Select **Espressif ESP32 Dev Module** (`esp32dev`)
   - **Framework:** Select **Arduino**
3. **Configure `platformio.ini` for Your Screen:** Open `platformio.ini` in your project root and add the `TFT_eSPI` library along with your board's exact pin definitions from the manual (this avoids manually editing `User_Setup.h`):

   ```ini
   [env:esp32dev]
   platform = espressif32
   board = esp32dev
   framework = arduino
   monitor_speed = 115200

   lib_deps =
       bodmer/TFT_eSPI @ ^2.5.43

   build_flags =
       -D USER_SETUP_LOADED=1
       -D ST7789_DRIVER=1
       -D TFT_WIDTH=240
       -D TFT_HEIGHT=320
       -D TFT_MISO=12
       -D TFT_MOSI=13
       -D TFT_SCLK=14
       -D TFT_CS=15
       -D TFT_DC=2
       -D TFT_RST=-1
       -D TFT_BL=21
       -D TFT_BACKLIGHT_ON=HIGH
       -D LOAD_GLCD=1
       -D LOAD_FONT2=1
       -D LOAD_FONT4=1
       -D SPI_FREQUENCY=40000000
   ```

4. **Build & Upload:** Write your C++ code in `src/main.cpp` (include `#include <Arduino.h>` at the top), then click the **Upload (→)** button on the bottom blue status bar. PlatformIO will automatically detect your macOS `/dev/cu.usbserial-*` port and flash the board.

> **Troubleshooting:** If you get that the port is not found, make sure you don't have the Arduino IDE open having pushed code there. Close the Arduino IDE and try VS Code again. Also make sure you don't have a Serial Monitor window open in VS Code.
