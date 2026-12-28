# Wiring: ESP32-C5-DevKitC-1 + WM8782 I2S ADC

This branch runs the Vinyl Bridge on an **ESP32-C5-DevKitC-1** capturing 24-bit
/ 48 kHz line-in from a **WM8782** I2S ADC module ("24bit 192k/96k Master Mode"
breakout), then streams ALAC to a HomePod pair.

## Clocking: run the ADC as a SLAVE

The WM8782 board can be either I2S master (its onboard 22.579/24.576 MHz
crystals, which produce **96/192 kHz**) or I2S slave (clocked externally).

We run it as a **slave** and make the **ESP32-C5 the I2S master**: the C5
generates MCLK, BCLK and LRCK at exactly **48 kHz**, so the entire downstream
pipeline (ALAC 24/48, RTSP, PTP timing) is unchanged. The board's native master
mode would lock you to 96/192 kHz, which the AirPlay path here does not use.

➡️ **On the WM8782 board, set the mode jumper to SLAVE (external clock).**

## Pin map

The C5 is the master and provides the clocks; only the data line flows back
from the ADC. The GPIOs below are the DevKitC-1 pins that are free of
strapping, flash, UART-console and USB-JTAG duties.

| Signal        | Direction          | ESP32-C5 GPIO | WM8782 board pin            |
|---------------|--------------------|---------------|-----------------------------|
| MCLK / SYSCLK | C5 → ADC           | **GPIO4**     | MCLK / SCK / SYSCLK (in)    |
| BCLK / BCK    | C5 → ADC           | **GPIO5**     | BCK / BCLK (in)             |
| LRCK / WS     | C5 → ADC           | **GPIO23**    | LRCK / WS / LRCLK (in)      |
| DATA / SD     | ADC → C5           | **GPIO24**    | DOUT / SD / DATA (out)      |
| Ground        | —                  | **GND**       | GND                         |
| Power         | C5 → ADC           | **5V** or **3V3** (see below) | VCC / VIN       |

Notes:
- **DATA direction:** the ADC's `DOUT` is an output and connects to the C5's
  `GPIO24` input. The three clocks go the other way (C5 outputs → ADC inputs).
- **Power:** match your board's silkscreen. Most of these breakouts have an
  onboard regulator and take **5V** on `VIN`/`VCC`; some bare boards want
  **3.3V**. The I2S logic levels are 3.3 V either way — do not feed 5 V into any
  GPIO.
- Keep the four I2S wires short and share a solid common ground; MCLK at
  12.288 MHz (256 × 48 kHz) is the fastest signal on the bus.

## WM8782 board jumpers / mode pins

The WM8782 has **no I2C/SPI control bus** — everything is set by hardware pins,
so there is nothing to configure in firmware. Set on the board:

| Setting              | Value                          |
|----------------------|--------------------------------|
| Master / Slave (M/S) | **Slave** (external clock)     |
| Format (FMT)         | **I2S** (standard / Philips)   |
| Word length          | **24-bit** (if selectable)     |

If you only get silence or noise, the format jumper (I2S vs. left/right
justified) is the usual culprit — the firmware expects standard I2S.

## ESP32-C5-DevKitC-1 GPIO choice

GPIO4/5/23/24 were picked because the DevKitC-1 reserves the others:
- **Strapping:** GPIO2, 3, 7, 25, 26, 27, 28
- **SPI flash:** GPIO6–10 (and GPIO15 on PSRAM modules)
- **UART0 console:** GPIO11 (TX), GPIO12 (RX)
- **USB-Serial-JTAG:** GPIO13 (D−), GPIO14 (D+)

GPIO0/1 are left free as spares.

## Build & flash

> **Toolchain:** uses **ESP-IDF v6.0.1** (see `dependencies.lock`). Older IDFs
> don't know the `esp32c5` target and `set-target` will fail.

```sh
source "$IDF_PATH/export.sh"

rm -f sdkconfig
idf.py set-target esp32c5
idf.py build

# Flash + monitor (adjust the port):
idf.py -p /dev/tty.usbmodem* flash monitor
```

Set your Wi-Fi and HomePod targets in `main/config_local.h` (gitignored, copy from `config_local.h.example`) or override via NVS. The WM8782
needs no driver init — once it has clocks and is jumpered to slave, captured
audio appears on `GPIO24` and the boot log shows
`I2S: master 48000 32-bit slots stereo philips (WM8782 slave, 24-bit payload)`.
