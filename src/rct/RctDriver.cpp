// RCT Power "Serial Communication Protocol" client (TCP).
//
// Direct port of the RctParser from the Energy2Shelly_ESP project -
// Apache License 2.0. See NOTICE for details and copyright.
//
// Protocol behaviour:
//   The device behaves like a shared bus: every connected client also sees the
//   frames of every other client. Frame order is therefore arbitrary. We treat
//   the connection as a stream:
//    - send one READ, consume its response, then send the next; accept RESPONSE
//      frames for any tracked OID and ignore everything else (CRC-damaged
//      frames, WRITEs, other clients' strings and responses). HA sends one READ
//      and waits for that exact answer, Tinkerforge has one pending
//      transaction; at most one request stays at the device, including while
//      it is silent,
//    - retry a window that comes back completely silent once, with the same
//      OID; only a second silent answer stops the poll. The app keeps an
//      unanswered parameter queued and asks it again 2 s later,
//    - never drop the connection because a frame does not match,
//    - keep the socket open between batches, as the app does: one connection,
//      closed only when it breaks - a failed write, a dead socket, a Wi-Fi
//      transition, three polls without any answer, or a changed configuration.
//      A half-open socket cannot pile up that way either, because every drop
//      is followed by a connect with a bounded timeout.
//    - the batch is split by cadence. HA's integration (0.14.2) reads 20 OIDs
//      every 30 s, 36 every 3 min and 13 every hour; the old 31-slot fast group
//      is now 21 live values at 10 s, 12 day counters and fault words at 30 s,
//      25 slower counters at 3 min and two strings at 1 h. Values that do not
//      change between polls keep their last good reading.
//
// SPDX-License-Identifier: Apache-2.0
#include <WiFi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../Diag.h"
#include "../device/BatteryStatus.h"
#include "../device/Device.h"
#include "../device/EventTime.h"
#include "../device/RctDriver.h"
#include "../device/Rules.h"
#include "../net/NetState.h"
#include "../storage/sdlog.h"
#include "RctCrc.h"
#include "RctEvents.h"
#include "RctFrame.h"

// How long the device may stay silent after the last frame of one window before
// that window is called done. 150 ms is enough for a frame on the local network
// (the emulator answers in single-digit milliseconds) and short enough that a
// silent OID does not cost the whole receive timeout. The real-device log showed
// ~2.3 s cycles: the old code waited the full 2000 ms whenever the device
// stopped between frames, because it only started the quiet timer on a byte in
// the same call.
#define RCT_QUIET_MS 150
// How many READs go out before the driver stops writing and reads the answers.
// HA uses one, Tinkerforge one pending transaction. One keeps that same limit
// here, even when HA and the other client are active on the shared bus.
#define RCT_READ_WINDOW 1
// Ceiling for one window's receive phase. A window whose READs are not answered
// ends here even if no byte ever arrived; the overall budget still applies.
#define RCT_WINDOW_WAIT_MS 800
// The 12 day counters and fault words follow HA's 30 s cadence. The 3 min and
// 1 h groups are HA's INFREQUENT and STATIC intervals.
#define RCT_MEDIUM_POLL_MS (30 * 1000)
#define RCT_SLOW_POLL_MS (3 * 60 * 1000)
#define RCT_STATIC_POLL_MS (60 * 60 * 1000)
// Bounded connect() so an unreachable host can not freeze the UI task for
// long; offline reconnects are throttled independently of the poll cadence.
#define RCT_CONNECT_TIMEOUT_MS 400  // hard ceiling for one frozen frame
#define RCT_CONNECT_RETRY_MS 5000   // dead host: retry often, stall briefly
// A device that stops answering does not close the socket, so no IO error
// arrives and the app's only reason to reconnect never happens. Three polls
// without a single answer are that case: drop the link, the next poll builds a
// new one. A poll that lost one window to a quiet phase still counts as an
// answer, so this does not fire on the device's normal phases.
#define RCT_SILENT_POLLS_BEFORE_RECONNECT 3

// Longest gap the S0 energy integration bridges. The fast group is polled every
// RCT_POLL_MS (10 s), so a normal step is 10 s. A much longer one means the
// device was not answering and the samples in between do not exist - averaging
// across such a gap would credit the generator with energy nobody measured.
#define RCT_S0_MAX_STEP_MS 30000

// The event log, when the web page asks for it: the panel writes the query
// timestamp to the object id and then reads it, and the device answers the read
// with the table. Measured on the 7-inch panel's device: 0.36 s after the pair,
// 2304 bytes for 115 rows - the write alone answered only after 2.5 s and not
// reliably, so the two frames go out together (the order the app sends them).
//
// Whether the device answers at all is a coin flip, and that is the reason this
// is not a one-shot request. Measured on the same device, one pair per round,
// read-only apart from the query timestamp: 13 single asks produced the table 5
// times; re-asking after 4 s without an answer produced it in 4 of 5 rounds, on
// the second or third ask, and 0.6 s after the ask that was finally answered.
// The device does not answer slowly, it answers in phases. The app handles the
// same fact by keeping the parameter pending and re-requesting it every 2-3 s
// (ClientThread.k(): a pending parameter whose last request is older than
// 2000/3000 ms is returned from the queue again).
//
// The panel cannot copy that cadence - one ask per poll, so 10 s apart, because
// the poll is the only place frames go out and the wait has to stay inside its
// budget (4 s, Device.cpp) or the panel freezes. RCT_EVENT_MAX_ASKS asks thus
// span two polls; RCT_EVENT_WAIT_MS is only how long one poll holds the receive
// window open for the answer. RCT_EVENT_QUIET_MS is what keeps RCT_QUIET_MS
// (150 ms) from calling the 0.36 s pause a silence and ending the poll before
// the table arrives.
#define RCT_EVENT_WAIT_MS 2000     // give up on the table after this
#define RCT_EVENT_QUIET_MS 1000    // per-frame wait while the table is expected
#define RCT_EVENT_REQ_TTL_MS 60000 // a request older than this is dropped
#define RCT_EVENT_MAX_ASKS 3       // asks per button press, then stop asking
// The panel fetches the device's event log by itself, once an hour, so the
// month files grow without anyone opening the web page. The first fetch goes
// out with the first poll that got data, and the log is then written once per
// new entry (src/storage/sdlog.cpp).
#define RCT_EVENT_FETCH_MS (60 * 60 * 1000)

// The link, handed over by Device.cpp. Set in begin(); a poll without one would
// be a wiring bug rather than a runtime condition.
static DeviceTransport *s_link = nullptr;
static DeviceConfig s_cfg;
// Zero means "not asked yet", so the first poll fetches every group even when
// millis() is still below the 30 s / 3 min / 60 min intervals.
static uint32_t s_lastConnectAtt = 0;
static uint32_t s_lastMediumPoll = 0;
static uint32_t s_lastSlowPoll = 0;
static uint32_t s_lastStaticPoll = 0;
static uint64_t s_seenMask = 0;   // slots answered since begin()
static bool s_energyLogged = false;
static bool s_infoLogged = false;
// One poll at a time. devicePoll() is called from loop() like the web server and
// the settings save, so this is not a mutex between tasks: it is the same rule
// HA's Lock expresses for its several coordinators, kept here so a second entry
// (a web callback during a blocked receive, a future timer) cannot open another
// session while this one still owns the device's single listening socket. It
// does not make a silent device answer; the close on every exit does that.
static bool s_pollInProgress = false;

// ---------------------------------------------------------------------------
// Protocol helpers
// ---------------------------------------------------------------------------

// The checksum of a frame, in its own header so the check values can be
// verified on the build machine (tools/crc_test).
static inline uint16_t rctCrc16(const uint8_t *data, size_t len) {
  return rctcrc::compute(data, len);
}

// Build and send a READ frame for an OID.
static bool rctSendRead(uint32_t oid) {
  uint8_t frame[8];
  frame[0] = 0x01; // READ
  frame[1] = 0x04; // length: 4 OID bytes
  frame[2] = (uint8_t)(oid >> 24);
  frame[3] = (uint8_t)(oid >> 16);
  frame[4] = (uint8_t)(oid >> 8);
  frame[5] = (uint8_t)(oid);

  uint16_t crc = rctCrc16(frame, 6);
  frame[6] = (uint8_t)(crc >> 8);
  frame[7] = (uint8_t)(crc & 0xFF);

  uint8_t out[18]; // 2b + 8 bytes, each possibly escaped by 0x2d
  size_t oi = 0;
  out[oi++] = 0x2b;
  for (size_t i = 0; i < sizeof(frame); i++) {
    if (frame[i] == 0x2b || frame[i] == 0x2d) {
      out[oi++] = 0x2d;
    }
    out[oi++] = frame[i];
  }
  return s_link->write(out, oi) == oi;
}

// Build and send a WRITE frame: one object id and one four-byte value. This is
// the frame the app sends to set the event log's window (ClientThread.v); the
// panel wrote nothing to the device before, so this is the only place it does.
// A WRITE is answered with the same shape as a READ (0x05 or 0x06 with the
// value echoed back), which the poll ignores unless it is the table.
static bool rctSendWrite(uint32_t oid, uint32_t value) {
  uint8_t frame[12];
  frame[0] = 0x02; // WRITE
  frame[1] = 0x08; // length: 4 OID bytes + 4 value bytes
  frame[2] = (uint8_t)(oid >> 24);
  frame[3] = (uint8_t)(oid >> 16);
  frame[4] = (uint8_t)(oid >> 8);
  frame[5] = (uint8_t)(oid);
  frame[6] = (uint8_t)(value >> 24);
  frame[7] = (uint8_t)(value >> 16);
  frame[8] = (uint8_t)(value >> 8);
  frame[9] = (uint8_t)(value);

  uint16_t crc = rctCrc16(frame, 10);
  frame[10] = (uint8_t)(crc >> 8);
  frame[11] = (uint8_t)(crc & 0xFF);

  uint8_t out[26]; // 2b + 12 bytes, each possibly escaped by 0x2d
  size_t oi = 0;
  out[oi++] = 0x2b;
  for (size_t i = 0; i < sizeof(frame); i++) {
    if (frame[i] == 0x2b || frame[i] == 0x2d) {
      out[oi++] = 0x2d;
    }
    out[oi++] = frame[i];
  }
  return s_link->write(out, oi) == oi;
}

// Receive buffer and the state machine that fills it (src/rct/RctFrame.h).
//
// 128 bytes fitted the largest frames the panel asked for - the device name and
// the version string - and the frames of other clients on the shared bus were
// simply not looked at. That is no longer true: when a client on the bus asks
// the device for its event log, the answer is a LONG_RESPONSE with a two-byte
// length and a payload of up to a few kilobytes, and every client sees it. 4kB
// take 204 entries, which is more than one answer holds in practice; a frame
// that does not fit is dropped with a line in the log, because swallowing the
// rest of it silently would look like a device that stopped answering.
#define RCT_RX_BUF_SIZE 4096
static uint8_t rctRxBuf[RCT_RX_BUF_SIZE];
static rctframe::Receiver rctRx(rctRxBuf, RCT_RX_BUF_SIZE);

// The device's event log. It is mostly read from the bus: whenever another
// client (the app) asks for it, every client sees the answer and this table
// decodes it. Since the web page has a button, the panel also asks for it
// itself - see rctPoll() and RctDriver::requestEventLog.
static rctevents::Table rctEventLog;

// A request for the event log, set in the web task and consumed by the poll.
// The web handlers and the poll run in the same task (the loop task, which is
// also LVGL's), so a plain flag pair is enough - no lock, no queue. The
// timestamp is for the age check: a request that could not be sent because the
// device was down is dropped rather than fired minutes later, when nobody is
// waiting for the answer any more.
static bool s_eventRequest = false;
static uint32_t s_eventRequestAt = 0;
// How many of this press's asks have gone out. Re-armed requests (the poll
// below, when the device ignored one) share s_eventRequestAt - the age of the
// press, not of the last ask - so the 60 s check ends the whole chain instead
// of restarting it.
static uint8_t s_eventAsks = 0;
// True from the moment the pair went out until the table arrives or the window
// is over; while it is true the receive loop keeps its wider window open.
static bool s_eventPending = false;
static uint32_t s_eventWaitUntil = 0;
// When the panel itself next asks for the table. Zero at boot: the first poll
// that got data fetches right away, then once an hour.
static uint32_t s_nextEventFetchMs = 0;

// True while the answer to our own request is still worth waiting for.
static bool rctEventWaiting() {
  return s_eventPending && (int32_t)(millis() - s_eventWaitUntil) < 0;
}

// Collecting a cycle means sitting in rctReceiveFrame() while the device
// answers, and LVGL runs in the same FreeRTOS task as this file - without a way
// to render in between, the panel stands still for as long as the wait lasts.
// Call deviceYieldHook() directly: Device.cpp's hook already checks whether
// anything is installed. A second, private pointer here stayed null forever
// and made the loop take delay(1) instead of rendering.

enum RCT_RX : int { RCT_RX_OK = 0, RCT_RX_TIMEOUT, RCT_RX_CRC };

// Timestamp of the last byte fed to the receiver, across calls. A window starts
// with rctResetRxClock(); every frame in it moves the clock, so silence between
// two frames ends the window after quietMs. The old version kept this timestamp
// inside one call: when the device answered a frame and then stopped, the next
// call saw no byte at all and waited the full 2000 ms. That is the 2 s the panel
// froze on every poll with an incomplete answer set.
static uint32_t s_lastRxByteMs = 0;
static bool s_rxDropReported = false;
static void rctResetRxClock() {
  s_lastRxByteMs = 0;
  s_rxDropReported = false;
  rctRx.reset(); // no frame spans two windows
}

// Wait for and validate one response frame. Returns RCT_RX_OK on success,
// RCT_RX_TIMEOUT when no frame arrived within maxWaitMs (the caller can ask the
// transport whether the peer is still there to see whether it closed the
// connection) and RCT_RX_CRC when a frame arrived but its checksum does not
// match. Resets the receive state in all cases.
//
// quietMs is the shorter window that applies once the device has answered
// something in this window and then stopped sending; 0 disables it.
static int rctReceiveFrame(uint8_t &command, uint32_t &oid,
                           const uint8_t *&payload, size_t &payloadLen,
                           uint32_t quietMs, uint32_t maxWaitMs) {
  unsigned long startMillisHere = millis();
  bool gotAny = false;
  if (quietMs > 0 && s_lastRxByteMs != 0 &&
      (int32_t)(millis() - s_lastRxByteMs) >= (int32_t)quietMs) {
    rctRx.reset();
    return RCT_RX_TIMEOUT;
  }
  while (millis() - startMillisHere < maxWaitMs) {
    while (s_link->available()) {
      rctRx.feed((uint8_t)s_link->read());
      gotAny = true;
      s_lastRxByteMs = millis();
      // A frame the buffer cannot hold is worth one line - with its length,
      // because "it did not fit" alone sends you looking for a size nobody
      // wrote down. Once per drop, not once per byte: the status stays kTooLong
      // until the next start token.
      if (rctRx.status() == rctframe::kTooLong && !s_rxDropReported) {
        s_rxDropReported = true;
        Serial.printf("RCT: Rahmen zu lang fuer den Puffer (Befehl 0x%02x, "
                      "%u Byte Inhalt) - verworfen\n",
                      (unsigned)rctRx.droppedCommand(),
                      (unsigned)rctRx.droppedLength());
      }
      if (rctRx.complete()) {
        break;
      }
    }
    if (rctRx.complete()) {
      break;
    }
    if (!s_link->peerOpen()) {
      rctRx.reset();
      return RCT_RX_TIMEOUT;
    }
    if (quietMs > 0 && gotAny &&
        (int32_t)(millis() - s_lastRxByteMs) >= (int32_t)quietMs) {
      rctRx.reset();
      return RCT_RX_TIMEOUT;
    }
    deviceYieldHook(); // keep the panel rendering while we wait for the frame
    delay(1);          // and do not spin at 100% when the hook is cheap
  }

  if (!rctRx.complete()) {
    rctRx.reset();
    return RCT_RX_TIMEOUT;
  }

  if (!rctRx.crcOk()) {
    Serial.println("RCT: CRC mismatch, skipping frame");
    rctRx.reset();
    return RCT_RX_CRC;
  }

  command = rctRx.command();
  oid = rctRx.oid();
  payload = rctRx.payload();
  payloadLen = rctRx.payloadLen();

  s_rxDropReported = false;
  rctRx.reset();

  return RCT_RX_OK;
}

// Decode a big-endian 4-byte IEEE-754 float (reference: rctclient.decode_value).
static float rctDecodeFloat(const uint8_t *p) {
  uint32_t i = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
               ((uint32_t)p[2] << 8) | p[3];
  float f;
  memcpy(&f, &i, sizeof(f));
  return f;
}

// Decode a big-endian integer payload. The response width depends on the
// object's storage type: FLOAT/INT32/UINT32 reply with 4 bytes, UINT16 (e.g.
// prim_sm.island_flag) with 2 bytes.
static uint32_t rctDecodeInt(const uint8_t *p, size_t n) {
  uint32_t v = 0;
  for (size_t i = 0; i < n && i < 4; i++) {
    v = (v << 8) | p[i];
  }
  return v;
}

// ---------------------------------------------------------------------------
// The event log: into the snapshot, and into the serial log
// ---------------------------------------------------------------------------

// What the rest of the firmware reads. The web interface may not reach into a
// driver (src/device/Device.h), so the decoded table is copied into the
// snapshot - it changes only when another client asks the device, which is
// rare, and forty entries are 800 bytes.
//
// Called where the frame is decoded, not in the publish block at the end of the
// poll: the publish block is skipped while the device has not answered anything
// else, and an event table that arrived anyway is still worth showing.
static void rctPublishEvents() {
  DeviceState &s = deviceStateMutable();
  s.eventQueryUnix = rctEventLog.queryUnix();
  const size_t n = rctEventLog.size();
  s.eventCount = (int)n;
  for (size_t i = 0; i < n; i++) {
    const rctevents::Entry &e = rctEventLog.at(i);
    DeviceState::DeviceEvent &d = s.events[i];
    d.type = e.type;
    d.startUnix = e.startUnix;
    d.endUnix = e.endUnix;
    d.value1 = e.value1;
    d.value2 = e.value2;
  }
  // Keep the newest table on the card as well (src/storage/sdlog.cpp): the
  // worker writes only what the month files do not hold yet, so an answer to
  // another client's ask is not lost just because nobody opened the page.
  sdLogEvents(s.events, s.eventCount);
}

// The device's own clock is the one these timestamps come from, so they are
// printed as local time - the same way the calibration date and the log files
// are (src/gui/GuiApp.cpp, src/storage/sdlog.cpp). A timestamp the panel cannot
// turn into a date is printed as a number: something is better than a guess.
static void rctFormatUnixTime(uint32_t unixSeconds, char *out, size_t cap) {
  if (!eventtime::formatUnix(unixSeconds, "%Y-%m-%d %H:%M:%S", out, cap)) {
    snprintf(out, cap, "%u", (unsigned)unixSeconds);
  }
}

// One line for the table, and the entries under it when the page brought
// something new. A client that asks for the same day twice sends the same
// entries again: the summary says so, and repeating forty lines that said the
// same thing ten seconds ago would make the log unreadable.
static void rctLogEvents(size_t added, size_t payloadLen) {
  Serial.printf("RCT: Ereignislog - %u Eintraege (%u Byte Antwort, %u neu, "
                "%u Seiten bisher)\n",
                (unsigned)rctEventLog.size(), (unsigned)payloadLen,
                (unsigned)added, (unsigned)rctEventLog.pages());
  if (added == 0) {
    return;
  }
  char fenster[24];
  rctFormatUnixTime(rctEventLog.queryUnix(), fenster, sizeof(fenster));
  Serial.printf("RCT:   Abgefragt bis %s\n", fenster);
  for (size_t i = 0; i < rctEventLog.size(); i++) {
    const rctevents::Entry &e = rctEventLog.at(i);
    char zeit[24];
    char dauer[16];
    rctFormatUnixTime(e.startUnix, zeit, sizeof(zeit));
    eventtime::formatDuration(e.startUnix, e.endUnix, dauer, sizeof(dauer));
    Serial.printf("RCT:   %s Typ 0x%02x Dauer %s Wort2 0x%08x Wort3 0x%08x\n",
                  zeit, (unsigned)e.type, dauer, (unsigned)e.value1,
                  (unsigned)e.value2);
  }
}

// ---------------------------------------------------------------------------
// Values we track. Slot order groups contiguous slices so the publish step
// can memcpy whole arrays.
// ---------------------------------------------------------------------------
enum RCT_SLOT {
  RCT_SLOT_P0 = 0, // g_sync.p_ac_sc[0]      grid power L1 [W]
  RCT_SLOT_P1,     // g_sync.p_ac_sc[1]      grid power L2 [W]
  RCT_SLOT_P2,     // g_sync.p_ac_sc[2]      grid power L3 [W]
  RCT_SLOT_PGRIDSUM, // g_sync.p_ac_grid_sum_lp  grid exchange total [W], + = Bezug
  RCT_SLOT_EFEED,  // energy.e_grid_feed_total raw, already Wh
  RCT_SLOT_ELOAD,  // energy.e_grid_load_total raw, already Wh
  RCT_SLOT_V0,     // rb485.u_l_grid[0]      grid voltage L1 [V]
  RCT_SLOT_V1,     // rb485.u_l_grid[1]      grid voltage L2 [V]
  RCT_SLOT_V2,     // rb485.u_l_grid[2]      grid voltage L3 [V]
  RCT_SLOT_F0,     // rb485.f_grid[0]        grid frequency L1 [Hz]
  RCT_SLOT_F1,     // rb485.f_grid[1]        grid frequency L2 [Hz]
  RCT_SLOT_F2,     // rb485.f_grid[2]        grid frequency L3 [Hz]
  RCT_SLOT_L0,     // g_sync.p_ac_load[0]    household load L1 [W]
  RCT_SLOT_L1,     // g_sync.p_ac_load[1]    household load L2 [W]
  RCT_SLOT_L2,     // g_sync.p_ac_load[2]    household load L3 [W]
  RCT_SLOT_PV0,    // dc_conv.dc_conv_struct[0].p_dc_lp  solar generator A [W]
  RCT_SLOT_PV1,    // dc_conv.dc_conv_struct[1].p_dc_lp  solar generator B [W]
  RCT_SLOT_S0,     // io_board.s0_external_power           S0 meter power [W]
  RCT_SLOT_SOC,    // battery.soc  [%]
  RCT_SLOT_IBAT,   // battery.current [A]
  RCT_SLOT_UBAT,   // battery.voltage [V]
  RCT_SLOT_PBAT,   // g_sync.p_acc_lp battery power [W], + = charge
  RCT_SLOT_DC0,    // energy.e_dc_day[0]        solar generator A day [Wh]
  RCT_SLOT_DC1,    // energy.e_dc_day[1]        solar generator B day [Wh]
  RCT_SLOT_ELOADDAY, // energy.e_load_day       household day [Wh]
  RCT_SLOT_EFEEDDAY, // energy.e_grid_feed_day  feed-in day [Wh]
  RCT_SLOT_EGRIDLOADDAY, // energy.e_grid_load_day grid draw day [Wh]
  // "Energie" page: month / year / lifetime accumulators. They are static
  // counters, but they ride along in the fast group so the page never shows a
  // gap right after a period switch.
  RCT_SLOT_DCMONTH0, // energy.e_dc_month[0]  solar generator A month [Wh]
  RCT_SLOT_DCMONTH1, // energy.e_dc_month[1]  solar generator B month [Wh]
  RCT_SLOT_DCYEAR0,  // energy.e_dc_year[0]   solar generator A year [Wh]
  RCT_SLOT_DCYEAR1,  // energy.e_dc_year[1]   solar generator B year [Wh]
  RCT_SLOT_DCTOTAL0, // energy.e_dc_total[0]  solar generator A lifetime [Wh]
  RCT_SLOT_DCTOTAL1, // energy.e_dc_total[1]  solar generator B lifetime [Wh]
  RCT_SLOT_LOADMONTH, // energy.e_load_month  household month [Wh]
  RCT_SLOT_LOADYEAR,  // energy.e_load_year   household year [Wh]
  RCT_SLOT_LOADTOTAL, // energy.e_load_total  household lifetime [Wh]
  RCT_SLOT_FEEDMONTH, // energy.e_grid_feed_month  feed-in month [Wh]
  RCT_SLOT_FEEDYEAR,  // energy.e_grid_feed_year   feed-in year [Wh]
  RCT_SLOT_GRIDMONTH, // energy.e_grid_load_month grid draw month [Wh]
  RCT_SLOT_GRIDYEAR,  // energy.e_grid_load_year  grid draw year [Wh]
  // External energy (the S0 generator), the device's own counters. The _sum
  // variants are asked for: the registry lists both e_ext_* and e_ext_*_sum
  // (e.g. e_ext_day_sum, idx 43), and the sum is the one that aggregates the
  // S0 inputs rather than a single channel. Both are polled and logged raw so
  // the difference is measurable instead of assumed.
  RCT_SLOT_EXTDAY,   // energy.e_ext_day_sum      external day [Wh]
  RCT_SLOT_EXTMONTH, // energy.e_ext_month_sum    external month [Wh]
  RCT_SLOT_EXTYEAR,  // energy.e_ext_year_sum     external year [Wh]
  RCT_SLOT_EXTTOTAL, // energy.e_ext_total_sum    external lifetime [Wh]
  RCT_SLOT_EXTDAYP,  // energy.e_ext_day          external day, unsummed [Wh]
  RCT_SLOT_EXTMONP,  // energy.e_ext_month        external month, unsummed [Wh]
  // Service page (fast group): battery status + fault bitfields.
  RCT_SLOT_BATSTATUS,  // battery.bat_status      status bitfield (INT32)
  RCT_SLOT_FLT0,       // fault[0].flt            fault bits  0-31 (UINT32)
  RCT_SLOT_FLT1,       // fault[1].flt            fault bits 32-63 (UINT32)
  RCT_SLOT_FLT2,       // fault[2].flt            fault bits 64-95 (UINT32)
  RCT_SLOT_FLT3,       // fault[3].flt            fault bits 96-127 (UINT32)
  RCT_SLOT_BATSTATUS2, // battery.status2         extra status bitfield (INT32)
  // Device info group: name / software version / temperatures / calibration
  // date / cycles / SOH / island flag. RCT_SLOT_DEVNAME also marks the
  // boundary between the fast and the info poll groups.
  RCT_SLOT_DEVNAME, // android_description        device name (STRING)
  RCT_SLOT_SVN,     // svnversion                 control software version (STRING)
  RCT_SLOT_CORET,   // db.core_temp               core temperature [°C]
  RCT_SLOT_BTEMP,   // battery.temperature        battery temperature [°C]
  RCT_SLOT_HTEMP,   // db.temp1                   heat sink temperature [°C]
  RCT_SLOT_CALIB,   // power_mng.bat_next_calib_date  next calibration [unix s]
  RCT_SLOT_CYCLES,  // battery.cycles             charge/discharge cycles
  RCT_SLOT_SOH,     // battery.soh                state of health [%]
  RCT_SLOT_ISLAND,  // prim_sm.island_flag        island mode flag (UINT16)
  RCT_NUM_SLOTS
};

// Object IDs (registry: https://rctclient.readthedocs.io/en/latest/)
static const uint32_t rctOids[RCT_NUM_SLOTS] = {
    0x27BE51D9, // grid power L1 (W)
    0xF5584F90, // grid power L2 (W)
    0xB221BCFA, // grid power L3 (W)
    0x91617C58, // grid exchange total (W), + = grid import
    0x44D4C533, // e_grid_feed_total  lifetime feed-in energy (Wh)
    0x62FBE7DC, // e_grid_load_total  lifetime grid draw energy (Wh)
    0x93F976AB, // grid voltage L1 (V)
    0x7A9091EA, // grid voltage L2 (V)
    0x21EE7CBB, // grid voltage L3 (V)
    0x9558AD8A, // grid frequency L1 (Hz)
    0xFAE429C5, // grid frequency L2 (Hz)
    0x0104EB6A, // grid frequency L3 (Hz)
    0x3A39CA2,  // household load L1 (W)
    0x2788928C, // household load L2 (W)
    0xF0B436DD, // household load L3 (W)
    0xDB11855B, // solar generator A power (W)
    0xCB5D21B,  // solar generator B power (W)
    0xE96F1844, // S0 meter external power (W)
    0x959930BF, // battery SOC (%)
    0x21961B58, // battery current (A)
    0x65EED11B, // battery voltage (V)
    0x400F015B, // battery power (W), positive = charging
    0x2AE703F2, // solar generator A day energy (Wh)
    0xFBF3CE97, // solar generator B day energy (Wh)
    0x2F3C1D7D, // household day energy (Wh)
    0x3C87C4F5, // day energy grid feed-in (Wh)
    0x867DEF7D, // day energy grid load (Wh)
    0x81AE960B, // solar generator A month energy (Wh)
    0x7AB9B045, // solar generator B month energy (Wh)
    0xAF64D0FE, // solar generator A year energy (Wh)
    0xBD55D796, // solar generator B year energy (Wh)
    0xFC724A9E, // solar generator A lifetime energy (Wh)
    0x68EEFD3D, // solar generator B lifetime energy (Wh)
    0xF0BE6429, // household month energy (Wh)
    0xC7D3B479, // household year energy (Wh)
    0xEFF4B537, // household lifetime energy (Wh)
    0x65B624AB, // grid feed-in month energy (Wh)
    0x26EFFC2F, // grid feed-in year energy (Wh)
    0x126ABC86, // grid load month energy (Wh)
    0xDE17F021, // grid load year energy (Wh)
    0xC588B75,  // external day energy, summed S0 inputs (Wh)
    0x6FF4BD55, // external month energy, summed S0 inputs (Wh)
    0x3A9D2680, // external year energy, summed S0 inputs (Wh)
    0xF28E2E1,  // external lifetime energy, summed S0 inputs (Wh)
    0xB9A026F9, // external day energy, unsummed (Wh)
    0x31A6110,  // external month energy, unsummed (Wh)
    0x70A2AF4F, // battery status bitfield (INT32)
    0x37F9D5CA, // fault[0].flt  fault bits 0-31 (UINT32)
    0x234B4736, // fault[1].flt  fault bits 32-63 (UINT32)
    0x3B7FCD47, // fault[2].flt  fault bits 64-95 (UINT32)
    0x7F813D73, // fault[3].flt  fault bits 96-127 (UINT32)
    0x0DE3D20D, // battery extra status bitfield battery.status2 (INT32)
    0xEBC62737, // device name (string)
    0xDDD1C2D0, // control software version (string)
    0xC24E85D0, // core temperature (°C)
    0x902AFAFB, // battery temperature (°C)
    0xF79D41D9, // heat sink temperature (°C)
    0xB6623608, // next battery calibration (unix time)
    0xC0DF2978, // battery cycles
    0x381B8BF9, // battery SOH (%)
    0x3623D82A, // island mode flag
};

static int rctSlotForOid(uint32_t oid) {
  for (int i = 0; i < RCT_NUM_SLOTS; i++) {
    if (rctOids[i] == oid) {
      return i;
    }
  }
  return -1;
}

// Which cadence a slot belongs to. HA's split is the reference: powers, phases,
// currents and the island flag are live (10 s here, 30 s there); day counters
// and fault words follow at 30 s; month/year/lifetime counters and battery
// metadata are INFREQUENT (3 min); name and version are STATIC (1 h). The 12
// medium slots used to ride along in the 31-slot fast burst, which is exactly
// the burst the device started ignoring after a few rounds.
enum RctPollGroup : uint8_t {
  RCT_GROUP_FAST,
  RCT_GROUP_MEDIUM,
  RCT_GROUP_SLOW,
  RCT_GROUP_STATIC
};

static RctPollGroup rctGroupOf(int slot) {
  if (slot == RCT_SLOT_DEVNAME || slot == RCT_SLOT_SVN) {
    return RCT_GROUP_STATIC;
  }
  if ((slot >= RCT_SLOT_P0 && slot <= RCT_SLOT_PGRIDSUM) ||
      (slot >= RCT_SLOT_V0 && slot <= RCT_SLOT_PBAT) ||
      slot == RCT_SLOT_ISLAND) {
    return RCT_GROUP_FAST;
  }
  if (slot == RCT_SLOT_EFEED || slot == RCT_SLOT_ELOAD ||
      (slot >= RCT_SLOT_DC0 && slot <= RCT_SLOT_EGRIDLOADDAY) ||
      (slot >= RCT_SLOT_BATSTATUS && slot <= RCT_SLOT_BATSTATUS2)) {
    return RCT_GROUP_MEDIUM;
  }
  return RCT_GROUP_SLOW;
}

// Every counter the "Energie" page prints. Used only for the one-time bring-up
// log, which has to prove that all of them answered once before it claims the
// page's numbers are real.
static bool rctIsEnergySlot(int slot) {
  return slot == RCT_SLOT_EFEED || slot == RCT_SLOT_ELOAD ||
         (slot >= RCT_SLOT_DC0 && slot <= RCT_SLOT_EGRIDLOADDAY) ||
         (slot >= RCT_SLOT_DCMONTH0 && slot <= RCT_SLOT_EXTMONP);
}

// How each tracked object is decoded. The first RCT_SLOT_DEVNAME slots are
// all plain FLOAT grid/phase values; the slow device-info group is a mix.
enum RCT_DTYPE : uint8_t { RCT_DT_FLOAT = 0, RCT_DT_INT, RCT_DT_STRING };

static uint8_t rctTypeOf(int slot) {
  // Non-float fast-group slots: battery status + fault bitfields decode as
  // raw integers (exact 32-bit values; float would lose bits above 2^24).
  if (slot >= RCT_SLOT_BATSTATUS && slot <= RCT_SLOT_BATSTATUS2) {
    return RCT_DT_INT;
  }
  if (slot < RCT_SLOT_DEVNAME) {
    return RCT_DT_FLOAT;
  }
  static const uint8_t t[RCT_NUM_SLOTS - RCT_SLOT_DEVNAME] = {
      RCT_DT_STRING, // RCT_SLOT_DEVNAME
      RCT_DT_STRING, // RCT_SLOT_SVN
      RCT_DT_FLOAT,  // RCT_SLOT_CORET
      RCT_DT_FLOAT,  // RCT_SLOT_BTEMP
      RCT_DT_FLOAT,  // RCT_SLOT_HTEMP
      RCT_DT_INT,    // RCT_SLOT_CALIB  (UINT32)
      RCT_DT_INT,    // RCT_SLOT_CYCLES (INT32)
      RCT_DT_FLOAT,  // RCT_SLOT_SOH
      RCT_DT_INT,    // RCT_SLOT_ISLAND (UINT16)
  };
  return t[slot - RCT_SLOT_DEVNAME];
}

// String responses are NUL-terminated ASCII blobs; mirror rctclient's decode
// (cut at the first NUL) and truncate to the snapshot buffer.
#define RCT_STR_MAX 48
static char rctDevName[RCT_STR_MAX] = {0};
static char rctFwVersion[RCT_STR_MAX] = {0};

static void rctDecodeString(const uint8_t *p, size_t n, char *dst) {
  size_t c = 0;
  while (c < n && c < RCT_STR_MAX - 1 && p[c] != 0x00) {
    dst[c] = (char)p[c];
    c++;
  }
  dst[c] = '\0';
}

// No EXTENSION frame (0x2b 0x3c 0xe1) and no drain after connect. HA and
// Tinkerforge talk to this device with plain READs and work; during a
// three-minute silent phase the panel was the only client still sending that
// extra frame and six READs at once. The receiver is reset at each window, so
// bytes from another client cannot line up with our next READ.

// Drop the link so the next poll opens a new one. Not called after a
// successful batch any more: the socket stays open between polls, as in the
// app, which keeps one connection and closes it only when it breaks. It is
// called when the link is unusable (failed write, closed peer, Wi-Fi
// transition, three silent polls) and by begin() when the address changes.
static void rctDropLink() {
  if (s_link != nullptr) {
    s_link->close();
  }
}

// The driver's own handle on the state. Everything outside src/rct/ reads it
// through dev; only a driver writes it, and only from the task that
// also runs LVGL - which is why this is a reference and not a copy.
static DeviceState &dev = deviceStateMutable();

// A Wi-Fi transition invalidates the socket even when lwIP still calls it
// connected: the interface went down and up, or the local address changed
// while it was away. The app closes its socket on the first IO error; on the
// ESP32 the Wi-Fi state is the earlier and more reliable signal. The counter
// is bumped outside this file too (main.cpp samples at 1 Hz), so a drop that
// happened between two polls is seen here as well. The first sample after boot
// counts as a transition and closes a link that does not exist.
static uint32_t s_wifiGeneration = 0;
static void rctWatchWifi() {
  netWatchLink(true);
  const uint32_t generation = netLinkGeneration();
  if (generation == s_wifiGeneration) {
    return;
  }
  s_wifiGeneration = generation;
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("RCT: WLAN getrennt, Verbindung verworfen"));
  }
  // Both directions drop the socket: after a reconnect the link is a different
  // network to the one the socket was opened on.
  rctDropLink();
  dev.connected = false;
}

// Polls in a row that ended without a single answer. See
// RCT_SILENT_POLLS_BEFORE_RECONNECT.
static uint8_t s_silentPolls = 0;

// One-time note when the current sign had to be flipped, so the reconciliation
// is visible in the log instead of being a silent guess.
static bool rctCurrentFlipLogged = false;

// Last-good values, kept between polls. A slot whose READ went out but was not
// answered keeps the value from the previous poll; the page never shows a zero
// because one OID of a burst was lost.
static float rctCur[RCT_NUM_SLOTS];
static uint32_t rctRaw[RCT_NUM_SLOTS]; // exact ints (calib ts, island ...)

// Decode one frame into those slots and, when it is one, the event table. Every
// receive phase calls this, so an answer that arrives in a later window - or
// while the panel is waiting for the event table - still counts.
static void rctConsumeFrame(uint8_t command, uint32_t respOid,
                            const uint8_t *payload, size_t payloadLen,
                            uint64_t &answeredMask, uint64_t &freshMask) {
  if (command == 0x05) {
    const int slot = rctSlotForOid(respOid);
    if (slot >= 0) {
      switch (rctTypeOf(slot)) {
        case RCT_DT_STRING:
          rctDecodeString(payload, payloadLen,
                          slot == RCT_SLOT_DEVNAME ? rctDevName : rctFwVersion);
          break;
        case RCT_DT_INT:
          rctRaw[slot] = rctDecodeInt(payload, payloadLen);
          rctCur[slot] = (float)rctRaw[slot];
          break;
        default:
          if (payloadLen == 4) {
            rctCur[slot] = rctDecodeFloat(payload);
          }
          break;
      }
      dev.haveData = true;
      if (slot == RCT_SLOT_SOC) {
        dev.haveBattery = true; // SOC only answers on battery devices
      }
      dev.lastUpdateMs = millis();
      s_seenMask |= (1ull << slot);
      answeredMask |= (1ull << slot);
      if (rctGroupOf(slot) == RCT_GROUP_FAST) {
        freshMask |= (1ull << slot);
      }
    }
  }
  // The event table is a record of what the device thought worth writing down,
  // not one of the values the panel shows. It arrives either because the panel
  // asked for it (the button) or because another client on the bus asked and
  // every client sees the answer; both are decoded here, because the bytes are
  // the same.
  if (command == rctframe::kCmdLongResponse &&
      respOid == rctevents::kTableOid) {
    const size_t neu = rctEventLog.decode(payload, payloadLen);
    if (!rctEventLog.valid()) {
      // The CRC was right but the length was not 4 + n*20 - the device was
      // interrupted while it prepared the table (documented by rctclient).
      // Keep s_eventPending so the retry below asks again; do not publish a
      // half-parsed answer into the snapshot.
      Serial.printf("RCT: Ereignislog verworfen - %u Byte passen nicht zu "
                    "4 + n*20 Byte\n",
                    (unsigned)payloadLen);
    } else {
      rctPublishEvents();
      rctLogEvents(neu, payloadLen);
      s_eventPending = false; // the answer to our request, or a passive one
    }
  }
}

// One collection run (mirrors parseRCT in the ported project). Called through
// DeviceDriver::poll(); the file-static state stays file-static, because there
// is exactly one RCT per panel.
static void rctPollBody(uint32_t budgetMs) {
  rctWatchWifi();
  const uint32_t pollStartMs = millis();
  uint32_t connectMs = 0;
  uint32_t sendMs = 0;
  uint32_t receiveMs = 0;

  // Once per boot: how this device's meters read, which is what makes the rules
  // in src/device/Rules.h right here. All three are false-then-true for the
  // RCT, and each of them was a correction that used to be written into the
  // display code at five places:
  //   loadMeterSeesExternal    false - its load meter reads the demand already
  //                            minus the S0 generator, so the household is
  //                            meter + external power
  //   genCounterSeesExternal   false - the e_dc_* family only counts the two DC
  //                            inputs, so the external counters are added
  //                            separately, to generation and to consumption
  //   feedCounterNegative      true  - the feed-in counters arrive negative,
  //                            the magnitude is what went in
  static bool semanticsSet = false;
  if (!semanticsSet) {
    semanticsSet = true;
    const DeviceSemantics rct = {false, false, true};
    deviceSetSemantics(rct);
    Serial.printf("RCT: Zaehlerregeln - Lastzaehler %s extern, "
                  "Erzeugungszaehler %s extern, Einspeisezahler %s negativ\n",
                  rct.loadMeterSeesExternal ? "sieht" : "sieht nicht",
                  rct.genCounterSeesExternal ? "sieht" : "sieht nicht",
                  rct.feedCounterNegative ? "kommen" : "kommen nicht");
  }

  if (!s_link->peerOpen()) {
    // No link: skip the attempt so the UI (same task) is never frozen by a
    // blocking connect. "not connected" is signaled through dev.
    if (WiFi.status() != WL_CONNECTED) {
      // A Wi-Fi drop is not a device timeout: the TCP socket is already dead,
      // and holding it only leaves a stale entry in the device's connection
      // table until the next successful connect.
      rctDropLink();
      dev.connected = false;
      return;
    }

    // A connect attempt is a blocking lwIP call: the yield hook cannot run
    // inside it, so RCT_CONNECT_TIMEOUT_MS is the hard ceiling for a frozen
    // panel. Against a host on the local network the handshake completes in
    // well under 100 ms, so 400 ms costs nothing and turns a 2 s freeze into
    // a barely noticeable one. Recovery is cheap because the retry cadence,
    // not the timeout, governs how often we try.
    const uint32_t nowAtt = millis();
    if ((int32_t)(nowAtt - s_lastConnectAtt) >= (int32_t)RCT_CONNECT_RETRY_MS) {
      s_lastConnectAtt = nowAtt;
      // The log and the socket must use the same number. Parsing here and
      // handing the raw config string to open() logged 8899 for an empty
      // field but connected to port 0. strtol also rejects "8899abc" and
      // values above 65535, which would wrap in the transport's uint16_t.
      char *portEnd = nullptr;
      long parsedPort = strtol(s_cfg.port, &portEnd, 10);
      if (portEnd == s_cfg.port || *portEnd != '\0' || parsedPort <= 0 ||
          parsedPort > 65535) {
        parsedPort = 8899; // the RCT Power's standard port
      }
      char portText[8];
      snprintf(portText, sizeof(portText), "%ld", parsedPort);
      Serial.printf("RCT: connecting to %s:%ld ...\n", s_cfg.host, parsedPort);
      // connect() is the one blocking lwIP call the yield hook cannot get into,
      // so it gets its own phase name: a panel that wedges on a connect is a
      // different fault than one that wedges on a poll, and the two need
      // different fixes.
      diagPhase("rct.connect");
      if (!s_link->open(s_cfg.host, portText, RCT_CONNECT_TIMEOUT_MS)) {
        // A failed connect can leave the socket half-open; the observation on
        // the panel was 21 of them stacked up, which eventually exhausted the
        // peer's listen backlog and made every later connect fail too.
        rctDropLink();
        Serial.println("RCT: connect failed");
        dev.connected = false;
        return;
      }
      connectMs = millis() - pollStartMs;
      dev.connected = true;
    } else {
      dev.connected = false;
      return;
    }
  }

  // Ask only the groups that are due. The first poll asks all four: zero is
  // "never", not "50 days ago", so a boot does not wait three minutes for the
  // device name. Groups that are not due keep their last good values.
  const uint32_t nowMs = millis();
  const bool pollMedium = s_lastMediumPoll == 0 ||
                          (int32_t)(nowMs - s_lastMediumPoll) >=
                              (int32_t)RCT_MEDIUM_POLL_MS;
  const bool pollSlow = s_lastSlowPoll == 0 ||
                        (int32_t)(nowMs - s_lastSlowPoll) >=
                            (int32_t)RCT_SLOW_POLL_MS;
  const bool pollStatic = s_lastStaticPoll == 0 ||
                          (int32_t)(nowMs - s_lastStaticPoll) >=
                              (int32_t)RCT_STATIC_POLL_MS;
  int dueSlots[RCT_NUM_SLOTS];
  int dueCount = 0;
  uint64_t dueMask = 0; // every slot whose READ went out in this batch
  for (int i = 0; i < RCT_NUM_SLOTS; i++) {
    const RctPollGroup group = rctGroupOf(i);
    if ((group == RCT_GROUP_MEDIUM && !pollMedium) ||
        (group == RCT_GROUP_SLOW && !pollSlow) ||
        (group == RCT_GROUP_STATIC && !pollStatic)) {
      continue;
    }
    dueSlots[dueCount++] = i;
    dueMask |= (1ull << i);
  }
  if (pollMedium) {
    s_lastMediumPoll = nowMs;
  }
  if (pollSlow) {
    s_lastSlowPoll = nowMs;
  }
  if (pollStatic) {
    s_lastStaticPoll = nowMs;
  }

  // Send one READ, read its answer, then send the next. HA waits for that exact
  // answer and Tinkerforge allows one pending transaction; with other clients
  // active on the bus, one is the only request count that cannot pile up at the
  // device. A READ that comes back silent is asked once more - the same OID,
  // nothing new - and only a second silent answer stops the poll: the device is
  // in one of its quiet phases and the remaining READs would only be repeated
  // into it.
  diagPhase("rct.poll");
  uint64_t freshMask = 0;    // fast slots answered this poll
  uint64_t answeredMask = 0; // every tracked slot answered here
  uint64_t energySlotsMask = 0;
  int fastCount = 0;
  for (int i = 0; i < RCT_NUM_SLOTS; i++) {
    if (rctGroupOf(i) == RCT_GROUP_FAST) {
      fastCount++;
    }
    if (rctIsEnergySlot(i)) {
      energySlotsMask |= (1ull << i);
    }
  }
  const uint64_t infoSlotsMask =
      ((1ull << (RCT_SLOT_ISLAND - RCT_SLOT_DEVNAME + 1)) - 1ull)
      << RCT_SLOT_DEVNAME;
  unsigned long deadline = millis() + budgetMs;
  const int windowTotal = (dueCount + RCT_READ_WINDOW - 1) / RCT_READ_WINDOW;
  int windows = 0;
  int silentWindows = 0;
  bool linkDead = false;
  int nextSlot = 0;
  while (nextSlot < dueCount && !linkDead &&
         (int32_t)(millis() - deadline) < 0) {
    uint64_t windowMask = 0;
    const int windowStartSlot = nextSlot;
    const uint32_t writeStart = millis();
    int sentHere = 0;
    while (nextSlot < dueCount && sentHere < RCT_READ_WINDOW) {
      const int slot = dueSlots[nextSlot++];
      if (!rctSendRead(rctOids[slot])) {
        // A short write leaves a half frame on the wire. Everything received
        // after it belongs to a frame whose header the device never got.
        Serial.printf("RCT: Schreiben von OID 0x%08X fehlgeschlagen, "
                      "Verbindung verworfen\n",
                      (unsigned)rctOids[slot]);
        rctDropLink();
        dev.connected = false;
        return;
      }
      windowMask |= (1ull << slot);
      sentHere++;
    }
    sendMs += millis() - writeStart;
    windows++;

    // Late answers to an earlier window already count: the mask is compared
    // against everything decoded so far, not against this window alone.
    bool complete = (answeredMask & windowMask) == windowMask;
    uint32_t windowRxMs = 0;
    int framesHere = 0;
    // One repeat for a window that came back without a single frame. The app
    // does the same: an unanswered parameter stays in its queue and is asked
    // again 2 s later. Only a window silent twice ends the poll - a single
    // dropped READ used to cost the whole batch.
    for (int attempt = 0; attempt < 2 && !complete && !linkDead; attempt++) {
      if (attempt > 0) {
        if ((int32_t)(millis() - deadline) >= 0) {
          break;
        }
        const uint32_t resendStart = millis();
        bool resent = true;
        for (int i = 0; i < sentHere; i++) {
          if (!rctSendRead(rctOids[dueSlots[windowStartSlot + i]])) {
            resent = false;
            break;
          }
        }
        sendMs += millis() - resendStart;
        if (!resent) {
          Serial.println(F("RCT: Wiederholung nicht gesendet, Verbindung "
                           "verworfen"));
          rctDropLink();
          dev.connected = false;
          linkDead = true;
          break;
        }
        Serial.printf("RCT: Fenster %u/%u ohne Antwort, %d READs wiederholt\n",
                      windows, windowTotal, sentHere);
      }
      rctResetRxClock();
      const uint32_t rxStart = millis();
      while ((answeredMask & windowMask) != windowMask &&
             (int32_t)(millis() - rxStart) < (int32_t)RCT_WINDOW_WAIT_MS &&
             (int32_t)(millis() - deadline) < 0) {
        uint8_t command = 0;
        // Points into rctRxBuf and is only good until the next call, which is
        // enough: the frame is consumed here. A copy into a buffer of the
        // caller's would have to be as large as the largest frame - and the
        // largest frame is the event log.
        const uint8_t *payload = nullptr;
        size_t payloadLen = 0;
        uint32_t respOid = 0;
        int rc = rctReceiveFrame(command, respOid, payload, payloadLen,
                                 RCT_QUIET_MS, RCT_WINDOW_WAIT_MS);
        if (rc == RCT_RX_OK) {
          framesHere++;
          rctConsumeFrame(command, respOid, payload, payloadLen,
                          answeredMask, freshMask);
        } else if (rc == RCT_RX_TIMEOUT) {
          if (!s_link->peerOpen()) {
            rctDropLink();
            dev.connected = false;
            linkDead = true;
          }
          break;
        }
        // A bad checksum is the next iteration's problem; the stream state was
        // reset by rctReceiveFrame.
      }
      windowRxMs += millis() - rxStart;
      complete = (answeredMask & windowMask) == windowMask;
    }
    receiveMs += windowRxMs;
    if (linkDead) {
      break;
    }
    if (!complete && framesHere == 0) {
      silentWindows++;
      Serial.printf("RCT: Fenster %u/%u stumm (%u READs, %u ms) - weitere "
                    "Fenster ausgelassen\n",
                    windows, windowTotal, sentHere, (unsigned)windowRxMs);
      break;
    }
  }

  // A request from the web page's button: write the query window, then read it
  // back. The device answers the read with the table (a long response, several
  // kB) - measured on the 7-inch panel's device: 0.36 s after the pair, 2304
  // bytes for 115 rows. The write alone answered only after 2.5 s and not
  // reliably, so both frames go out together, which is also the order the app
  // sends them (ClientThread.v then a plain read).
  //
  // It gets its own receive phase after the value windows: its answer is a
  // multi-kB long frame 0.36 s later, and RCT_EVENT_WAIT_MS (2 s) is longer
  // than a value window may hold the poll open. A silent poll leaves the
  // request queued for the next one. The same pair goes out again for the same
  // press when the window closed without an answer - see the end of this
  // function and RCT_EVENT_MAX_ASKS. Each ask carries a fresh timestamp, so a
  // late answer to an earlier ask and the answer to this one cover overlapping
  // windows.
  //
  // A request that cannot be sent is dropped, not kept: the device was
  // unreachable, and an answer to it would arrive when nobody is waiting for
  // it any more. The clock check matters - the device returns what is older
  // than the timestamp it is given, so a panel without a set clock would ask
  // for a window in 1970 and get an empty table, which reads as "no events".
  // The hourly fetch the panel makes on its own. Arming it here (rather than at
  // the top) means the first poll that received values asks in the same pass,
  // and a manual press or a pending retry keeps its own chain untouched.
  if (!s_eventRequest && !s_eventPending && !linkDead &&
      silentWindows == 0 && dev.haveData &&
      (int32_t)(millis() - s_nextEventFetchMs) >= 0) {
    s_eventAsks = 0;
    s_eventRequest = true;
    s_eventRequestAt = millis();
    s_nextEventFetchMs = millis() + RCT_EVENT_FETCH_MS;
    Serial.println(F("RCT: Ereignislog wird stuendlich geholt"));
  }

  bool eventSent = false;
  if (s_eventRequest && !linkDead && silentWindows == 0) {
    s_eventRequest = false;
    if ((int32_t)(millis() - s_eventRequestAt) <=
        (int32_t)RCT_EVENT_REQ_TTL_MS) {
      const time_t jetzt = time(nullptr);
      if (jetzt > (time_t)eventtime::kPlausibleFrom) {
        if (!rctSendWrite(rctevents::kTableOid, (uint32_t)jetzt) ||
            !rctSendRead(rctevents::kTableOid)) {
          Serial.println(F("RCT: Ereignisabruf nicht gesendet, Verbindung "
                           "verworfen"));
          rctDropLink();
          dev.connected = false;
          return;
        }
        s_eventPending = true;
        s_eventWaitUntil = millis() + RCT_EVENT_WAIT_MS;
        s_eventAsks++;
        eventSent = true;
        Serial.printf("RCT: Ereignislog angefordert bis %u (Frage %u von %u)\n",
                      (unsigned)(uint32_t)jetzt, (unsigned)s_eventAsks,
                      (unsigned)RCT_EVENT_MAX_ASKS);
      } else {
        Serial.println(F("RCT: Ereignisabruf nicht gesendet, die Uhr des "
                         "Panels ist nicht gestellt"));
      }
    } else {
      Serial.println(F("RCT: Ereignisabruf verfallen, das Geraet war zu lange "
                       "nicht erreichbar"));
    }
  }
  if (eventSent && rctEventWaiting()) {
    rctResetRxClock();
    const uint32_t eventStart = millis();
    while (rctEventWaiting() &&
           (int32_t)(millis() - eventStart) < (int32_t)RCT_EVENT_WAIT_MS &&
           (int32_t)(millis() - deadline) < 0) {
      uint8_t command = 0;
      const uint8_t *payload = nullptr;
      size_t payloadLen = 0;
      uint32_t respOid = 0;
      const int rc = rctReceiveFrame(command, respOid, payload, payloadLen,
                                     RCT_EVENT_QUIET_MS, RCT_EVENT_WAIT_MS);
      if (rc == RCT_RX_OK) {
        rctConsumeFrame(command, respOid, payload, payloadLen,
                        answeredMask, freshMask);
      } else if (rc == RCT_RX_TIMEOUT) {
        if (!s_link->peerOpen()) {
          rctDropLink();
          dev.connected = false;
        }
        break;
      }
    }
    receiveMs += millis() - eventStart;
  }

  int answeredCount = 0;
  for (uint64_t m = answeredMask & dueMask; m; m &= m - 1) {
    answeredCount++;
  }
  int freshCount = 0;
  for (uint64_t m = freshMask; m; m &= m - 1) {
    freshCount++;
  }
  Serial.printf("RCT poll %u ms | connect %u, send %u, rx %u | "
                "%u/%u answered, %u/%u fresh, %u/%u windows%s\n",
                (unsigned)(millis() - pollStartMs), (unsigned)connectMs,
                (unsigned)sendMs, (unsigned)receiveMs,
                (unsigned)answeredCount, (unsigned)dueCount,
                (unsigned)freshCount, (unsigned)fastCount,
                (unsigned)windows, (unsigned)windowTotal,
                silentWindows ? " (silent)" : "");

  // No answer at all, three polls in a row: the socket is still "connected" but
  // unusable (the peer rebooted without a FIN, or a NAT entry expired). The app
  // closes on the first IO exception; TCP raises none for a peer that only
  // stops talking, so this is the equivalent event. A poll that answered
  // anything resets the count.
  if (answeredCount == 0) {
    if (++s_silentPolls >= RCT_SILENT_POLLS_BEFORE_RECONNECT) {
      s_silentPolls = 0;
      Serial.println(F("RCT: drei Zyklen ohne Antwort, Verbindung verworfen"));
      rctDropLink();
      dev.connected = false;
    }
  } else {
    s_silentPolls = 0;
  }

  // End of the window, whatever came of it: a pending request that timed out
  // must not widen the next poll's window.
  //
  // Still pending here means the device ignored this ask, which it does in
  // roughly half the cases (see RCT_EVENT_MAX_ASKS) - so the same press asks
  // again, with the next poll and a fresh timestamp. s_eventAsks ends the
  // chain after RCT_EVENT_MAX_ASKS tries, and the age check in the send block
  // ends it earlier when the device has been unreachable the whole time. A
  // structurally valid answer that arrives later, from another client's
  // request, is decoded anyway (it always was) and counts: it clears
  // s_eventPending here too. A CRC-ok but truncated answer does not.
  if (s_eventPending && s_eventAsks < RCT_EVENT_MAX_ASKS) {
    s_eventRequest = true;
    Serial.printf("RCT: Ereignislog ohne Antwort, frage erneut (naechste "
                  "Frage %u von %u)\n",
                  (unsigned)(s_eventAsks + 1), (unsigned)RCT_EVENT_MAX_ASKS);
  }
  s_eventPending = false;

  if (!dev.haveData) {
    Serial.println(F("RCT: no data yet (device unresponsive or only answers "
                     "while the app is connected)"));
    rctDropLink();
    return;
  }

  // Publish the current best-known values to the snapshot.
  const float *powers = &rctCur[RCT_SLOT_P0];
  const float *voltages = &rctCur[RCT_SLOT_V0];
  const float *frequencies = &rctCur[RCT_SLOT_F0];
  const float *loads = &rctCur[RCT_SLOT_L0];
  memcpy(dev.gridW, powers, sizeof(dev.gridW));
  memcpy(dev.gridV, voltages, sizeof(dev.gridV));
  memcpy(dev.gridHz, frequencies, sizeof(dev.gridHz));
  memcpy(dev.houseW, loads, sizeof(dev.houseW));
  dev.gridExchangeW = rctCur[RCT_SLOT_PGRIDSUM];
  dev.feedInTotalWh = rctCur[RCT_SLOT_EFEED];
  dev.gridDrawTotalWh = rctCur[RCT_SLOT_ELOAD];

  dev.genW[0] = rctCur[RCT_SLOT_PV0];
  dev.genW[1] = rctCur[RCT_SLOT_PV1];
  dev.extW = rctCur[RCT_SLOT_S0];

  // Integrate the S0 external generator's power into an energy total, as an
  // independent check on the device's own e_ext_day_sum counter. The displayed
  // value comes from that counter, not from here: it survives a restart of the
  // panel, this does not. Kept because two numbers that are derived
  // differently should agree - when they do not, one of them is wrong and the
  // log is where that shows up.
  //
  // Trapezoidal over the interval since the last integration: a sample only
  // says how much was produced at that instant, and the generator may be
  // switched off between two polls - averaging the two ends is what keeps a
  // short burst from counting for the whole interval.
  //
  // Only the fresh S0 value is used, and only while it actually answers. A
  // stale zero would otherwise drain the accumulator after the generator stops
  // sending, and a stale non-zero would keep inflating it.
  if (freshMask & (1ull << RCT_SLOT_S0)) {
    const uint32_t nowMs = millis();
    static uint32_t lastS0Ms = 0;
    static float lastS0W = 0.0f;
    if (lastS0Ms != 0) {
      const uint32_t dtMs = nowMs - lastS0Ms;
      // Cap the step: a long outage would otherwise integrate the average
      // across minutes of production the panel never saw.
      if (dtMs > 0 && dtMs <= RCT_S0_MAX_STEP_MS) {
        dev.extEnergyWh +=
            (lastS0W + dev.extW) * 0.5f * (float)dtMs / 3600000.0f;
      }
    }
    lastS0Ms = nowMs;
    lastS0W = dev.extW;
  }
  // SOC/SOH are reported as 0..1 fractions; scale to percent.
  static const auto pct100 = [](float frac) {
    float v = frac * 100.0f;
    return v < 0.0f ? 0.0f : (v > 100.0f ? 100.0f : v);
  };
  dev.socPct = pct100(rctCur[RCT_SLOT_SOC]);
  // battery.current (OID 0x21961B58) is aligned with p_acc_lp by the physics
  // instead of by a hardcoded negation: P = U * I for a battery, so the signs
  // of U*I and P must agree. Whichever of the two is inconsistent gets flipped,
  // and that holds for either firmware convention.
  float current = rctCur[RCT_SLOT_IBAT];
  const float voltage = rctCur[RCT_SLOT_UBAT];
  const float power = rctCur[RCT_SLOT_PBAT];
  if (fabsf(power) > 50.0f && voltage > 1.0f && current != 0.0f) {
    const bool elecNeg = (voltage * current) < 0.0f;
    const bool powerNeg = power < 0.0f;
    if (elecNeg != powerNeg) {
      current = -current;
      if (!rctCurrentFlipLogged) {
        rctCurrentFlipLogged = true;
        Serial.printf("RCT: battery current sign flipped to match power "
                      "(I=%.2f A, U=%.1f V, P=%.0f W)\n",
                      (double)current, (double)voltage, (double)power);
      }
    }
  }
  dev.batA = current;
  dev.batV = voltage;
  dev.batW = power;

  // Service page data (raw, exact values). Both status words are kept: the
  // first one stopped naming balancing on newer BMS versions, the second one
  // still does (python-rctclient issue 39).
  dev.batteryStatus = rctRaw[RCT_SLOT_BATSTATUS];
  dev.batteryStatus2 = rctRaw[RCT_SLOT_BATSTATUS2];
  // The decoded state once per change. A report of "the page shows the wrong
  // state" can then be checked against the log - with both raw words next to
  // it, which is the half the display has no room for.
  static uint32_t s_lastBatStatus = ~0u;
  static uint32_t s_lastBatStatus2 = ~0u;
  if (dev.batteryStatus != s_lastBatStatus ||
      dev.batteryStatus2 != s_lastBatStatus2) {
    s_lastBatStatus = dev.batteryStatus;
    s_lastBatStatus2 = dev.batteryStatus2;
    char state[40];
    batstatus::decode(dev.batteryStatus, dev.batteryStatus2, dev.batW, state,
                      sizeof(state));
    Serial.printf("RCT: Batteriezustand \"%s\" (bat_status 0x%08X, "
                  "status2 0x%08X)\n",
                  state, (unsigned)dev.batteryStatus,
                  (unsigned)dev.batteryStatus2);
  }
  for (int k = 0; k < 4; k++) {
    dev.faultBits[k] = rctRaw[RCT_SLOT_FLT0 + k];
  }

  // The two DC inputs only; the S0 external generator is added by the caller
  // from extEnergyWh, because this counter does not see it.
  dev.dayGenWh = rctCur[RCT_SLOT_DC0] + rctCur[RCT_SLOT_DC1];
  dev.dayFeedInWh = rctCur[RCT_SLOT_EFEEDDAY];
  dev.dayHouseWh = rctCur[RCT_SLOT_ELOADDAY];
  dev.dayGridDrawWh = rctCur[RCT_SLOT_EGRIDLOADDAY];

  dev.monthGenWh =
      rctCur[RCT_SLOT_DCMONTH0] + rctCur[RCT_SLOT_DCMONTH1];
  dev.yearGenWh =
      rctCur[RCT_SLOT_DCYEAR0] + rctCur[RCT_SLOT_DCYEAR1];
  dev.totalGenWh =
      rctCur[RCT_SLOT_DCTOTAL0] + rctCur[RCT_SLOT_DCTOTAL1];
  dev.totalGenAWh = rctCur[RCT_SLOT_DCTOTAL0];
  dev.totalGenBWh = rctCur[RCT_SLOT_DCTOTAL1];
  dev.monthHouseWh = rctCur[RCT_SLOT_LOADMONTH];
  dev.yearHouseWh = rctCur[RCT_SLOT_LOADYEAR];
  dev.totalHouseWh = rctCur[RCT_SLOT_LOADTOTAL];
  dev.monthFeedInWh = rctCur[RCT_SLOT_FEEDMONTH];
  dev.yearFeedInWh = rctCur[RCT_SLOT_FEEDYEAR];
  dev.monthGridDrawWh = rctCur[RCT_SLOT_GRIDMONTH];
  dev.yearGridDrawWh = rctCur[RCT_SLOT_GRIDYEAR];

  // External energy (S0 generator), the device's own counters. These are the
  // authoritative values: the e_ext_* family counts the external generator
  // where the e_dc_* family stops at the two DC inputs. The device's own
  // arithmetic around them is idiosyncratic - the register set carries both
  // summed and unsummed variants, and the registry documents neither as the
  // primary - so both are polled and logged raw, and the summed one is used for
  // the display. That is a measured choice, not a documented one, and the log
  // line makes the difference visible on the real device.
  dev.dayExtWh = rctCur[RCT_SLOT_EXTDAY];
  dev.monthExtWh = rctCur[RCT_SLOT_EXTMONTH];
  dev.yearExtWh = rctCur[RCT_SLOT_EXTYEAR];
  dev.totalExtWh = rctCur[RCT_SLOT_EXTTOTAL];
  dev.dayExtPlainWh = rctCur[RCT_SLOT_EXTDAYP];
  dev.monthExtPlainWh = rctCur[RCT_SLOT_EXTMONP];

  strlcpy(dev.deviceName, rctDevName, sizeof(dev.deviceName));
  strlcpy(dev.firmwareVersion, rctFwVersion,
          sizeof(dev.firmwareVersion));
  dev.coreTemp = rctCur[RCT_SLOT_CORET];
  dev.batteryTemp = rctCur[RCT_SLOT_BTEMP];
  dev.heatSinkTemp = rctCur[RCT_SLOT_HTEMP];
  dev.nextCalibTs = rctRaw[RCT_SLOT_CALIB];
  dev.batteryCycles = rctCur[RCT_SLOT_CYCLES];
  dev.batterySoh = pct100(rctCur[RCT_SLOT_SOH]);
  // prim_sm.island_flag (OID 0x3623D82A). rctmon (svalouch/rctmon) names it
  // inverter_grid_separated and forwards the whole value unmasked.
  //
  // Measured on the real device: the register read 0x00000002 while the
  // inverter was running normally on the grid (no island), so "non-zero means
  // islanded" is wrong - a whole-register boolean reads 0x02 as true. The
  // register is a bitfield and only bit 0 is the island flag; 0x02 has it
  // clear, which is what the device reported while grid-connected. rctmon
  // (svalouch/rctmon) forwards the whole value as inverter_grid_separated
  // without masking, so its field is truthy for this on-grid reading too.
  //
  // islandKnown distinguishes "the device said 0" from "the device has not
  // answered this OID yet" - both read as 0 in rctRaw, and the Service page
  // would otherwise claim "nein" before the first answer arrived.
  if (s_seenMask & (1ull << RCT_SLOT_ISLAND)) {
    dev.islandKnown = true;
    dev.islandMode = (rctRaw[RCT_SLOT_ISLAND] & 1u) != 0;
  }

  // One-time bring-up log for the "Energie" page: proves the 13 accumulated
  // OIDs answer and that the units are kWh. Every meter prints in the period
  // order the page offers: Tag / Monat / Jahr / Gesamt.
  if (!s_energyLogged &&
      (s_seenMask & energySlotsMask) == energySlotsMask) {
    s_energyLogged = true;
    Serial.printf("RCT energy [kWh Tag/Monat/Jahr/Gesamt] PV %.1f/%.1f/%.1f/"
                  "%.1f | Verbrauch %.1f/%.1f/%.1f/%.1f | Einspeisung "
                  "%.1f/%.1f/%.1f/%.1f | Bezug %.1f/%.1f/%.1f/%.1f"
                  " | Extern %.1f/%.1f/%.1f/%.1f (Tag/Mon/Jahr/Ges, sum)\n",
                  dev.dayGenWh / 1000.0f, dev.monthGenWh / 1000.0f,
                  dev.yearGenWh / 1000.0f, dev.totalGenWh / 1000.0f,
                  dev.dayHouseWh / 1000.0f, dev.monthHouseWh / 1000.0f,
                  dev.yearHouseWh / 1000.0f, dev.totalHouseWh / 1000.0f,
                  dev.dayFeedInWh / 1000.0f,
                  dev.monthFeedInWh / 1000.0f,
                  dev.yearFeedInWh / 1000.0f,
                  dev.feedInTotalWh / 1000.0f,
                  dev.dayGridDrawWh / 1000.0f,
                  dev.monthGridDrawWh / 1000.0f,
                  dev.yearGridDrawWh / 1000.0f,
                  dev.gridDrawTotalWh / 1000.0f,
                  dev.dayExtWh / 1000.0f, dev.monthExtWh / 1000.0f,
                  dev.yearExtWh / 1000.0f, dev.totalExtWh / 1000.0f);
  }

  // One-time bring-up log once the whole info group has answered.
  if (!s_infoLogged && (s_seenMask & infoSlotsMask) == infoSlotsMask) {
    s_infoLogged = true;
    // The raw island and battery status values are printed alongside the
    // decoded ones: both are polarity questions that only the real device can
    // settle, and the decode is only trustworthy if the raw value is visible
    // next to it. Both status words are printed, because they disagree.
    Serial.printf("RCT info: \"%s\" | SW %s | core %.1f C | bat %.1f C | "
                  "heat %.1f C | calib %lu | cycles %.0f | SOH %.1f %% | "
                  "island %u (raw 0x%08X) | bat_status 0x%08X | "
                  "status2 0x%08X\n",
                  dev.deviceName, dev.firmwareVersion,
                  dev.coreTemp, dev.batteryTemp,
                  dev.heatSinkTemp,
                  (unsigned long)dev.nextCalibTs, dev.batteryCycles,
                  dev.batterySoh, (unsigned)dev.islandMode,
                  (unsigned)rctRaw[RCT_SLOT_ISLAND],
                  (unsigned)dev.batteryStatus,
                  (unsigned)dev.batteryStatus2);
  }

  Serial.printf("RCT: grid %.0f/%.0f/%.0f (sum %.0f) W | load %.0f/%.0f/%.0f W"
                " | PV %.2f kW (S0 %.0f W)"
                " | bat %.0f%% %.2f kW (%.1f A, %.1f V)"
                " | ext %.2f kWh (e_ext_day %.2f)"
                " | integriert %.2f kWh | %d/%d fresh\n",
                dev.gridW[0], dev.gridW[1],
                dev.gridW[2], dev.gridExchangeW,
                dev.houseW[0],
                dev.houseW[1], dev.houseW[2],
                (dev.genW[0] + dev.genW[1] +
                 dev.extW) / 1000.0f,
                dev.extW, dev.socPct,
                dev.batW / 1000.0f, dev.batA,
                dev.batV,
                dev.dayExtWh / 1000.0f,
                // The unsummed e_ext_day next to e_ext_day_sum. Which of the two
                // is the real external production is documented nowhere, so both
                // stay in the log until the difference is measured rather than
                // assumed. Measured so far: sum 2,83 kWh vs plain 0,00 kWh on
                // 2025-09-29, i.e. the unsummed variant reads zero even though
                // the generator ran - so the summed one is the displayed value.
                dev.dayExtPlainWh / 1000.0f,
                // Our own integration of extW, since boot. Independent of
                // the device: it must track the day counter's rise. A growing
                // gap means the counter is not what its name says.
                dev.extEnergyWh / 1000.0f, freshCount, fastCount);

  // The socket stays open between batches, as in the app. connect() is the one
  // blocking lwIP call the yield hook cannot reach, so a session that is still
  // good must not be paid for again every 10 s. The exits above already drop a
  // link that is unusable, rctWatchWifi() drops it on a Wi-Fi transition, and
  // begin() drops it when the address changes.
}

// One entry point for the guard. The body has many exits - a failed write, a
// dead socket, a missing answer - and every one of them has to release it.
static void rctPoll(uint32_t budgetMs) {
  if (s_pollInProgress) {
    Serial.println(F("RCT: poll skipped, previous run still active"));
    return;
  }
  s_pollInProgress = true;
  rctPollBody(budgetMs);
  s_pollInProgress = false;
}

// ---------------------------------------------------------------------------
// DeviceDriver
// ---------------------------------------------------------------------------

void RctDriver::setTransport(DeviceTransport *link) { s_link = link; }

void RctDriver::begin(const DeviceConfig &cfg) {
  // The settings page re-begins the driver after a save. A changed address
  // makes the current socket meaningless, and keeping it would leave the new
  // host's listen slot occupied while the panel talks to the old one.
  const bool addressChanged = strcmp(s_cfg.host, cfg.host) != 0 ||
                              strcmp(s_cfg.port, cfg.port) != 0;
  if (addressChanged) {
    rctDropLink();
    // New device: fetch every group again and print its bring-up lines.
    s_lastConnectAtt = 0;
    s_lastMediumPoll = 0;
    s_lastSlowPoll = 0;
    s_lastStaticPoll = 0;
    s_seenMask = 0;
    s_energyLogged = false;
    s_infoLogged = false;
    // A new device gets its log fetched right after the next good poll.
    s_nextEventFetchMs = 0;
  }
  s_cfg = cfg;

  // What this family can report. Stated here rather than derived from what
  // happens to arrive: an RCT Power has all four meters and the island flag, and
  // the panel asks before it draws - so it has to be said.
  //
  // It also says it does not sleep: the inverter runs from the grid, so silence
  // after sunset is a fault on this family and is reported as one.
  deviceStateMutable().caps = DeviceCaps();
  DeviceCaps &c = deviceStateMutable().caps;
  c.houseMeter = true;  // the load meter reads the household
  c.gridMeter = true;   // and the grid exchange is its own register
  c.battery = true;     // state of charge answers on a device with a battery
  c.islandFlag = true;  // prim_sm.island_flag
  c.faultBits = true;   // four fault words, 128 bits
  c.sleepsWithoutGeneration = false;
}

void RctDriver::poll(uint32_t budgetMs) { rctPoll(budgetMs); }

// Set from the web page's button. Consumed by the next poll, which may be up to
// RCT_POLL_MS (10 s) later - the page says so. Deliberately no return value:
// the caller cannot know yet whether the device answers, and a request that
// could not be sent is in the serial log rather than in a state field.
void RctDriver::requestEventLog() {
  // A new press starts a new chain: without this, pressing again while the
  // previous press is still retrying would inherit its spent asks and stop
  // after one.
  s_eventAsks = 0;
  s_eventRequest = true;
  s_eventRequestAt = millis();
}

bool RctDriver::connected() const { return dev.connected; }
