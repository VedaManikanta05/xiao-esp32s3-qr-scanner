# XIAO ESP32S3 QR Scanner

A QR code scanner that runs entirely on a **Seeed Studio XIAO ESP32S3 Sense**. The board's camera reads the code, the ESP32-S3 decodes it on the chip with the [quirc](https://github.com/dlbeer/quirc) library, and the result shows up on a web page served by the board — with the live camera view beside it. No cloud, no phone app, no PC-side decoding.

![What the scanner does](docs/demo.gif)

## Demo video

<!-- Drag XIAO_QRTEST.mp4 here in GitHub's editor; GitHub turns it into a video player. -->

## Features

- On-device decoding with quirc on 320 × 240 grayscale frames
- Decoding runs on core 1, the JPEG preview on core 0, so scanning keeps priority
- Web page on port 80: live view, a yellow outline when a code is found and green when it's read, the latest scan with a Copy button, and a history of the last 10 scans
- MJPEG camera stream on port 81 (`/stream`) and the latest result as JSON at `/qr`
- Onboard orange LED lights while a code is in view
- Every scan is also printed to the Serial Monitor

## Hardware

| Part | Notes |
|---|---|
| Seeed Studio XIAO ESP32S3 **Sense** | The Sense version with the OV2640 camera expansion board |
| USB-C cable | For power and uploading |
| 2.4 GHz Wi-Fi network | The ESP32-S3 doesn't support 5 GHz |

## Wiring

There's no external wiring. Click the camera expansion board onto the back of the XIAO (it uses the B2B connector) and attach the Wi-Fi antenna that came with the board. Then plug the XIAO into your computer with USB-C.

| Signal | GPIO |
|---|---|
| XCLK | 10 |
| SIOD (SDA) | 40 |
| SIOC (SCL) | 39 |
| D7 … D0 (Y9 … Y2) | 48, 11, 12, 14, 16, 18, 17, 15 |
| VSYNC | 38 |
| HREF | 47 |
| PCLK | 13 |
| Onboard LED | 21 (active LOW) |

These are the Sense board's fixed camera pins and are already set in the sketch.

## Setup

1. **Install the board package.** In the Arduino IDE, add the Espressif ESP32 boards (`esp32` by Espressif Systems) through *Boards Manager*.
2. **Open the sketch.** Open `QR_Scanner/QR_Scanner.ino`. The quirc files (`quirc.c`, `decode.c`, `identify.c`, `version_db.c`, and the headers) are in the same folder, so there's no library to install.
3. **Add your Wi-Fi details.** Near the top of `QR_Scanner.ino`, replace the placeholders:

   ```cpp
   const char* ssid     = "YOUR_WIFI_NAME";      // your 2.4 GHz Wi-Fi name
   const char* password = "YOUR_WIFI_PASSWORD";  // your Wi-Fi password
   ```

4. **Pick these settings** under *Tools*:

   | Setting | Value |
   |---|---|
   | Board | XIAO_ESP32S3 |
   | PSRAM | **OPI PSRAM** (required) |
   | Partition Scheme | Maximum APP (7.9MB APP No OTA/No FS) or Huge APP |
   | USB CDC On Boot | Enabled |
   | Upload Speed | 115200 |

5. **Upload**, then open the Serial Monitor at **115200** baud and press the board's RESET button.

## Usage

1. When the board connects, the Serial Monitor prints:

   ```
   QR Scanner ready! Open http://192.168.x.x
   ```

2. Open that address in a browser on any phone or laptop on the same Wi-Fi.
3. Hold a QR code **10–25 cm** from the camera, in good light, so it fills about a third of the view.
4. The outline turns yellow when the code is found and green when it's read. The text appears under *Latest scan* and in the history.

| Address | What it serves |
|---|---|
| `http://<ip>/` | The scanner page |
| `http://<ip>/qr` | The latest result as JSON |
| `http://<ip>:81/stream` | The live MJPEG camera stream |

## Settings

You can tune these at the top of the sketch:

| Define | Default | What it does |
|---|---|---|
| `JPEG_QUALITY` | 40 | Web preview quality (0–100). Lower is faster. |
| `PREVIEW_INTERVAL_MS` | 80 | Caps the preview at about 12 fps so decoding gets priority |
| `HISTORY_SIZE` | 10 | How many recent scans are kept |
| `REPEAT_GAP_MS` | 3000 | Gap before the same code is logged again |
| `MAX_TEXT_LEN` | 1024 | Longest text shown on the page |
| `DETECT_HOLD_MS` | 400 | How long "detected" stays on after the code leaves view |

## Troubleshooting

- **`PSRAM not found!`** Set *Tools → PSRAM → OPI PSRAM* and upload again.
- **`Camera init failed`** Check that the camera board is clicked in firmly.
- **Stuck on `Connecting to WiFi....`** Check the name and password, and that the network is 2.4 GHz. Make sure the antenna is attached.
- **No Serial output** Set *USB CDC On Boot* to *Enabled*.
- **Codes aren't read** Use more light, hold the code steadier, or move it a little closer or further away.

## License

This project is released under the [MIT License](LICENSE).

It includes the quirc library by Daniel Beer, which is under the ISC License. Its notice is in [`QR_Scanner/quirc_LICENSE.txt`](QR_Scanner/quirc_LICENSE.txt).
