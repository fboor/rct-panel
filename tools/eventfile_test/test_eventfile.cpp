// Host test for the event file format (src/storage/EventFile.h).
//
// The two ends of this format are the writer on the card and the reader that
// seeds the dedupe keys after a reboot. If they disagree, every boot writes the
// entries again; if the key is too narrow, two different entries collapse into
// one. Both are checked here, not on the panel.
//
// Timestamps are tested in UTC so the expected month does not depend on the
// machine running the test.
//
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "storage/EventFile.h"

static int checks = 0;
static int failed = 0;

static void check(bool ok, const char *what) {
  checks++;
  if (!ok) {
    failed++;
    printf("FAIL  %s\n", what);
  }
}

static DeviceState::DeviceEvent make(uint8_t type, uint32_t start,
                                     uint32_t end, uint32_t v1, uint32_t v2) {
  DeviceState::DeviceEvent e;
  e.type = type;
  e.startUnix = start;
  e.endUnix = end;
  e.value1 = v1;
  e.value2 = v2;
  return e;
}

static void expectSame(const DeviceState::DeviceEvent &a,
                       const DeviceState::DeviceEvent &b, bool want,
                       const char *what) {
  check(eventfile::same(a, b) == want, what);
}

int main() {
  setenv("TZ", "UTC", 1);
  tzset();

  // Round trip: every field survives formatting and parsing. The values are
  // the largest the columns can carry, so a narrower field would show here.
  {
    const DeviceState::DeviceEvent in =
        make(0x82, 1794577820u, 4294967295u, 0xDEADBEEFu, 0xFFFFFFFFu);
    char line[eventfile::kLineCap];
    const int n = eventfile::format(in, line, sizeof(line));
    check(n > 0 && n < (int)sizeof(line), "worst-case line fits kLineCap");

    DeviceState::DeviceEvent out;
    const bool ok = eventfile::parse(line, &out);
    check(ok, "formatted line parses");
    if (ok) {
      expectSame(in, out, true, "round trip keeps all five words");
    }
  }

  // The header is not an entry: "type" is not a number.
  {
    DeviceState::DeviceEvent e;
    check(!eventfile::parse(eventfile::kHeader, &e), "header does not parse");
  }

  // Damaged rows are refused rather than read as a zero entry.
  {
    DeviceState::DeviceEvent e;
    check(!eventfile::parse("", &e), "empty line does not parse");
    check(!eventfile::parse("2026-12-07 14:00:00", &e),
          "line without columns does not parse");
    check(!eventfile::parse("2026-12-07 14:00:00,2,1", &e),
          "short line does not parse");
  }

  // A CRLF line, as println() writes it, parses from a NUL-terminated copy.
  {
    char line[eventfile::kLineCap];
    const DeviceState::DeviceEvent in =
        make(3, 1794577820u, 1794577890u, 0, 0);
    eventfile::format(in, line, sizeof(line));
    strncat(line, "\r", sizeof(line) - strlen(line) - 1);
    DeviceState::DeviceEvent out;
    check(eventfile::parse(line, &out), "CRLF line parses");
  }

  // Each of the five words is part of the key. A narrower key would merge two
  // entries the device keeps apart.
  {
    const DeviceState::DeviceEvent base =
        make(0x10, 1794577820u, 1794577890u, 1u, 2u);
    expectSame(base, base, true, "identical entries match");
    expectSame(base, make(0x11, base.startUnix, base.endUnix, 1, 2), false,
               "type is part of the key");
    expectSame(base, make(0x10, base.startUnix + 1, base.endUnix, 1, 2), false,
               "start is part of the key");
    expectSame(base, make(0x10, base.startUnix, base.endUnix + 1, 1, 2), false,
               "end is part of the key");
    expectSame(base, make(0x10, base.startUnix, base.endUnix, 2, 2), false,
               "value1 is part of the key");
    expectSame(base, make(0x10, base.startUnix, base.endUnix, 1, 3), false,
               "value2 is part of the key");
  }

  // The month comes from the entry, not from today, and a clock that was not
  // set gets its own file instead of losing the entry.
  {
    char key[8];
    eventfile::monthKey(1794577820u, key, sizeof(key)); // 2026-11-13 UTC
    check(strcmp(key, "202611") == 0, "month key from the entry's clock");
    eventfile::monthKey(0u, key, sizeof(key));
    check(strcmp(key, "000000") == 0, "unset clock gets its own file");
  }

  // An implausibly early timestamp is not turned into a 1970 month file.
  {
    char key[8];
    eventfile::monthKey(999999999u, key, sizeof(key));
    check(strcmp(key, "000000") == 0, "implausible time gets 000000");
  }

  printf("%d Pruefungen, %d Fehler\n", checks, failed);
  return failed == 0 ? 0 : 1;
}
