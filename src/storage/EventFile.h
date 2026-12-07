// One line of a device event file under /logs, both ends of the format.
//
// Header-only and free of Arduino and SD on purpose: the writer (sdlog worker)
// and the reader that seeds the dedupe keys after a reboot are the two ends,
// and they have to agree exactly - a row the parser cannot read is a row that
// is written again on the next boot. Like storage/CsvRow.h, the contract lives
// in one place so tools/eventfile_test can walk a row through the round trip.
//
// Columns: a readable local time first (for a human and for a spreadsheet),
// then the five words of the entry itself. Those five are the dedupe key: the
// device repeats its newest entries on every answer, so an entry is identified
// by type, start, end and both raw words, not by its position in the file.
//
// SPDX-License-Identifier: MIT
#ifndef RCT_STORAGE_EVENTFILE_H
#define RCT_STORAGE_EVENTFILE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "device/DeviceState.h"
#include "device/EventTime.h"

namespace eventfile {

// The file's first line, written when a month file is created and not on
// append.
inline const char kHeader[] = "time,type,start,end,value1,value2";

// Longest line the format can produce: 19 (time) + 3 + 3 + 10 + 10 + 10 plus
// five commas and the terminator is well below this.
inline constexpr size_t kLineCap = 96;

// How many keys of a month file are remembered in RAM. Only the newest ones
// matter: the device never offers anything outside its newest 40 entries, so
// an entry that can come back is always among the newest keys of its file.
inline constexpr int kKeysPerFile = 48;

inline bool same(const DeviceState::DeviceEvent &a,
                 const DeviceState::DeviceEvent &b) {
  return a.type == b.type && a.startUnix == b.startUnix &&
         a.endUnix == b.endUnix && a.value1 == b.value1 &&
         a.value2 == b.value2;
}

// "YYYYMM" from the entry's own clock, or "000000" when that clock was not set
// (the device wrote the entry before it had a time). One file for the latter,
// so those entries are kept instead of silently dropped.
inline void monthKey(uint32_t startUnix, char *out, size_t cap) {
  if (out == nullptr || cap == 0) {
    return;
  }
  out[0] = '\0';
  if (!eventtime::formatUnix(startUnix, "%Y%m", out, cap)) {
    snprintf(out, cap, "000000");
  }
}

// One formatted line. Returns the length snprintf would have written; a result
// >= cap means the line was truncated and must not be written.
inline int format(const DeviceState::DeviceEvent &e, char *out, size_t cap) {
  if (out == nullptr || cap == 0) {
    return 0;
  }
  char time[24];
  if (!eventtime::formatUnix(e.startUnix, "%Y-%m-%d %H:%M:%S", time,
                             sizeof(time))) {
    snprintf(time, sizeof(time), "%u", (unsigned)e.startUnix);
  }
  return snprintf(out, cap, "%s,%u,%u,%u,%lu,%lu", time, (unsigned)e.type,
                  (unsigned)e.startUnix, (unsigned)e.endUnix,
                  (unsigned long)e.value1, (unsigned long)e.value2);
}

// "time,type,start,end,value1,value2" -> the entry. False for the header line
// or a damaged row: the header's second column is the word "type" and does not
// parse as a number.
inline bool parse(const char *line, DeviceState::DeviceEvent *e) {
  if (line == nullptr || e == nullptr) {
    return false;
  }
  unsigned type = 0, start = 0, end = 0, value1 = 0, value2 = 0;
  if (sscanf(line, "%*[^,],%u,%u,%u,%u,%u", &type, &start, &end, &value1,
             &value2) != 5) {
    return false;
  }
  e->type = (uint8_t)type;
  e->startUnix = start;
  e->endUnix = end;
  e->value1 = value1;
  e->value2 = value2;
  return true;
}

} // namespace eventfile

#endif
