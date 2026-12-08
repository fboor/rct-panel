// Host test for the battery status decoder (src/device/BatteryStatus.h).
//
// The precedence between the two status words is the part that was wrong in
// the field: while the battery balanced, the service page said "Bereit",
// because only battery.bat_status was looked at and newer BMS versions stopped
// naming balancing there (python-rctclient issue 39). A test on the decoder
// cannot prove what a device sends - that needs the device - but it pins down
// what each bit combination of the two words is supposed to become, including
// the fallback for a device that never answers the newer word at all.
//
// The expected texts are taken from tr(), not typed out here: the wording
// belongs to the language tables (tools/i18n_test checks those), the decision
// belongs to this test.
//
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>

#include "device/BatteryStatus.h"

static int checks = 0;
static int failed = 0;

static void expect(uint32_t batStatus, uint32_t status2, float power,
                   const char *want, const char *what) {
  char out[128];
  batstatus::decode(batStatus, status2, power, out, sizeof(out));
  checks++;
  if (strcmp(out, want) != 0) {
    failed++;
    printf("FAIL  %s: \"%s\", erwartet \"%s\"\n", what, out, want);
  }
}

// One expected text, plus one appended: the decoder concatenates the charge
// direction, so the expectation has to be built the same way.
static const char *joined(const char *a, const char *b) {
  static char buf[96];
  snprintf(buf, sizeof(buf), "%s%s", a, b);
  return buf;
}

static void expectRaw(uint32_t status2, unsigned long value, const char *what) {
  char want[48];
  snprintf(want, sizeof(want), tr(T_D_ST_RAW), value);
  expect(0, status2, 0.0f, want, what);
}

int main() {
  // The two words empty: normal idle.
  expect(0, 0, 0.0f, tr(T_D_ST_READY), "beide Worte leer");

  // The state the field report was about: balancing is only in the new word.
  expect(0, 1u << 8, 0.0f, tr(T_D_ST_BALANCING), "status2 Bit 8 = Balancing");
  // Balancing required, not running.
  expect(0, 1u << 11, 0.0f, tr(T_D_ST_BALREQ),
         "status2 Bit 11 = Balancing noetig");
  // Running outranks required when both are set (issue 39: 2304).
  expect(0, (1u << 8) | (1u << 11), 0.0f, tr(T_D_ST_BALANCING),
         "Bit 8 und 11 = Balancing laeuft");

  // A device that does not answer status2 keeps the old reading: bit 11 of
  // bat_status used to be balancing.
  expect(1u << 11, 0, 0.0f, tr(T_D_ST_BALANCING),
         "altes Wort Bit 11 ohne status2");

  // Calibration bits are at the same position in both words and are taken
  // from either one, so an old device still shows the phase.
  expect(1u << 3, 0, 0.0f, tr(T_D_ST_CALCHARGE), "altes Wort Bit 3");
  expect(0, 1u << 10, 0.0f, tr(T_D_ST_CALDISCHARGE), "status2 Bit 10");
  expect(1u << 3, (1u << 3) | (1u << 8), 0.0f, tr(T_D_ST_CALCHARGE),
         "Kalibrierung nennt die Richtung selbst");

  // Disconnected / connecting only exist in the new word.
  expect(0, 1u << 0, 0.0f, tr(T_D_ST_OFF), "status2 Bit 0 = getrennt");
  expect(0, 1u << 1, 0.0f, tr(T_D_ST_CONNECTING), "status2 Bit 1");
  expect(0, 1u << 2, 0.0f, tr(T_D_ST_CONNECTING), "status2 Bit 2");

  // Undervoltage outranks balancing-required: the error is the news.
  expect(0, (1u << 9) | (1u << 11), 0.0f, tr(T_D_ST_UNDERVOLT),
         "Unterspannung vor Balancing noetig");

  // Direction from the power sign, only when the state does not name it.
  expect(0, 0, 200.0f, joined(tr(T_D_ST_READY), tr(T_D_ST_DISCHARGING)),
         "entlaedt bei +200 W");
  expect(0, 0, -200.0f, joined(tr(T_D_ST_READY), tr(T_D_ST_CHARGING)),
         "laedt bei -200 W");
  expect(0, 0, 8.0f, tr(T_D_ST_READY), "8 W ist keine Richtung");
  expect(0, 0, 12.0f, joined(tr(T_D_ST_READY), tr(T_D_ST_DISCHARGING)),
         "12 W ist Entladung");
  expect(0, 1u << 3, 200.0f, tr(T_D_ST_CALCHARGE),
         "Kalibrierung ohne Richtungszusatz");

  // Unknown bits are not guessed; the raw value of the word that carries them
  // is shown instead.
  expectRaw(1u << 16, 1u << 16, "unbekanntes Bit in status2");
  // Same for the old word when it is the only one that answered.
  {
    char want[48];
    snprintf(want, sizeof(want), tr(T_D_ST_RAW), 1UL << 12);
    expect(1u << 12, 0, 0.0f, want, "unbekanntes Bit im alten Wort");
  }

  // A short buffer must not overflow and must stay terminated.
  {
    struct {
      char before;
      char buf[8];
      char after;
    } s;
    memset(&s, 0x7F, sizeof(s));
    s.before = 'A';
    s.after = 'B';
    batstatus::decode(0, 0, -200.0f, s.buf, sizeof(s.buf));
    checks++;
    if (s.before != 'A' || s.after != 'B' || s.buf[sizeof(s.buf) - 1] != '\0') {
      failed++;
      printf("FAIL  kurzer Puffer: raeumt ueber die Grenze\n");
    }
  }

  printf("%d Pruefungen, %d Fehler\n", checks, failed);
  return failed == 0 ? 0 : 1;
}
