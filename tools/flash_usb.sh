#!/bin/sh
# Flash the panel over its USB serial line, and watch it boot.
#
# The panel is reachable over the network and the web interface has an update
# page, but the maintenance code for that page is drawn on the panel's own
# screen and only ever logged to the serial line - so somebody has to stand in
# front of the panel and read four digits off a wall display before an update
# can start. The serial line is already open to this machine and needs none of
# that, so the update goes the way the hardware allows.
#
# The USB-serial adapter sits on the panel's UART with the usual auto-reset
# circuit: pulling the handshake lines resets the chip, and the chip answers with
# its boot log on the same line. esptool.py does both, which is why this is a few
# lines and not a protocol.
#
# The application image goes to app0 at 0x10000, and otadata is erased first:
#
#   otadata valid   -> the bootloader follows it and boots that slot. The panel's
#                      own OTA writes app1 at 0x710000 and selects it.
#   otadata erased  -> the bootloader falls back to app0, where the browser
#                      installer writes and leaves no valid selection.
#
# So this script makes no assumption: erase the selection, write app0, and the
# panel runs what was just written. A panel that was OTA-ed returns to app0 on
# the next USB update.
#
# The bootloader and the partition table are left alone, on purpose: this is an update
# of a panel that is already running, and its bootloader is what hands over to the new
# app. A panel whose partition table still comes from a release before the first one
# (app0, otadata, the two app slots) is not a panel to update this way - that is what
# the browser installer is for, and it writes all three parts.
#
# No backup of the running firmware, because there is nothing to fall back to that
# is not in the tree anyway: every image here is built from it, and a panel that
# does not come up is flashed again rather than restored. BACKUP=path reads the
# slot out first, for the one case where that is false - an image that came from
# somewhere else and cannot be rebuilt.
#
# SPDX-License-Identifier: MIT
set -e

PORT=${PORT:-/dev/ttyUSB0}
ENV=${ENV:-esp32-s3-4848S040}
# app0, with otadata erased first - see the header. The browser installer and the
# panel's own OTA take the same path when app1 is occupied: afterwards the
# bootloader boots the address just written.
OFFSET=${OFFSET:-0x10000}
OTADATA=${OTADATA:-0xE000}
OTADATA_LEN=${OTADATA_LEN:-0x2000}
# One baud rate for both directions, and the fast one: reading at esptool's
# default 115200 took 148 s for the 16 MB of a full backup. The same line reads
# at 598 kbit/s, 22 s for the app slot.
BAUD=${BAUD:-921600}
# Empty means no backup. Set, it is a path the slot is read into.
BACKUP=${BACKUP:-}
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/.pio/build/$ENV/firmware.bin"

ESP=${ESP:-$HOME/.platformio/packages/tool-esptoolpy/esptool.py}
if [ ! -f "$ESP" ]; then
  ESP=$(command -v esptool.py 2>/dev/null || true)
fi
if [ -z "$ESP" ] || [ ! -f "$ESP" ]; then
  echo "esptool.py nicht gefunden - Pfad mit ESP= uebergeben."
  exit 1
fi

if [ ! -f "$BIN" ]; then
  echo "Kein Build gefunden: $BIN"
  echo "Zuerst bauen: pio run -e $ENV"
  exit 1
fi

# ESP32-S3 for both; the caller can override with CHIP=
CHIP=${CHIP:-esp32s3}

# esptool.py is a script, and whether it carries the execute bit depends on how it
# was unpacked. Calling it directly aborts the whole run with "Permission denied"
# under `set -e`, before anything is written.
esp() {
  python3 "$ESP" "$@"
}

echo "Port        $PORT"
echo "Chip        $CHIP"
echo "Image       $BIN ($(wc -c < "$BIN") bytes)"
echo "Offset      $OFFSET"
echo

echo "=== Boot-Auswahl zuruecksetzen ==="
# Erase 8 KB: afterwards the bootloader boots the first app slot, the one written
# below - see the header.
esp --chip "$CHIP" --port "$PORT" --baud "$BAUD" erase_region "$OTADATA" "$OTADATA_LEN"
echo

echo "=== Chip lesen ==="
esp --chip "$CHIP" --port "$PORT" chip_id
echo

# read_flash needs the size; the image's size is the old image's too as long as
# nobody built a different one.
#
# Order: address, size, file. The other order is rejected by esptool 4, and with
# `set -e` the flash aborts afterwards.
if [ -n "$BACKUP" ]; then
  if [ -f "$BACKUP" ]; then
    echo "Es gibt schon eine Sicherung: $BACKUP ($(wc -c < "$BACKUP") bytes)"
    echo "Anderen Zielpfad mit BACKUP=pfad setzen"
    exit 1
  fi
  echo "=== Aktuellen Stand sichern ==="
  esp --chip "$CHIP" --port "$PORT" --baud "$BAUD" \
          read_flash "$OFFSET" $(wc -c < "$BIN") "$BACKUP"
  echo "Sicherung: $BACKUP"
  echo
fi

echo "=== Schreiben ==="
# --verify, and no ELF: esptool 4 reads every second argument as an address, so
# the .elf after the .bin aborts the write. --verify checks what landed.
esp --chip "$CHIP" --port "$PORT" --baud "$BAUD" \
        write_flash --verify "$OFFSET" "$BIN"
echo

echo "--- Boot verfolgen (20 s) ---"
timeout 20 python3 "$ROOT/tools/watch_boot.py" "$PORT" 115200 || true