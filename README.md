# Vinyl Bridge

Stream a turntable's line-level output to AirPlay speakers with an ESP32-C5 and a WM8782 ADC. The firmware captures stereo audio at 24-bit / 48 kHz. The Android app discovers the bridge, selects speakers and controls playback.

## Firmware

See the [wiring guide](apps/firmware/docs/WIRING-ESP32-C5-WM8782.md) before connecting the board. In an ESP-IDF v6.0.1 shell, run

```sh
cd apps/firmware
cp main/config_local.h.example main/config_local.h
```

Set the Wi-Fi values in `main/config_local.h` and keep it private. Then run

```sh
idf.py set-target esp32c5
idf.py build
idf.py -p YOUR_SERIAL_PORT flash monitor
```

Use a trusted local network for the bridge and its control and OTA interfaces. Keep firmware binaries private because they contain the settings you compiled in. [ClickHouse uploads](apps/firmware/docs/TELEMETRY.md) are disabled by default.

## Android

Install the Android SDK and Gradle 8.11.1. Generate a fresh wrapper locally and build the debug app.

```sh
cd apps/android
gradle wrapper --gradle-version 8.11.1
./gradlew assembleDebug
```
