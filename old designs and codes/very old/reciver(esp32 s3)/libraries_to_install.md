# Libraries to install

Two boards, two projects:

| Project | Board | Code |
|---|---|---|
| **sender** | ESP32-S2 Mini (analog pulse sensor) | `sender/src/main.cpp` |
| **receiver** | ESP32-S3 DevKitC-1 N16R8 | `receiver/src/main.cpp` |

## 1. PlatformIO (what you are using)

Nothing to install by hand. Open the `sender` or `receiver` folder in PlatformIO and press Build.
PlatformIO reads `lib_deps` in each `platformio.ini` and downloads these libraries automatically:

| Library | Author | Sender | Receiver |
|---|---|:---:|:---:|
| **Adafruit GFX Library** | Adafruit | yes | yes |
| **Adafruit SSD1306** | Adafruit | yes | yes |
| **Adafruit BusIO** | Adafruit | yes | yes |

## 2. Already included (do NOT install)

These come with the ESP32 board package:
`Wire`, `WiFi`, `WiFiClientSecure`, `HTTPClient`, `esp_now`, `esp_wifi`.

## 3. Only if you use Arduino IDE instead

1. Boards Manager -> search **esp32** -> install **"esp32" by Espressif Systems**, version 3.x.
2. Tools -> Board: **LOLIN S2 Mini** for the sender, **ESP32S3 Dev Module** for the receiver.
3. Tools -> **USB CDC On Boot: Enabled**, Serial Monitor at 115200.
4. Sketch -> Include Library -> Manage Libraries, then install the three libraries from the table above.
   If **Adafruit SSD1306** offers "Install all", click it.
5. Copy each `main.cpp` into a sketch folder as a `.ino` file with the same name as the folder.

## 4. Website (not for the ESP32)

The site in `heartsite/` runs on Python 3 with **Flask**.
- PythonAnywhere: Flask is already installed, nothing to do.
- Your own computer: `pip install flask`
- Render / Railway: they install from `requirements.txt` (flask, gunicorn) and use the `Procfile`.

## 5. Before uploading

1. Sender and receiver: `WIFI_SSID` and `WIFI_PASS` must be the same in both files (now `uu` / `12345678`).
2. Sender only: set `SITE_URL`, `DEVICE_ID` and `DEVICE_KEY`
   (run `python3 app.py new-device "My bracelet"` on the site to get the ID and key).
3. Sender upload tip: if the S2 Mini is not detected, hold button **0**, tap **RST**, release 0.
4. Receiver Serial Monitor: use the USB-C port marked "USB".
