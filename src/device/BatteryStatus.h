// What the battery's two status words mean, and which one wins.
//
// Both are 32-bit bitfields; a set bit means the state, an empty register is
// the normal idle. The older word (battery.bat_status, OID 0x70A2AF4F) no
// longer reports normal balancing on newer BMS versions, so the panel polls the
// second word (battery.status2, OID 0x0DE3D20D) as well and lets it decide
// whenever it carries anything (python-rctclient issue 39). The widespread
// rctclient line "if (value & 1032 == 0) => calibration" reads that backwards
// and reports calibration plus balancing on every healthy device.
//
// status2 bits (issue 39, observed over time):
//
//   Bit 0  /     1 = getrennt
//   Bit 1  /     2 = synchronisiert
//   Bit 2  /     4 = verbindet
//   Bit 3  /     8 = Kalibrierung, Ladephase (SOC-Ziel 100 %)
//   Bit 8  /   256 = Balancing laeuft (Ladung auf 100 %)
//   Bit 9  /   512 = leer / Unterspannung
//   Bit 10 /  1024 = Kalibrierung, Entladephase (SOC-Ziel 0 %)
//   Bit 11 /  2048 = Balancing erforderlich
//   Bits 4..7, 12.. = undokumentiert
//
// bat_status carries bit 3, 9 and 10 at the same positions; there bit 11 used
// to mean balancing while the older firmware set it. Those shared bits are
// therefore read from either word, and bit 11 of the old word stands in for
// bit 8 only when the device does not answer the new word at all.
//
// Laden/Entladen steht in keinem der beiden Register zuverlaessig; dafuer wird
// das Vorzeichen der Batterieleistung verwendet (positiv = entlaedt), das
// unabhaengig davon ist und ohnehin schon angezeigt wird.
//
// Header-only and free of Arduino on purpose, like EventTime.h: the precedence
// between the two words is where a plausible-looking lie comes from, so it is
// checked on the host in tools/battery_test.
//
// SPDX-License-Identifier: MIT
#ifndef RCT_DEVICE_BATTERY_STATUS_H
#define RCT_DEVICE_BATTERY_STATUS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "i18n/Lang.h"

namespace batstatus {

// snprintf and not strlcpy/strncat: the header is compiled on the host too,
// where glibc has no strlcpy.
inline void set(char *dst, size_t cap, const char *src) {
  snprintf(dst, cap, "%s", src);
}

inline void append(char *dst, size_t cap, const char *src) {
  const size_t used = strlen(dst);
  if (used + 1 < cap) {
    snprintf(dst + used, cap - used, "%s", src);
  }
}

// Writes the decoded state of both words into out. batPower is positive while
// discharging (measured; see the note above).
inline void decode(uint32_t batStatus, uint32_t status2, float batPower,
                   char *out, size_t n) {
  const uint32_t shared = batStatus | status2; // same meaning in both words
  const bool balRun = (status2 & (1u << 8)) != 0 ||
                      (status2 == 0 && (batStatus & (1u << 11)) != 0);
  const bool balReq = (status2 & (1u << 11)) != 0;
  char state[40] = "";
  bool namesPhase = false; // Zustand nennt die Lade-/Entladerichtung selbst
  if (status2 & 1u) {
    set(state, sizeof(state), tr(T_D_ST_OFF));
  } else if (status2 & 6u) {
    set(state, sizeof(state), tr(T_D_ST_CONNECTING));
  } else if (shared & (1u << 3)) {
    set(state, sizeof(state), tr(T_D_ST_CALCHARGE));
    namesPhase = true;
  } else if (shared & (1u << 10)) {
    set(state, sizeof(state), tr(T_D_ST_CALDISCHARGE));
    namesPhase = true;
  } else if (balRun) {
    set(state, sizeof(state), tr(T_D_ST_BALANCING));
  } else if (shared & (1u << 9)) {
    set(state, sizeof(state), tr(T_D_ST_UNDERVOLT));
  } else if (batStatus & 1u) {
    set(state, sizeof(state), tr(T_D_ST_OFF));
  } else if (balReq) {
    set(state, sizeof(state), tr(T_D_ST_BALREQ));
  } else if (shared == 0) {
    set(state, sizeof(state), tr(T_D_ST_READY));
  } else {
    // Unbekannte Bits: nicht raten, der Rohwert steht darunter.
    snprintf(state, sizeof(state), tr(T_D_ST_RAW),
             (unsigned long)(status2 ? status2 : batStatus));
  }
  // Lade-/Entladerichtung aus der Leistung. Entfaellt, wenn der Zustand sie
  // bereits nennt - "Kalibrierung (Entladephase) (entlaedt)" waere doppelt.
  // p_acc_lp is positive while discharging (measured), so the comparison is
  // the other way round than one would guess from the register name.
  if (!namesPhase) {
    if (batPower > 50.0f) {
      append(state, sizeof(state), tr(T_D_ST_DISCHARGING));
    } else if (batPower < -50.0f) {
      append(state, sizeof(state), tr(T_D_ST_CHARGING));
    }
  }
  set(out, n, state);
}

} // namespace batstatus

#endif
