# rct-panel

> *Not affiliated with RCT Power GmbH.* Independent project, no connection to,
> endorsement by or support from RCT Power GmbH.

This idea of this energy status panel for *RCT Power* inverters is to
bring the functionality of the manufacturers portal to your home. 
It runs on cheap and low power hardware: A *Guition ESP32-S3 4848S040*
or *Waveshare ESP32-S3-Touch-LCD-7* display. It displays energy flow and status 
information and stores data to SD card, and a offers a web interface in the local
network. Basically its a small local version of the portal application.

![Overview on 4.0" panel (480×480)](screenshots/screenshot-s1-d.png)

![Overview on 7" panel (800×480)](screenshots/screenshot-7in-overview.png)

- **Local Display**: Easy to set up and use information display. Very low power and 
                     all information displayed and saved locally.
- **Live data**: Quick updated data about grid, household load, PV
  (two strings plus the S0 meter), battery power/current/voltage/SOC,
  temperatures, cycles, SOH, island mode and the device's lifetime counters.
- **24 h history** from an SD card: one row every five minutes and
  the chart is filled again after a restart. The CSV keeps the month, with the
  rows in plain text (23 columns, see `docs/sd-history.md`).
- **Web interface** at the panel's address: the same values, the energy bars of
  one period, the history as charts (24 h live from the panel, day, week and
  month computed in the browser from the recorded CSV), the CSV and the
  screenshots as downloads, firmware update over the air. The panel has the
  data; the browser renders it — locally.
- **The switching output (Guition only)** (1-Way port) puts 3.3 V on one header pin and drives
  the coil of an external relay from it; the relay's contact then switches the
  consumer. It can follow grid draw, surplus (energy being fed into the grid), a
  fault word or island mode, never runs on data older than ten minutes and says
  so (`docs/relay.md`).
- **Low power**: Based on a low power ESP32 microcontroller and automatically 
  dimmed display.

## Installer

Easy to install directly from the browser — just a USB cable and Chrome, Edge or
Firefox (it is ESP Web Tools over Web Serial, so the panel needs the cable).
Updates can be installed through the local web interface easily.

**<https://fboor.github.io/rct-panel/install/>**

## Hardware

### Panels

| Board | Panel | Build |
|---|---|---|
| Guition ESP32-S3 4848S040 | 480 × 480, ST7701 | `pio run -e esp32-s3-4848S040` |
| Waveshare ESP32-S3-Touch-LCD-7 (with touch) | 800 × 480, ST7262 | `pio run -e esp32-s3-touch-lcd-7` |

Both come out of one source tree; the board profiles in `src/board/` say where
they differ, and the browser installer flashes the Guition. What the Waveshare
needs (IO expander, TF card/USB-CAN wiring notes, backlight and relay details)
is in [`docs/hardware.md`](docs/hardware.md).

**Resources (typical):** ESP32-S3 @ 240 MHz, 16 MB Flash, 8 MB octal PSRAM, LVGL UI on the integrated panel; network and SD logging run alongside the display task.

### Supported inverters / devices

Tested:

- **RCT Power Storage DC** (e.g. DC 4.0, DC 6.0, DC 8.0, DC 10.0, DC 13.0 and related variants in the same family). Tested with a **RCT Power Storage DC 10.0**.
- **Growatt inverters with Shine-WiFi-S / Shine-WiFi-X** via [OpenInverterGateway](https://github.com/OpenInverterGateway/OpenInverterGateway) (hosted on GitHub). Tested with a **Growatt MIC 1000-TL-X (MIC1000-TL-X)**.

Other devices may work if they expose compatible data sources, but are not verified yet.

## Build and flash

PlatformIO with `espressif32@6.8.0` (Arduino-ESP32 core 3.x), LVGL 9 and
WiFiManager as the only library dependencies. The board definition is in
`boards/`, the partition table in `partitions/`.

```sh
pio run -e esp32-s3-4848S040 -t upload --upload-port /dev/ttyACM0
```

`/dev/ttyACM0` is the panel's own USB-C port; a USB-TTL adapter on the UART
pins appears as `/dev/ttyUSB0` and flashes just as well.

| Command | Purpose |
|---|---|
| `pio run -e esp32-s3-4848S040` | build the German firmware into `.pio/build/esp32-s3-4848S040/` |
| `pio run -e esp32-s3-4848S040 -t upload` | build and flash it (`--upload-port` if several boards are attached) |
| `pio run -e esp32-s3-4848S040-en -t upload` | the English build instead |
| `pio run -e esp32-s3-touch-lcd-7` | the 7-inch board — see Hardware above |
| `pio run -e esp32-s3-4848S040 -t erase` | erase the stored Wi-Fi and settings |
| `pio device monitor` | serial console, 115200 baud |
| `tools/run_host_tests.sh` | the host tests — no panel, no card, no inverter |

Initial setup: 
While the panel has no network yet, it serves the access point
**RCT-Panel**. Connect to it and open `http://192.168.4.1` to enter the Wi-Fi
credentials and the address of the inverter (`device_host`, `device_port`,
default `192.168.0.1:8899`). Everything after that is in the panel's own web
interface; `docs/hardware.md` has the pin map, the boot log and the quirks of
the board.

## Documentation

A short article about the project can be found
[here](https://www.kernelconcepts.de/ein-portal-heim-holen-effizient-mit-ai/)
(German).

| File | For whom |
|---|---|
| [`docs/benutzerhandbuch-de.pdf`](docs/benutzerhandbuch-de.pdf) | the installation: connection, pages, settings, CSV format, troubleshooting (German) |
| [`docs/benutzerhandbuch-en.pdf`](docs/benutzerhandbuch-en.pdf) | the same in English |
| [`docs/hardware.md`](docs/hardware.md) | pin map, bring-up checklist, quirks, open questions |
| [`docs/relay.md`](docs/relay.md) | the switching output and the ten-minute data deadline |
| [`docs/sd-history.md`](docs/sd-history.md) | the CSV format and the SD logger |
| [`docs/energy-page.md`](docs/energy-page.md) | the totals page and its arithmetic |
| [`docs/web-interface.md`](docs/web-interface.md) | the web interface: its routes, the two JSON endpoints, the browser-drawn charts and their limits |
| [`docs/geraete-abstraktion.md`](docs/geraete-abstraktion.md) | plan for supporting a second inverter: where the coupling is, which rules are duplicated, the second driver, `DeviceCaps` |

## License

MIT for the project code — see [`LICENSE`](LICENSE). The firmware links
LGPL-2.1-or-later (Arduino-ESP32 core) and Apache-2.0 (ESP-IDF) components, so
an image is distributed under those terms; every component and its license is
listed in [`NOTICE`](NOTICE).

## History

This project was started as part of a research study about the abilities of AI
and was implemented by machine workers completely.
The result is quite useful now and is in active use here for a while already. 
And for sure the guy who controls the AI has some idea what to do :-)
