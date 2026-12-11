# RCT-Panel

> Independent project, no connection to, endorsement by or support from RCT Power GmbH.

The idea of this status panel for *RCT Power* inverters is to
bring the pleasant look & feel of the portal to your home - combined with
the speed of the local app.
It runs on cheap and low power hardware: A *Guition ESP32-S3 4848S040*
or *Waveshare ESP32-S3-Touch-LCD-7* display. It displays energy flow and status 
information and stores data to SD card, and a offers a web interface in the local
network. Basically its a cool little tool for your PV energy system.

![Overview on 4.0" panel (480×480)](screenshots/screenshot-s1-d.png)

## Features

- **Local Display**: Easy to set up and use information display. 
                     Local storage and low ressource consumption. 
- **Live data**: Like in the local app live data of many important parameters
  including external power and island status.
- **Data history** The display has a view for a 24h history.
   A 5min resolution history can be saved to SD (see `docs/sd-history.md`).
- **Web interface** Local Web interface for data display, screenshots and download facilities 
  for log and data. Edit settings and install updates.
- **Switch output** GPIO pin function to drive an external
  function/relay. It can follow grid draw, energy surplus, a fault or island mode 
  (see `docs/relay.md`).
- **Low power**: Based on a low power ESP32-S3, 240 MHz microcontroller. Automatically 
  dimmed display.
- **Resources:** 16 MB flash; 8 MB octal PSRAM.

![Overview on 7" panel (800×480)](screenshots/screenshot-7in-overview.png)


## Install

Easy to install directly from the browser — just a USB cable and Chrome, Edge or
Firefox (based on [ESP Web Tool](https://esptool.spacehuhn.com/)).
Updates can be installed through the local web interface easily.

**<https://fboor.github.io/rct-panel/install/>**

## ChangeLog

- **1.3**: Major web interface rework. Island status display in overview. Improved power management and status displays.
- **1.2**: More performance improvement: chart draw, display beam timing tuned. Island mode displayed in overview; battery status/balancing details improved; event log is kept on SD/card now; various UI/docs/build cleanups.
- **1.1**: RCT device polling redesigned (behaves like the Android app now), lower load and fewer stalls (batch/loop tweaks, SD work off draw core), major GUI performance optimisations (project `-O2`, LVGL style/font cache and touch/refresh timing).
- **1.0**: Inital release with support for two display modules, RCT Power inverters and OpenInverterGateway, binary images for English and German firmware images.


## Hardware

### Panels

| Board | Panel | Build |
|---|---|---|
| Guition ESP32-S3 4848S040 | 480 × 480, ST7701 | `pio run -e esp32-s3-4848S040` |
| Waveshare ESP32-S3-Touch-LCD-7 | 800 × 480, ST7262 | `pio run -e esp32-s3-touch-lcd-7` |

Both are built from the same source tree. Porting to additional boards (especially with 
screens in 800x480 and 480x480 pixels) should be easy. A touch screen is required.
Backlight conrtols are not strictly necessary but really recommended.
Some info is in [`docs/hardware.md`](docs/hardware.md).


### Supported inverters / devices

- **RCT Power Storage DC** (e.g. DC 4.0, DC 6.0, DC 8.0, DC 10.0 and similar). 
    Tested with a **RCT Power Storage DC 10.0**.
- **Growatt inverters with Shine-WiFi-S / Shine-WiFi-X** via [OpenInverterGateway](https://github.com/OpenInverterGateway/OpenInverterGateway). 
    Tested with **Growatt MIC 1000-TL-X and 1000 S**.

These Growatt devices are quite simple ones and deliver a small subset of data only,
so for these we have a simplified display UI and some missing data.
Other devices may work as well, but are not verified yet.
You are using it for your device - please tell [me](mailto:florian@kernelconcepts.de) about your setup!

## Development

Build and flash instructions, setup details and the developer documentation index are in [DEVELOPMENT.md](DEVELOPMENT.md).

## User Documentation

- [User manual (German, PDF)](docs/benutzerhandbuch-de.pdf)
- [User manual (English, PDF)](docs/benutzerhandbuch-en.pdf)

## License

MIT for the project code — see [`LICENSE`](LICENSE). The firmware links
LGPL-2.1-or-later (Arduino-ESP32 core) and Apache-2.0 (ESP-IDF) components, so
an image is distributed under those terms; every component and its license is
listed in [`NOTICE`](NOTICE).


## History

This project was started as part of a research study about the abilities of AI
and a major share was implemented by coding agents.
The result is quite useful now and is in active use here for a while already. 
And for sure the guy who controls the AI has some idea what to do :-)
