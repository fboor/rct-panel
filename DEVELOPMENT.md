# Development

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
| `pio run -e esp32-s3-touch-lcd-7` | the 7-inch board — see [Hardware in README](README.md#hardware) |
| `pio run -e esp32-s3-4848S040 -t erase` | erase the stored Wi-Fi and settings |
| `pio device monitor` | serial console, 115200 baud |
| `tools/run_host_tests.sh` | the host tests — no panel, no card, no inverter |

Initial setup: while the panel has no network yet, it serves the access point
**RCT-Panel**. Connect to it and open `http://192.168.4.1` to enter the Wi-Fi
credentials and the address of the inverter (`device_host`, `device_port`,
default `192.168.0.1:8899`). Everything after that is in the panel's own web
interface; [`docs/hardware.md`](docs/hardware.md) has the pin map, the boot log
and the quirks of the board.

## Documentation (developer)

A short article about the project (German): <https://www.kernelconcepts.de/ein-portal-heim-holen-effizient-mit-ai/>.

| File | For whom |
|---|---|
| [`docs/benutzerhandbuch-de.pdf`](docs/benutzerhandbuch-de.pdf) | installation and usage (German) |
| [`docs/benutzerhandbuch-en.pdf`](docs/benutzerhandbuch-en.pdf) | installation and usage (English) |
| [`docs/hardware.md`](docs/hardware.md) | pin map, bring-up checklist, quirks, open questions |
| [`docs/relay.md`](docs/relay.md) | the switching output and the ten-minute data deadline |
| [`docs/sd-history.md`](docs/sd-history.md) | the CSV format and the SD logger |
| [`docs/energy-page.md`](docs/energy-page.md) | the totals page and its arithmetic |
| [`docs/web-interface.md`](docs/web-interface.md) | the web interface: routes, JSON endpoints, browser charts |
| [`docs/geraete-abstraktion.md`](docs/geraete-abstraktion.md) | plan for supporting a second inverter (device abstraction) |
