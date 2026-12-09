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

**Resources:** ESP32-S3, 240 MHz; 16 MB flash; 8 MB octal PSRAM. Display, network and SD logging run on the same MCU.

### Supported inverters / devices

Tested:

- **RCT Power Storage DC** (e.g. DC 4.0, DC 6.0, DC 8.0, DC 10.0, DC 13.0 and related variants in the same family). Tested with a **RCT Power Storage DC 10.0**.
- **Growatt inverters with Shine-WiFi-S / Shine-WiFi-X** via [OpenInverterGateway](https://github.com/OpenInverterGateway/OpenInverterGateway) (hosted on GitHub). Tested with a **Growatt MIC 1000-TL-X (MIC1000-TL-X)**.

Other devices may work if they expose compatible data sources, but are not verified yet.

## Development

Build and flash instructions, initial setup details and the developer documentation index are in [DEVELOPMENT.md](DEVELOPMENT.md).

## Documentation (user manuals)

- [User manual (German, PDF)](docs/benutzerhandbuch-de.pdf)
- [User manual (English, PDF)](docs/benutzerhandbuch-en.pdf)

## License

MIT for the project code — see [`LICENSE`](LICENSE). The firmware links
LGPL-2.1-or-later (Arduino-ESP32 core) and Apache-2.0 (ESP-IDF) components, so
an image is distributed under those terms; every component and its license is
listed in [`NOTICE`](NOTICE).


## Recent releases (since 1.0)

- **1.2** (Guition + Waveshare): 24 h chart drawn once and blitted; display beam timing tuned from measurements; island mode shows grid node severed on overview; battery status/balancing details on battery page and island note on Service; event log fetched hourly and kept on SD/card workflows adjusted; various UI/docs/build cleanups.
- **1.1** (Guition + Waveshare): RCT polling redesigned (single reads, windowed/cadence groups, better handling of device quiet periods), lower load and fewer stalls (batch/loop tweaks, SD work off draw core), performance optimisations (project `-O2`, LVGL style/font cache and touch/refresh timing).


## History

This project was started as part of a research study about the abilities of AI
and was implemented by machine workers completely.
The result is quite useful now and is in active use here for a while already. 
And for sure the guy who controls the AI has some idea what to do :-)
