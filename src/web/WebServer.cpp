// Web interface for normal operation - see docs/web-interface.md and
// src/web/WebServer.h for the design.
//
// Four pages and two JSON endpoints, served by one WebServer on port 80 that is
// pumped from loop():
//
//   /                      overview: the cards, then the flow diagram live
//   /api/energie.json      the energy figures of one period, as numbers
//   /api/fluss.json        the flow diagram's numbers (panel page 1), as numbers
//   /fluss                 the Energy page: the panel's energy bars by period
//   /api/verlauf.json      the 24 h ring, as numbers
//   /info                  the panel's Info and Akku pages plus the device
//                          table, as tables
//   /api/info.json         its 28 value texts, in page order
//   /api/px.json           what our own code put on the bus (see handleApiPixel)
//   /api/lcd.json          the panel's sync idle levels, changeable at runtime
//   /.well-known/security.txt  security contact, RFC 9116
//   /daten                 the logged CSV files, tail or whole
//   /bilder                the screenshots taken on the panel
//   /update                firmware upload (OTA), plus the online version check
//   /api/version.json      the newest release on the installer page vs. this build
//
// Four rules shape the code:
//
// 1. The card belongs to the SD worker. A download asks the worker for one chunk
//    per loop iteration and writes that chunk to the socket. Nothing here ever
//    blocks on the card, so a download cannot freeze the panel.
// 2. Routes that only read are open; everything that changes the panel (update,
//    restart, provisioning, screenshot) needs the 4-digit code, which only
//    exists on the panel's own display.
// 3. Every download goes out with the real Content-Length, so the browser shows
//    a true progress bar and knows when it is complete.
// 4. One open stream at a time (a single card handle, a single chunk buffer).
//    A second request gets a 409 rather than a corrupted download.
//
// SPDX-License-Identifier: MIT
#include "web/WebServer.h"

#include "../Charts.h"
#include "../DataStatus.h"
#include "../Diag.h"
#include "../display/Display.h"
#include "../NumFmt.h"
#include "../config/Configuration.h"
#include "../gui/GuiApp.h"
#include "../gui/FlowLayout.h"
#include "../i18n/Lang.h"
#include "FirmwareVersion.h"
#include "../output/Relay.h"
#include "../device/BatteryStatus.h"
#include "../device/Device.h"
#include "../device/DeviceDriver.h"
#include "../device/EventTime.h"
#include "../device/Rules.h"
#include "../storage/CsvRow.h"
#include "../storage/sdlog.h"
#include "Json.h"
#include "RingJson.h"
#include "pages.h"

#include <ESPmDNS.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_system.h>
#ifndef PANEL_SIM
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#endif

#include <uri/UriBraces.h>

#include <stdlib.h>

// Shown on the overview so a user can tell which panel build they are looking
// at (and so a support case can be pinned to a firmware). The number lives in
// include/FirmwareVersion.h, which the browser installer reads too; the language is
// part of the line because the two builds share a version number, and only the
// language says which one a device is running. The commit is on the same line:
// with two app slots the number alone does not say which of two builds of the
// same version a device is running.
// Which slot the panel is running from, printed with the version. It is the one
// thing that decides where an update has to go: with two app slots and a bootloader
// that picks by itself, a write to the wrong one verifies and changes nothing that
// anyone sees. The browser installer writes app0 and leaves no valid selection, the
// panel's own OTA writes the other slot and selects it - so the slot follows from
// how the firmware was last installed, and it has to be readable rather than guessed.
#ifdef PANEL_SIM
// There is no flash and no bootloader in the emulator; there is one program, running.
static const char *laufenderSlot() { return "Simulator"; }
#else
static const char *laufenderSlot() {
  static char s[24];
  const esp_partition_t *p = esp_ota_get_running_partition();
  if (p == nullptr) {
    strlcpy(s, "unbekannt", sizeof(s));
    return s;
  }
  snprintf(s, sizeof(s), "%s @0x%06X", p->label, p->address);
  return s;
}
#endif

static const char kPanelVersionRel[] = RCT_FW_VERSION_FULL " " RCT_LANG_NAME;
#ifdef RCT_BUILD_SHA
static const char kPanelVersionDev[] = RCT_FW_VERSION "+" RCT_BUILD_SHA " " RCT_LANG_NAME;
static inline const char *panelVersionStr() {
  if (RCT_BUILD_SHA[0] == 'r' && RCT_BUILD_SHA[1] == 'e' && RCT_BUILD_SHA[2] == 'l' &&
      RCT_BUILD_SHA[3] == 'e' && RCT_BUILD_SHA[4] == 'a' && RCT_BUILD_SHA[5] == 's' &&
      RCT_BUILD_SHA[6] == 'e' && RCT_BUILD_SHA[7] == '\0') {
    return kPanelVersionRel;
  }
  return kPanelVersionDev;
}
#else
static inline const char *panelVersionStr() { return kPanelVersionRel; }
#endif

// Upper bound for a firmware image: the app slots in partitions/16mb_app.csv are
// 7 MB. The upload announces no size (see handleUpdateUpload), so this is
// checked while the bytes stream past rather than before the first one is
// written.
static const uint32_t kMaxFirmware = 7340032u;

// "tail=..." is clamped to this. A month of CSV at 5-minute rows is about
// 300 kB, so 1 MB covers every file this panel can produce.
static const uint32_t kMaxTail = 1048576u;

// The one reload that belongs to a screenshot, as a meta tag. 6 s, because the
// write of 691 kB to a card at 4 MHz was measured at 3 s and at 5 s - the second
// time on a card that was also writing the CSV row. One reload, not several: a
// page that keeps reloading itself is harder to read than one that is briefly
// out of date.
static const char kShotReloadTag[] =
    "<meta http-equiv=\"refresh\" content=\"6;url=/bilder?neu=2\">";

// Ceiling for the waiting reloads, only reached when a card needs longer than
// the 6 s above. Without it a write that never finishes would leave the page
// reloading for as long as the browser keeps asking.
static const int kShotReloadMax = 8;

// The functions the switched output can follow, in the order of RelayMode and
// therefore in the order the panel cycles through them. The long text of the
// select comes from src/i18n, as does the short text the display shows for the
// same mode - two IDs, one table, and the read-out and the select can therefore
// never disagree.
const char *relayModeNameLong(RelayMode mode) {
  switch (mode) {
  case RelayMode::Off: return tr(T_RELAY_LONG_OFF);
  case RelayMode::GridDraw: return tr(T_RELAY_LONG_GRID);
  case RelayMode::PvSurplus: return tr(T_RELAY_LONG_SURPLUS);
  case RelayMode::Fault: return tr(T_RELAY_LONG_FAULT);
  case RelayMode::Island: return tr(T_RELAY_LONG_ISLAND);
  default: return "?";
  }
}

namespace {


// The simulator answers on 8081 and not on 80, so that a panel and a build machine
// on the same machine do not fight over the port - and so that the address in the
// browser says which of the two is being looked at.
#ifdef PANEL_SIM
WebServer s_server(8081);
#else
WebServer s_server(80);
#endif
bool s_serverStarted = false;
bool s_mdnsStarted = false;

// The open stream, if any. Kind says which directory it came from; the worker
// owns the file itself.
enum class StreamKind { None, Csv, Shot, Log };
StreamKind s_streamKind = StreamKind::None;
char s_streamFile[32] = {0};
uint32_t s_streamTail = 0;
uint32_t s_streamLen = 0;
uint32_t s_streamOpenedMs = 0;
bool s_streamHeaderSent = false;
// The piece that is on its way to the socket. sendContent() can accept less than
// offered (a full TCP window), so what is left of it stays here and goes out on
// the next iterations - a partial write must not lose bytes.
// The body goes through our own copy of the client instead of
// WebServer::sendContent(), which returns void in this core and discards the byte
// count. WiFiClient is reference counted (shared_ptr socket handle), so the copy
// talks to the very same socket the server holds, and the write's return value
// says what actually got out - which is also how a browser that went away is
// noticed, instead of writing into a closed socket for minutes.
WiFiClient s_client;
uint8_t s_sendBuf[2048];
size_t s_sendLen = 0;
size_t s_sendPos = 0;
uint32_t s_lastWriteMs = 0;

// The directory listing the card worker last read, copied out of its cache.
char s_listing[2048];
size_t s_listingLen = 0;

// Firmware upload state. Update has no internal mutex, so it is used from one
// context only - the loop task, which is also where these handlers run.
bool s_otaOpen = false;  // an upload is in flight (Update.begin succeeded)
bool s_otaOk = false;    // so far no error
uint32_t s_otaBytes = 0; // counted up from the chunks; no announced size exists
uint32_t s_otaStartMs = 0;
// The gating code, 4 digits, fresh for every boot.
char s_code[5] = {0};

// Hands the display back to the panel while a download is being pumped out of a
// handler. Installed by main.cpp, the same way deviceSetYieldHook is - the web
// module stays free of LVGL, and the hook is guaranteed to run in the task that
// called the handler.
static void (*s_yieldHook)() = nullptr;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// HTML-escape into a fixed buffer. The values that reach the pages are file
// names, version strings and device names - all from the card or the device,
// none of them trusted.
//
// The longest replacement is "&quot;" (6 characters), so each step needs room for
// that plus the terminator. A buffer too small for even one character yields an
// empty string - which is legal here, and the reason the code check used to
// refuse every code: it escaped into 8 bytes, and 8 is not more than the reserve
// it keeps. Every caller here passes 20 bytes or more.
void escape(const char *in, char *out, size_t cap) {
  size_t n = 0;
  if (out == nullptr || cap == 0) {
    return;
  }
  for (size_t i = 0; in != nullptr && in[i] != '\0' && n + 1 < cap; i++) {
    switch (in[i]) {
    case '&': n += (size_t)snprintf(out + n, cap - n, "&amp;"); break;
    case '<': n += (size_t)snprintf(out + n, cap - n, "&lt;"); break;
    case '>': n += (size_t)snprintf(out + n, cap - n, "&gt;"); break;
    case '"': n += (size_t)snprintf(out + n, cap - n, "&quot;"); break;
    default: out[n++] = in[i]; break;
    }
  }
  out[n] = '\0';
}

// A file size for the two listing pages, in the unit a file manager uses:
// 1024 steps, and the step that is named is the one the number sits in - kB
// below a megabyte, MB above. Divided by 1000 instead, a 19 kB month file claims
// 19 kB and a card that is 16 GB according to its label shows 14,9 - the number
// then does not match anything the user can see anywhere else.
//
// The decimal separator is the one of the language this build is in.
void humanSize(uint32_t bytes, char *out, size_t cap) {
  if (bytes >= 1024u * 1024u) {
    fmtNumLang(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
  } else if (bytes >= 1024u) {
    fmtNumLang(out, cap, "%.1f kB", (double)bytes / 1024.0);
  } else {
    snprintf(out, cap, "%u B", (unsigned)bytes);
  }
}

// A short message page, for errors and confirmations. No navigation strip: these
// are answers to an action, not somewhere to wander off to.
void sendMsg(int code, const char *msg) {
  String body;
  body.reserve(460);
  body = F("<main><div class=\"note\">");
  body += msg;
  body += F("</div><p><a class=\"lnk\" href=\"/\">");
  body += tr(T_MSG_TO_HOME);
  body += F("</a></p></main>");
  String page;
  page.reserve(strlen_P(web::kShell) + strlen_P(web::kStyle) + body.length() + 64);
  page = FPSTR(web::kShell);
  page.replace("%T", String("RCT Power Panel"));
  page.replace("%L", tr(T_HTML_LANG));
  page.replace("%R", String("")); // no auto-reload on a message page
  page.replace("%S", FPSTR(web::kStyle));
  // The chart script has no place on a message page - but the shell has the
  // tokens, and a token that is never replaced goes out as text.
  page.replace("%J", String());
  page.replace("%K", String());
  // %B goes in last: the body carries values with percent signs and units, and
  // replacing the shell's tokens after that would read those as tokens.
  page.replace("%B", body);
  s_server.send(code, "text/html; charset=utf-8", page);
}

// Navigation strip, shared by the real pages. The first five entries - the
// ones in use every day - stand in the strip; the rest (pictures, data,
// logs, settings, update) sit behind the burger. The strip used to scroll
// sideways on a phone and still hid half of itself on a desktop with nine
// entries in it. A details element needs no script for open/close, and most
// pages here ship none. When the page being shown is one of the hidden
// ones, the burger carries the "on" mark instead of a strip entry.
void addNav(String &page, const char *current) {
  struct {
    const char *href;
    LangId label;
  } items[] = {{"/", T_NAV_HOME},
               {"/fluss", T_NAV_FLOW},
               {"/verlauf", T_NAV_VERLAUF},
               {"/info", T_NAV_INFO},
               {"/ereignisse", T_NAV_EVENTS},
               {"/bilder", T_NAV_SHOTS},
               {"/daten", T_NAV_DATA},
               {"/logs", T_NAV_LOGS},
               {"/einstellungen", T_NAV_SETTINGS},
               {"/update", T_NAV_UPDATE}};
  const int kStrip = 5; // entries before the burger
  auto link = [&items, &page, current](int i) {
    page += F("<a href=\"");
    page += items[i].href;
    page += F("\"");
    if (strcmp(current, items[i].href) == 0) {
      page += F(" class=\"on\"");
    }
    page += F(">");
    page += tr(items[i].label);
    page += F("</a>");
  };

  page += F("<nav><div class=\"links\">");
  for (int i = 0; i < kStrip; i++) {
    link(i);
  }
  page += F("</div><details class=\"more");
  for (int i = kStrip; i < (int)(sizeof(items) / sizeof(items[0])); i++) {
    if (strcmp(current, items[i].href) == 0) {
      page += F(" on");
      break;
    }
  }
  // The glyph alone is the visible label now, bigger than the link text was;
  // the word stays as the accessible name, in the page's language.
  page += F("\"><summary aria-label=\"");
  page += tr(T_NAV_MENU);
  page += F("\">&#9776;</summary><div class=\"drop\">");
  for (int i = kStrip; i < (int)(sizeof(items) / sizeof(items[0])); i++) {
    link(i);
  }
  page += F("</div></details></nav>");
}

// The attributes a bar block needs: the labels, the two rates, the keys of the
// JSON answer and the decimal separator of this build. One function for both
// places that draw the five energy bars - the Energy page and the history page -
// because two written-down lists would mean one of them shows the wrong thing
// on the day a bar is renamed.
void addBarAttrs(String &b) {
  static const LangId kBarId[5] = {T_D_EN_PV, T_D_EN_SELFUSE, T_D_EN_EXPORT,
                                   T_D_EN_IMPORT, T_D_EN_LOAD};
  b += F(" data-sep=\"");
  b += langDecPoint();
  b += F("\" data-key=\"pv|own|feed|draw|load\" data-lab=\"");
  for (int i = 0; i < 5; i++) {
    if (i > 0) {
      b += F("|");
    }
    b += tr(kBarId[i]);
  }
  b += F("\" data-r=\"");
  b += tr(T_D_CARD_SELF);
  b += F("|");
  b += tr(T_D_CARD_SELFRATE);
  b += F("\" data-err=\"");
  b += tr(T_ERR_LOAD_FAILED);
  b += F("\" data-none=\"");
  b += tr(T_NOTE_NO_DATA);
  // Whether own consumption exists at all on this device. It is a difference of
  // two meters, so it needs both - and the period view of the history page
  // computes its own figures from the file, where only the firmware can say
  // whether the device has them. The overview does not need the answer: its JSON
  // carries a null for every figure the device does not measure.
  b += F("\" data-own=\"");
  b += ruleOwnKnown(deviceState()) ? '1' : '0';
  b += F("\"");
}

// header + nav + main + body, sent as one page.
//
// refreshTag != nullptr is a whole meta tag for the head, which makes the
// browser load the page again on its own. Only the picture list uses it (see
// handleShots): a capture is written in the background, so the list has to be
// asked again to show the new file.
//
// withScript sends the chart logic and the chart script with the page. Only the
// pages that have a chart pay for them: together about 30 kB, and a page without
// a chart would only run them to find nothing to draw. withFlowScript sends the
// flow diagram's own small script instead (web::kFlowScript, / only), and
// withInfoScript the info page's (web::kInfoScript, /info only), in the same
// %K slot.
//
// They are two placeholders and not one concatenation on purpose: each is a
// flash string that becomes a String only for the moment of the replace, where
// a joined string would be a second copy of both.
void sendNavPage(const char *title, const char *current, const String &body,
                 const char *refreshTag = nullptr, bool withScript = false,
                 bool withFlowScript = false, bool withInfoScript = false,
                 bool withUpdateScript = false) {
  char t[48];
  escape(title, t, sizeof(t));
  String frame;
  frame.reserve(body.length() + 400);
  frame = F("<header><h1>");
  frame += t;
  frame += F("</h1></header>");
  addNav(frame, current);
  frame += F("<main>");
  frame += body;
  frame += F("</main>");
  String page;
  page.reserve(strlen_P(web::kShell) + strlen_P(web::kStyle) + frame.length() +
               strlen(t) +
               (withScript ? strlen_P(web::kLogic) + strlen_P(web::kScript) : 0) +
               (withFlowScript ? strlen_P(web::kFlowScript) : 0) +
               (withInfoScript ? strlen_P(web::kInfoScript) : 0) +
               (withUpdateScript ? strlen_P(web::kUpdateScript) : 0) + 64);
  page = FPSTR(web::kShell);
  page.replace("%T", String(t));
  page.replace("%L", tr(T_HTML_LANG));
  page.replace("%R", refreshTag != nullptr ? String(refreshTag) : String());
  page.replace("%S", FPSTR(web::kStyle));
  // %J and %K are the logic and the drawing of the charts. Both have to go out
  // together: the drawing calls the logic, and a page with only one of them
  // fails on the first call with "rpDayKey is not defined" - which is exactly
  // what happened before this had two placeholders.
  page.replace("%J", withScript ? String(FPSTR(web::kLogic)) : String());
  page.replace("%K", withScript ? String(FPSTR(web::kScript))
                 : withFlowScript ? String(FPSTR(web::kFlowScript))
                 : withInfoScript ? String(FPSTR(web::kInfoScript))
                 : withUpdateScript ? String(FPSTR(web::kUpdateScript))
                                    : String());
  // %B goes in last: the body carries values with percent signs and units, and
  // replacing the shell's tokens after that would read those as tokens.
  page.replace("%B", frame);
  s_server.send(200, "text/html; charset=utf-8", page);
}

// The energy bars of one period: the period buttons and the container the
// chart script fills from /api/energie.json (five bars plus the two
// percentages, in the wording and colours of the panel's own energy page).
// Fetched on load and on a period switch, not polled: the figures are
// counters, so a loaded page is at worst minutes old and the reload is one
// tap. The section stands on /fluss (the Energy page); it used to stand on
// the overview, where the flow diagram stands now.
static void buildEnergyBars(String &b) {
  // The four periods, same words as the panel (kPeriodId there). The value of
  // data-p is what the endpoint takes; the word is only for the reader.
  static const char *kZeitraum[4] = {"tag", "monat", "jahr", "gesamt"};
  static const LangId kZeitId[4] = {T_D_PER_DAY, T_D_PER_MONTH,
                                    T_D_PER_YEAR, T_D_PER_TOTAL};
  b += F("<div class=\"seg\" id=\"per\">");
  for (int i = 0; i < 4; i++) {
    b += F("<button");
    if (i == 0) {
      b += F(" class=\"on\"");
    }
    b += F(" data-p=\"");
    b += kZeitraum[i];
    b += F("\">");
    b += tr(kZeitId[i]);
    b += F("</button>");
  }
  b += F("</div>");
  // Everything the script needs comes with the container, in the same order as
  // the five bars on the panel and the keys of the JSON answer.
  b += F("<div id=\"energie\" data-period=\"tag\"");
  addBarAttrs(b);
  b += F("></div>");
}

// Defined further down with /fluss's old page body: the flow diagram markup.
static void buildFlowDiagram(String &b);

// ---------------------------------------------------------------------------
// /  Overview
// ---------------------------------------------------------------------------
//
// Read-outs only. The switched output and the maintenance buttons used to be
// here; they are on the settings page now, because they are forms and this page
// is what somebody reads values from. What stayed is everything the panel
// itself shows at a glance: the four cards and panel page 1's flow diagram
// under them. The device table lives at the end of /info now, the energy
// bars on /fluss.

// The four day cards ("Heute"): the panel's Heute page as tiles -
// Erzeugt, Verbrauch, Eingespeist, Autarkie, all counters of today.
// Identical on the overview and at the top of the Energy page - one
// builder, so the two cannot drift apart. The figures and their dashes
// follow the panel's Heute page (GuiApp.cpp): through the panel's rules
// (rulePeriod), a value whose counter the device does not have stays a
// dash, and before the first frame of data every tile does.
static void buildDayCards(String &b) {
  const DeviceState &s = deviceState();
  char v[40];
  b += F("<h2>");
  b += tr(T_D_HEAD_HEUTE);
  b += F("</h2>");
  b += F("<div class=\"big\">");
  auto card = [&b, &v](LangId label, const char *value) {
    b += F("<div class=\"card\"><div class=\"l\">");
    b += tr(label);
    b += F("</div><div class=\"n\">");
    b += value;
    b += F("</div></div>");
  };

  const PeriodValues day = rulePeriod(s, 0);
  // Autarky as on the Heute page: self-consumption over consumption.
  // No consumption (or no consumption meter) means no ratio.
  float autarkie = 0.0f;
  if (day.houseWh > 0.0f) {
    autarkie = day.ownWh / day.houseWh * 100.0f;
    if (autarkie < 0.0f) {
      autarkie = 0.0f;
    }
  }

  if (s.haveData) {
    fmtNumLang(v, sizeof(v), "%.1f kWh", (double)day.genWh / 1000.0);
  } else {
    snprintf(v, sizeof(v), "--");
  }
  card(T_D_CARD_PRODUCED, v);

  if (s.haveData && s.caps.houseMeter) {
    fmtNumLang(v, sizeof(v), "%.2f kWh", (double)day.houseWh / 1000.0);
  } else {
    snprintf(v, sizeof(v), "--");
  }
  card(T_D_CARD_CONSUMED, v);

  if (s.haveData) {
    fmtNumLang(v, sizeof(v), "%.1f kWh", (double)day.feedWh / 1000.0);
  } else {
    snprintf(v, sizeof(v), "--");
  }
  card(T_D_CARD_FEDIN, v);

  if (s.haveData && ruleOwnKnown(s) && day.houseWh > 0.0f) {
    fmtNumLang(v, sizeof(v), "%.0f %%", (double)autarkie);
  } else {
    snprintf(v, sizeof(v), "--");
  }
  card(T_D_CARD_SELF, v);

  b += F("</div>");
}

void handleRoot() {
  String b;
  b.reserve(4800);

  buildDayCards(b);

  // Panel page 1 under the cards: the flow diagram, live from
  // /api/fluss.json every 10 s (the flow script). It stands where the
  // energy bars used to; those are on /fluss now, the device table at the
  // end of /info.
  buildFlowDiagram(b);

  sendNavPage(tr(T_PAGE_ROOT), "/", b, nullptr, false, true);
}

// ---------------------------------------------------------------------------
// JSON for the charts
// ---------------------------------------------------------------------------
//
// Two endpoints, read-only, both drawn by the browser. They carry numbers, not
// markup: what a phone renders is a decision of the browser, and the panel does
// not need a drawing library for it.
//
// They answer from RAM (guiEnergyPeriod, guiHistoryPoint), not from the card, so
// they work when no SD card is in the panel and cannot block the GUI. Only the
// browser-side file history (day, week, month) reads the CSV.

// The time zone goes into every answer, as the POSIX string the panel itself
// runs with. The browser needs it to group the CSV rows into the same days the
// panel does; a single UTC offset would be an hour out for half the year once
// daylight saving is in play.
static void addTz(String &j) {
  j += F("\"tz\":\"");
  j += kTimeZone;
  j += F("\",");
}

// One number into the answer. The rules live in Json.h and are host-tested; the
// buffer here is stack, and the String was reserved once for the whole answer.
static void addNum(String &j, float v, int decimals) {
  char b[24];
  if (jsonNum(b, sizeof(b), (double)v, decimals) > 0) {
    j += b;
  }
}

// GET /api/energie.json?zeitraum=tag|monat|jahr|gesamt
//
// The five energy figures of one period and the two percentages, in Wh and in
// per cent. Same source as the bars on the overview page, so the two cannot
// disagree. Unknown or missing values mean the day period.
// What our own code put on the bus, at up to 200 positions in one request.
//
// A photo of a panel answers "what comes out of the glass"; this answers "what
// went in". Only the second one separates a sending fault from a panel that
// answers differently, and on this project's two panels that difference is the
// whole open question - a photo cannot tell them apart, because the camera sits
// in between and contributes its own white balance.
static void handleApiPixel() {
  const int x = s_server.hasArg("x") ? atoi(s_server.arg("x").c_str()) : 0;
  const int y = s_server.hasArg("y") ? atoi(s_server.arg("y").c_str()) : 0;
  int n = s_server.hasArg("n") ? atoi(s_server.arg("n").c_str()) : 1;
  const int dx = s_server.hasArg("dx") ? atoi(s_server.arg("dx").c_str()) : 1;
  const int dy = s_server.hasArg("dy") ? atoi(s_server.arg("dy").c_str()) : 0;
  if (n < 1) {
    n = 1;
  }
  if (n > 200) {
    n = 200;
  }
  String j;
  j.reserve(40 + (size_t)n * 26);
  int bw = 0;
  int bh = 0;
  const uint16_t *fb = guiShotRam(&bw, &bh);
  if (fb == nullptr) {
    s_server.send(200, "application/json; charset=utf-8", F("{\"error\":1}"));
    return;
  }
  j = F("{\"w\":");
  j += bw;
  j += F(",\"h\":");
  j += bh;
  j += F(",\"px\":[");
  for (int i = 0; i < n; i++) {
    const int px = x + dx * i;
    const int py = y + dy * i;
    if (i) {
      j += ',';
    }
    if (px < 0 || py < 0 || px >= bw || py >= bh) {
      j += F("null");
      continue;
    }
    const uint16_t w = fb[(size_t)py * bw + px];
    char s[8];
    snprintf(s, sizeof(s), "%04X", (unsigned)w);
    j += F("{\"x\":");
    j += px;
    j += F(",\"y\":");
    j += py;
    j += F(",\"v\":\"");
    j += s;
    j += F("\"}");
  }
  j += F("]}");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// GET /api/lcd.json?hs=0|1&vs=0|1
//
// The panel's HSYNC/VSYNC idle level, and the one place it can be changed while
// the panel runs. It belongs next to /api/px.json because the two are the halves
// of the same question: px.json says what went into the frame buffer, this one
// changes a setting of the scan and says what it is now.
//
// Both parameters are optional; without them nothing is changed and the answer
// is the state as it stands. "1" means idle low. The panel decides with the edge
// of its sync where a pixel's bits start, so this is a timing knob and not a
// cosmetic one - on the 7-inch panel it changes the colour cast, which is why it
// is on the web server instead of behind a build flag: four combinations, one
// image.
void handleApiLcd() {
  int hs = 1, vs = 1;
  bool ok = displaySyncPolarity(&hs, &vs);
  const bool set = s_server.hasArg("hs") || s_server.hasArg("vs");
  if (set && ok) {
    if (s_server.hasArg("hs")) {
      hs = atoi(s_server.arg("hs").c_str()) ? 1 : 0;
    }
    if (s_server.hasArg("vs")) {
      vs = atoi(s_server.arg("vs").c_str()) ? 1 : 0;
    }
    ok = displaySetSyncPolarity(hs, vs);
    displaySyncPolarity(&hs, &vs); // read back: the register is the truth
  }
  // snprintf and not "j += hs": the simulator's String stub has no operator+=
  // for a number, and int then converts to char - so the digit becomes a NUL byte
  // and the answer reads as an empty number. That is the simulator's stub, not the
  // panel, but a JSON answer that differs between the two is worth two lines.
  //
  // "changed" says whether anything was really changed, so it is 0 when there is no
  // panel behind the request even though parameters came in - an answer that claims
  // a change that did not happen is worse than no answer.
  char b[96];
  snprintf(b, sizeof(b), "{\"ok\":%d,\"hs\":%d,\"vs\":%d,\"changed\":%d}",
           ok ? 1 : 0, hs, vs, (set && ok) ? 1 : 0);
  s_server.send(200, "application/json; charset=utf-8", b);
}

void handleApiEnergy() {
  int period = 0;
  if (s_server.hasArg("zeitraum")) {
    const String z = s_server.arg("zeitraum");
    if (z == F("monat")) {
      period = 1;
    } else if (z == F("jahr")) {
      period = 2;
    } else if (z == F("gesamt")) {
      period = 3;
    }
  }
  float wh[5], autarky, ownShare;
  guiEnergyPeriod(period, wh, &autarky, &ownShare);

  // Own consumption is a difference of two meters and so needs both; consumption
  // and grid draw are meters in their own right. Where the device has none, the
  // figure is null and the browser leaves the row out - "0,0 kWh Verbrauch"
  // would read like a house that uses nothing at all.
  const DeviceCaps &caps = deviceState().caps;
  const bool ownOk = ruleOwnKnown(deviceState());

  String j;
  j.reserve(320);
  j += '{'; // not "= '{'": the simulator's String stub reads that as 123
  addTz(j);
  j += F("\"period\":\"");
  static const char *names[4] = {"day", "month", "year", "total"};
  j += names[period];
  j += F("\",\"unit\":\"Wh\",\"values\":{\"pv\":");
  addNum(j, wh[0], 0);
  j += F(",\"own\":");
  if (ownOk) {
    addNum(j, wh[1], 0);
  } else {
    j += F("null");
  }
  j += F(",\"feed\":");
  addNum(j, wh[2], 0);
  j += F(",\"draw\":");
  if (caps.gridMeter) {
    addNum(j, wh[3], 0);
  } else {
    j += F("null");
  }
  j += F(",\"load\":");
  if (caps.houseMeter) {
    addNum(j, wh[4], 0);
  } else {
    j += F("null");
  }
  j += F("},\"autarky\":");
  addNum(j, autarky, 1);
  j += F(",\"ownShare\":");
  addNum(j, ownShare, 1);
  j += F("}");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// GET /api/verlauf.json
//
// The 24 h ring the Verlauf page draws, as a flat list of numbers.
//
//   ts   unix seconds of the sample
//   v[]  six values: grid, consumption (incl. external), PV, external,
//        battery power, state of charge
//
// The values are one list per point, flattened, and a point that has no sample
// is null instead of six zeros - the chart then breaks its line there rather
// than drawing a dip to zero that never happened. First and last are the
// oldest and newest timestamp in the window.
void handleApiHistory() {
  const int n = guiHistoryPoints();

  // One reservation for the whole answer, so the String grows in a single step:
  // about 72 bytes per point (10 digits of timestamp, six numbers, punctuation)
  // plus the header.
  String j;
  j.reserve(800 + (size_t)n * 72);

  // The bytes themselves come out of web/RingJson.h, which is free of Arduino and
  // host-tested: the comma between two entries is what broke when it was decided
  // here by "has a sample been written" instead of by position. A ring with empty
  // slots at the front answered `nullnull`, and the page showed "Daten konnten
  // nicht geladen werden."
  ringjson::write(
      n, kTimeZone,
      [](int i, uint32_t *ts, float *v) {
        return guiHistoryPoint(i, ts, v);
      },
      [&j](const char *s) { j += s; });

  // The page asks every 5 s; the server library sends no cache headers of its
  // own, so say it here: an answer that a cache may keep is a stale drawing.
  s_server.sendHeader("Cache-Control", "no-store");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// The three pills under the panel's flow diagram, as the web page shows
// them: the word the panel shows (from the same tr() table, so the page
// cannot drift into a second wording) and a state index for the colour -
// 0 grey (nothing to say), 1 green, 2 orange, 3 red. The decisions are the
// ones refreshCb makes for ovSetState(); the answers they read come from
// flowState() (FlowLayout.h), the one place that decides them.
struct FlowPillWeb {
  const char *word;
  int state;
};

static void flowPillsWeb(const DeviceState &s, const FlowState &st,
                         FlowPillWeb pills[3]) {
  if (!s.haveData) {
    pills[0] = {"--", 0};
    pills[1] = {"--", 0};
    pills[2] = {"--", 0};
    return;
  }
  pills[0] = !st.buttons.erzeugungSagt
                 ? FlowPillWeb{tr(T_D_TEND_INACTIVE), 0}
                 : st.buttons.erzeugungDeckt
                       ? FlowPillWeb{tr(T_D_ROW_PRODUCTION), 1}
                       : FlowPillWeb{tr(T_D_ROW_PRODUCTION), 2};
  switch (st.buttons.haus) {
    case FLOW_HAUS_EXPORT:
      pills[1] = {tr(T_D_TEND_EXPORT), 3};
      break;
    case FLOW_HAUS_NETZ:
      pills[1] = {tr(T_D_TEND_MAINS), 2};
      break;
    case FLOW_HAUS_OHNE_QUELLE:
      pills[1] = {tr(T_D_TEND_INACTIVE), 0};
      break;
    default:
      pills[1] = {tr(T_D_TEND_SELF), 1};
      break;
  }
  if (!s.haveBattery) {
    pills[2] = {tr(T_D_TEND_NOBAT), 0};
  } else if (st.buttons.akkuLaedt) {
    pills[2] = {tr(T_D_TEND_CHARGE), 1};
  } else if (st.buttons.akkuEntlaedt) {
    pills[2] = {tr(T_D_TEND_DISCHARGE), 2};
  } else {
    pills[2] = {tr(T_D_TEND_STANDBY), 0};
  }
}

// The six edges of the web diagram, in the order pages.h draws them. Each
// entry is [active, reversed]: active = the line carries something (the
// panel's thresholds, from flowState()), reversed = the power runs against
// the direction the page draws by default. The browser only colours and
// points the arrows; it decides nothing about the flows.
static void flowEdgesWeb(const FlowState &st, int edges[6][2]) {
  edges[0][0] = st.fs.pvToHouse >= kFlowActiveW ? 1 : 0; // PV -> Haus
  edges[0][1] = 0;
  edges[1][0] = st.pvAnsNetz ? 1 : 0; // PV -> Netz
  edges[1][1] = 0;
  edges[2][0] = st.pvAnsAkku ? 1 : 0; // PV -> Akku
  edges[2][1] = 0;
  edges[3][0] = st.akkuInsHaus ? 1 : 0; // Akku -> Haus
  edges[3][1] = st.fs.houseToBattery >= kFlowActiveW ? 1 : 0;
  edges[4][0] = (st.akkuAnNetz || st.netzAnAkku) ? 1 : 0; // Akku -> Netz
  edges[4][1] = st.netzAnAkku ? 1 : 0;
  edges[5][0] = (st.netzInsHaus || st.hausInsNetz) ? 1 : 0; // Netz -> Haus
  edges[5][1] = st.hausInsNetz ? 1 : 0;
}

// Which node numbers the panel prints red: pv, house, grid, battery - the
// same rule refreshCb applies to its value labels (a real flow at the node
// and one of its lines carrying it), decided here so the browser only paints
// it. The panel blanks a number nothing carries; the web page keeps showing
// the measurement, in the idle colour, so red keeps meaning "carrying".
static void flowValueRedWeb(const DeviceState &s, const FlowState &st,
                            int red[4]) {
  const bool alle = !s.caps.isKnown();
  const bool showH = s.caps.houseMeter || alle;
  const bool showG = s.caps.gridMeter || alle;
  const bool showB = s.caps.battery || alle;
  red[0] = (s.haveData && ruleGenerationW(s) >= kFlowActiveW && st.pvTraegt)
               ? 1
               : 0;
  red[1] = (s.haveData && showH && ruleHouseW(s) >= kFlowActiveW &&
            st.hausTraegt)
               ? 1
               : 0;
  red[2] = (s.haveData && showG && fabsf(s.gridExchangeW) >= kFlowGridActiveW &&
            st.netzTraegt)
               ? 1
               : 0;
  red[3] = (s.haveData && showB && fabsf(s.batW) >= kFlowActiveW &&
            (st.akkuInsHaus || st.pvAnsAkku || st.netzAnAkku))
               ? 1
               : 0;
}

// GET /api/fluss.json
//
// The numbers behind panel page 1 (the flow diagram): the four node values
// in watts, the state of charge, which of the six drawn edges carries
// something and which way, and the three pills under the diagram with their
// words. Same source as the panel's page 1 - flowState() decides which lines
// carry, so the two pictures cannot disagree about whether a flow exists.
//
//   pv/house/grid/bat  watts; grid + = draw, bat + = discharging (panel signs)
//   soc                state of charge in %
//   e                  six [active, reversed] pairs, order as flowEdgesWeb()
//   v                  four [pv, house, grid, battery] red flags for the node
//                      numbers, order as the watts above
//   pills              word + colour state per pill, as on the panel
//   caps               which nodes exist (h = house meter, g = grid meter,
//                      b = battery); all three until the device is known
//   have/island        1/0
//
// The page rewrites itself from this answer every 10 s (the device poll
// interval); the answer is a few hundred bytes and costs no page reload.
static void handleApiFlow() {
  const DeviceState &s = deviceState();
  const FlowState st = flowState(s, false);
  int edges[6][2];
  flowEdgesWeb(st, edges);
  int red[4];
  flowValueRedWeb(s, st, red);
  FlowPillWeb pills[3];
  flowPillsWeb(s, st, pills);

  const bool alle = !s.caps.isKnown();
  String j;
  j.reserve(460);
  j = F("{");
  addTz(j);
  char b[16];
  j += F("\"have\":");
  addNum(j, s.haveData ? 1.0f : 0.0f, 0);
  j += F(",\"island\":");
  addNum(j, (s.islandMode && s.islandKnown) ? 1.0f : 0.0f, 0);
  j += F(",\"caps\":{\"h\":");
  addNum(j, (s.caps.houseMeter || alle) ? 1.0f : 0.0f, 0);
  j += F(",\"g\":");
  addNum(j, (s.caps.gridMeter || alle) ? 1.0f : 0.0f, 0);
  j += F(",\"b\":");
  addNum(j, (s.caps.battery || alle) ? 1.0f : 0.0f, 0);
  j += F("},\"pv\":");
  addNum(j, ruleGenerationW(s), 0);
  j += F(",\"house\":");
  addNum(j, ruleHouseW(s), 0);
  j += F(",\"grid\":");
  addNum(j, s.gridExchangeW, 0);
  j += F(",\"bat\":");
  addNum(j, s.batW, 0);
  j += F(",\"soc\":");
  addNum(j, s.socPct, 1);
  j += F(",\"e\":[");
  for (int i = 0; i < 6; i++) {
    if (i) {
      j += ',';
    }
    snprintf(b, sizeof(b), "[%d,%d]", edges[i][0], edges[i][1]);
    j += b;
  }
  j += F("],\"v\":[");
  for (int i = 0; i < 4; i++) {
    if (i) {
      j += ',';
    }
    snprintf(b, sizeof(b), "%d", red[i]);
    j += b;
  }
  j += F("],\"pills\":[");
  for (int i = 0; i < 3; i++) {
    if (i) {
      j += ',';
    }
    j += F("{\"w\":\"");
    j += pills[i].word;
    j += F("\",\"s\":");
    snprintf(b, sizeof(b), "%d", pills[i].state);
    j += b;
    j += F("}");
  }
  j += F("]}");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// --- /info: the panel's Info and Akku pages plus the device table -----------
//
// The 28 value texts of the three tables, formatted here the way the
// panel formats them (same branches: connection and identity always, the
// measured figures only once data has arrived, the "--" it starts from
// before that). One formatter for the page and for /api/info.json, so the
// two cannot show different texts - and the panel keeps its own copy in
// refreshCb, which is where the thresholds above already live twice. The
// third table's rows used to stand on the overview; formatted here they
// refresh with the rest instead of freezing at page load.

// 12 Info rows, 7 Akku rows, 9 device rows (the inverter status and the
// device name the overview's table started with are already rows of the
// Info table above - link and name - so they are not repeated here).
static const int kInfoCount = 28;

// kW with the panel Info page's thresholds: three decimals where the value
// is small, none where it runs away. "--" for a phase that is not finite.
static void fmtKwInfo(char *buf, size_t n, float kw) {
  if (!isfinite(kw)) {
    snprintf(buf, n, "--");
    return;
  }
  const float f = fabsf(kw);
  if (f >= 100000.0f) {
    fmtNumLang(buf, n, "%.0f kW", (double)kw);
  } else if (f >= 100.0f) {
    fmtNumLang(buf, n, "%.1f kW", (double)kw);
  } else {
    fmtNumLang(buf, n, "%.3f kW", (double)kw);
  }
}

// The 28 values in page order: the 12 Info rows, then the 7 Akku rows,
// then the 9 device rows. The label arrays in handleInfo() stand in the
// same order - the JSON answer and the page's spans are written from this
// one list.
static void formatInfoValues(const DeviceState &s, char vals[][80]) {
  static const char *const kInit[kInfoCount] = {
      "--", "--", "--", "--", "--", "-- s", "-- s", "-- kW", "-- kW",
      "-- °C", "-- °C", "-- Hz",
      "-- %", "--", "-- °C", "--", "--", "-- %", "--",
      "--", "--", "--", "-- s", "-- kB", "--", "--", "--", "-"};
  for (int i = 0; i < kInfoCount; i++) {
    snprintf(vals[i], 80, "%s", kInit[i]);
  }

  // Identity and connection: shown before the first measurement too.
  snprintf(vals[0], 80, "%s", s.deviceName[0] ? s.deviceName : "--");
  snprintf(vals[1], 80, "%s", s.firmwareVersion[0] ? s.firmwareVersion : "--");
  snprintf(vals[2], 80, "%s", device_host);
  snprintf(vals[3], 80, "%s", device_port);
  snprintf(vals[4], 80, "%s", s.connected ? tr(T_D_LINK_UP) : tr(T_D_LINK_DOWN));
  snprintf(vals[5], 80, tr(T_D_LASTDATA_AGO),
           s.lastUpdateMs ? (unsigned long)(millis() - s.lastUpdateMs) / 1000 : 0UL);
  snprintf(vals[6], 80, "%lu s", (unsigned long)(millis() / 1000));
  {
    char a[24], b[24], c[24];
    fmtKwInfo(a, sizeof(a), s.gridW[0] / 1000.0f);
    fmtKwInfo(b, sizeof(b), s.gridW[1] / 1000.0f);
    fmtKwInfo(c, sizeof(c), s.gridW[2] / 1000.0f);
    snprintf(vals[7], 80, "L1 %s  L2 %s  L3 %s", a, b, c);
  }
  {
    char a[24], b[24], c[24];
    fmtKwInfo(a, sizeof(a), s.genW[0] / 1000.0f);
    fmtKwInfo(b, sizeof(b), s.genW[1] / 1000.0f);
    fmtKwInfo(c, sizeof(c), s.extW / 1000.0f);
    snprintf(vals[8], 80, "A %s  B %s  S0 %s", a, b, c);
  }

  // The device table (9 rows, formerly the overview's last section minus
  // its first two: the inverter status and the device name repeat the
  // link and name rows of the Info table). Like the identity rows above,
  // these run before the first measurement. The firmware text goes out
  // raw here - the page HTML-escapes it and the JSON answer quotes it,
  // each at its own exit.
  {
    snprintf(vals[19], 80, "%s",
             s.firmwareVersion[0] ? s.firmwareVersion : "--");
    snprintf(vals[20], 80, "%s", panelVersionStr());
    snprintf(vals[21], 80, "%s", laufenderSlot());
    snprintf(vals[22], 80, "%lu s", (unsigned long)(millis() / 1000));
    snprintf(vals[23], 80, "%u kB", (unsigned)(ESP.getFreeHeap() / 1024));
    snprintf(vals[24], 80, "%s", sdStatusText());
    const uint32_t hz = sdSpiHz();
    if (hz == 0) {
      snprintf(vals[25], 80, "%s", tr(T_ROW_SDCLK_NONE));
    } else if (hz >= 1000000u) {
      snprintf(vals[25], 80, "%u MHz", (unsigned)(hz / 1000000u));
    } else {
      snprintf(vals[25], 80, "%u kHz", (unsigned)(hz / 1000u));
    }
    // The one thing the user needs and the panel display itself does not
    // show: how to reach this page.
    if (WiFi.status() == WL_CONNECTED) {
      snprintf(vals[26], 80, "%s", WiFi.localIP().toString().c_str());
    } else {
      snprintf(vals[26], 80, "--");
    }
    snprintf(vals[27], 80, "%s", s_mdnsStarted ? "rct-panel.local" : "-");
  }

  if (!s.haveData) {
    return; // the measured rows keep the panel's starting texts
  }
  fmtNumLang(vals[9], 80, "%.1f °C", (double)s.coreTemp);
  fmtNumLang(vals[10], 80, "%.1f °C", (double)s.heatSinkTemp);
  fmtNumLang(vals[11], 80, "%.2f Hz", (double)s.gridHz[0]);

  fmtNumLang(vals[12], 80, "%.0f %%", (double)s.socPct);
  // Battery sign as on the Akku page: charging "+", discharging "-".
  fmtNumLang(vals[13], 80, "%+.3f kW  %.1f A  %.1f V", (double)(-s.batW / 1000.0f),
             (double)(-s.batA), (double)s.batV);
  fmtNumLang(vals[14], 80, "%.1f °C", (double)s.batteryTemp);

  if (s.nextCalibTs) {
    const time_t calib = (time_t)s.nextCalibTs;
    struct tm tmv;
    localtime_r(&calib, &tmv);
    char date[16];
    strftime(date, sizeof(date), langDateFmt(), &tmv);
    const time_t nowT = time(nullptr);
    if (nowT > 1000000000) { // synced (epoch after 2001-09-09)
      const long days = (long)((calib - nowT) / 86400);
      if (days < 0) {
        snprintf(vals[15], 80, tr(T_D_CALIB_OVERDUE), date);
      } else if (days == 0) {
        snprintf(vals[15], 80, tr(T_D_CALIB_TODAY), date);
      } else {
        snprintf(vals[15], 80, tr(T_D_CALIB_DAYS), date, days);
      }
    } else {
      snprintf(vals[15], 80, "%s", date);
    }
  }

  fmtNumLang(vals[16], 80, "%.0f", (double)s.batteryCycles);
  fmtNumLang(vals[17], 80, "%.1f %%", (double)s.batterySoh);
  if (!s.haveBattery) {
    snprintf(vals[18], 80, "%s", tr(T_D_TEND_NOBAT));
  } else {
    // One line here; the panel breaks before the raw word because its row
    // is 280 px wide. The word that decided the state is the newer one
    // when it answered, the older one otherwise - same choice as there.
    char tmp[64];
    batstatus::decode(s.batteryStatus, s.batteryStatus2, s.batW, tmp, sizeof(tmp));
    const uint32_t raw = s.batteryStatus2 ? s.batteryStatus2 : s.batteryStatus;
    snprintf(vals[18], 80, "%s (0x%04lX)", tmp, (unsigned long)raw);
  }
}

// One JSON string, escaped. The value texts reach here only through
// formatInfoValues - device name and firmware version among them, which
// come from the device and may hold a quote. UTF-8 bytes pass through:
// JSON text is Unicode, and the answer goes out as UTF-8.
static void jsonAddString(String &j, const char *s) {
  j += '"';
  for (const char *p = s; *p; p++) {
    const unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      j += '\\';
      j += (char)c;
    } else if (c == '\n') {
      j += F("\\n");
    } else if (c == '\r') {
      j += F("\\r");
    } else if (c == '\t') {
      j += F("\\t");
    } else if (c < 0x20) {
      char u[8];
      snprintf(u, sizeof(u), "\\u%04x", c);
      j += u;
    } else {
      j += (char)c;
    }
  }
  j += '"';
}

// GET /api/info.json - the 28 value texts of /info, in page order. Finished
// texts, not numbers: formatting them is the panel's job (the same code
// writes the page), so the browser only puts them into the cells.
static void handleApiInfo() {
  const DeviceState &s = deviceState();
  static char vals[kInfoCount][80]; // one request at a time: the server is
                                    // pumped from loop(), never re-entered
  formatInfoValues(s, vals);
  String j;
  j.reserve(1800);
  j += F("{\"v\":[");
  for (int i = 0; i < kInfoCount; i++) {
    if (i) {
      j += ',';
    }
    jsonAddString(j, vals[i]);
  }
  j += F("]}");
  s_server.sendHeader("Cache-Control", "no-store");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// GET /info - the panel's Info page and Akku page as two tables, then the
// device table that used to end the overview.
//
// The page ships with the current texts filled in (correct before any
// script runs); the small info script then refreshes the values every
// 10 s from /api/info.json - the device poll interval, as the flow
// diagram on / does. Labels and headings are the panel's own texts, so
// this page cannot drift into a second wording for the same row.
void handleInfo() {
  static const LangId kInfoId[12] = {
      T_D_IF_NAME, T_D_IF_SOFTWARE, T_D_IF_HOST,  T_D_IF_PORT,
      T_D_IF_LINK, T_D_IF_LASTDATA, T_D_IF_UPTIME, T_D_IF_L1,
      T_D_IF_PV,   T_D_IF_CORE,     T_D_IF_HEATSINK, T_D_IF_FREQ};
  static const LangId kAkkuId[7] = {T_D_BA_SOC,    T_D_BA_POWER, T_D_BA_TEMP,
                                    T_D_BA_CALIB,  T_D_BA_CYCLES, T_D_BA_SOH,
                                    T_D_BA_STATUS};
  static const LangId kDeviceId[9] = {T_ROW_CONTROLLER, T_ROW_FW_PANEL,
                                      T_ROW_FW_SLOT,    T_ROW_UPTIME,
                                      T_ROW_FREEMEM,    T_ROW_SDCARD,
                                      T_ROW_SDCLK,      T_ROW_ADDR,
                                      T_ROW_ADDR_NAME};
  const DeviceState &s = deviceState();
  static char vals[kInfoCount][80]; // see handleApiInfo
  formatInfoValues(s, vals);

  String b;
  b.reserve(3400);
  auto section = [&b, &vals](LangId head, const LangId *ids, int first, int n) {
    b += F("<h2>");
    b += tr(head);
    b += F("</h2><table>");
    for (int i = 0; i < n; i++) {
      char eb[256];
      escape(vals[first + i], eb, sizeof(eb));
      b += F("<tr><td class=\"k\">");
      b += tr(ids[i]);
      b += F("</td><td class=\"v\"><span class=\"iv\">");
      b += eb;
      b += F("</span></td></tr>");
    }
    b += F("</table>");
  };
  section(T_D_HEAD_INFO, kInfoId, 0, 12);
  section(T_D_HEAD_BATTERY, kAkkuId, 12, 7);
  section(T_H_DEVICE, kDeviceId, 19, 9);

  sendNavPage(tr(T_PAGE_INFO), "/info", b, nullptr, false, false, true);
}

// The flow diagram (panel page 1) as markup for the overview page.
//
// The page ships with this moment's values filled in - node numbers in the
// panel's own format (fmtPower), lines already coloured and pointed the way
// the power flows - so it reads correctly without JavaScript. The flow
// script (web::kFlowScript in pages.h) then redraws it from /api/fluss.json
// every 10 s, the device poll interval. The panel's share is one handler and
// a few hundred bytes per refresh; the drawing is the browser's.
//
// Geometry: a fixed viewBox the browser scales, modelled on the panel's
// ring - the house is the hub, PV, grid and battery stand on a circle
// around it, the spokes to the hub are straight and the three outer ways
// follow the circle. The node icons stand centred in their circles at
// 80 %, leaving the panel's margin of white to the rim; the power values
// stand OUTSIDE the circles at the panel's own offsets (UiFlow's
// pvValDx/Dy and theirs: the number's middle moved from its node, PV to
// the lower left, grid and battery to the lower right, the house to the
// right of the battery spoke), red where the panel prints red
// (flowValueRedWeb), grey where it would blank the number. Only the
// battery's state of charge stays inside its node, as on the panel.
// Every edge path carries its midpoint vertex, where
// the chevron sits (marker-mid) as the panel's arrowhead sits on its
// sector's middle, and both directions in data-f/data-r (an arc's sweep
// flag flips with its direction, so swapping ends alone would not do).
// Nodes and lines a device does not have (no house meter, no battery) go
// out hidden and stay hidden: the same caps answer governs both. The node
// labels are icons, drawn as SVG paths - the panel's glyphs live in its
// own icon font, which a browser does not have.
static void buildFlowDiagram(String &b) {
  const DeviceState &s = deviceState();
  const FlowState st = flowState(s, false);
  int edges[6][2];
  flowEdgesWeb(st, edges);
  int red[4];
  flowValueRedWeb(s, st, red);
  FlowPillWeb pills[3];
  flowPillsWeb(s, st, pills);
  const bool alle = !s.caps.isKnown();
  const bool showH = s.caps.houseMeter || alle;
  const bool showG = s.caps.gridMeter || alle;
  const bool showB = s.caps.battery || alle;
  const bool eshow[6] = {showH, showG, showB, showH && showB,
                        showG && showB, showH && showG};

  b.reserve(3400);
  b += F("<style>"
         ".fl{width:100%;height:auto;display:block}"
         ".node{fill:#fff;stroke:#9aa5b1;stroke-width:1.5}"
         ".ico{fill:none;stroke:#565656;stroke-width:2;stroke-linecap:round;stroke-linejoin:round}"
         ".ico3{stroke-width:3.2}"
         ".icof{fill:#565656;stroke:none}"
         ".icof.islOff{fill:#ca0c0f}"
         ".nv{font-size:13px;font-weight:600;fill:#565656;text-anchor:middle}"
         ".nv.on{fill:#ca0c0f}"
         ".pills{display:flex;gap:6px;margin-top:10px}"
         ".pill{flex:1;text-align:center;border-radius:8px;padding:9px 4px;"
         "font-size:14px;background:#454545;color:#fff}"
         ".pill.p1{background:#3ec97a;color:#fff}"
         ".pill.p2{background:#f0a202;color:#fff}"
         ".pill.p3{background:#ca0c0f;color:#fff}"
         "</style>");
  // The viewBox reaches past the ring on both sides: the PV and grid
  // values stand outside their nodes, at the panel's offsets, and a
  // kilowatt figure centred 53/58 px from its node would clip at the
  // ring's own width.
  b += F("<div class=\"chart\"><svg class=\"fl\" viewBox=\"-28 0 416 324\" role=\"img\">");
  b += F("<defs>");
  // Open chevrons, not filled triangles: the panel's arrowheads are two
  // strokes straddling the line, tip on it - same mark here, at the path's
  // midpoint vertex (marker-mid), pointing along the flow.
  b += F("<marker id=\"mOn\" viewBox=\"0 0 10 10\" refX=\"8\" refY=\"5\" "
         "markerUnits=\"userSpaceOnUse\" markerWidth=\"11\" markerHeight=\"11\" "
         "orient=\"auto\"><path d=\"M1.5,1 L8.5,5 L1.5,9\" fill=\"none\" stroke=\"#ca0c0f\" "
         "stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/></marker>");
  b += F("<marker id=\"mOff\" viewBox=\"0 0 10 10\" refX=\"8\" refY=\"5\" "
         "markerUnits=\"userSpaceOnUse\" markerWidth=\"11\" markerHeight=\"11\" "
         "orient=\"auto\"><path d=\"M1.5,1 L8.5,5 L1.5,9\" fill=\"none\" stroke=\"#9aa5b1\" "
         "stroke-width=\"1.8\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/></marker>");
  b += F("</defs>");

  // The ring itself, behind the sectors: the panel draws it whenever the
  // house and the grid are there, so the diagram keeps its shape even when
  // nothing is moving. The three outer edges below lie on it and colour
  // their sector over it. It is a circle - centre (180,147), radius 121 -
  // so all three arcs share one centre instead of following an ellipse
  // around the hub, and the spokes to the outer nodes stand 120 degrees
  // apart: the battery straight down, PV and grid up-left and up-right.
  if (showH && showG) {
    b += F("<circle cx=\"180\" cy=\"147\" r=\"121\" fill=\"none\" "
           "stroke=\"#ccd1d8\" stroke-width=\"1.5\"/>");
  }

  // The six edges, forward and reversed, order as flowEdgesWeb(): PV->Haus,
  // PV->Netz, PV->Akku, Akku->Haus, Akku->Netz, Netz->Haus. The hub stands
  // at the circle's centre (180,147); the outer nodes - PV (75.2,86.5),
  // grid (284.8,86.5), battery (180,268) - stand on the circle 120 degrees
  // apart, so the outer ways are its arcs, halved at their middles
  // (180,26), (75.2,207.5) and (284.8,207.5) for the chevron. Ends run to
  // the node centres; the circles, drawn after, cover them.
  static const char kF[6][64] = {
      "M75.2,86.5 L127.6,116.8 L180,147",
      "M75.2,86.5 A121,121 0,0,1 180,26 A121,121 0,0,1 284.8,86.5",
      "M75.2,86.5 A121,121 0,0,0 75.2,207.5 A121,121 0,0,0 180,268",
      "M180,268 L180,207.5 L180,147",
      "M180,268 A121,121 0,0,0 284.8,207.5 A121,121 0,0,0 284.8,86.5",
      "M284.8,86.5 L232.4,116.8 L180,147",
  };
  static const char kR[6][64] = {
      "M180,147 L127.6,116.8 L75.2,86.5",
      "M284.8,86.5 A121,121 0,0,0 180,26 A121,121 0,0,0 75.2,86.5",
      "M180,268 A121,121 0,0,1 75.2,207.5 A121,121 0,0,1 75.2,86.5",
      "M180,147 L180,207.5 L180,268",
      "M284.8,86.5 A121,121 0,0,1 284.8,207.5 A121,121 0,0,1 180,268",
      "M180,147 L232.4,116.8 L284.8,86.5",
  };
  char lb[384];
  for (int i = 0; i < 6; i++) {
    snprintf(lb, sizeof(lb),
             "<path id=\"e%d\" d=\"%s\" data-f=\"%s\" data-r=\"%s\" fill=\"none\" "
             "stroke=\"%s\" stroke-width=\"2.5\" marker-mid=\"url(#%s)\"%s/>",
             i, edges[i][1] ? kR[i] : kF[i], kF[i], kR[i],
             edges[i][0] ? "#ca0c0f" : "#9aa5b1",
             edges[i][0] ? "mOn" : "mOff",
             eshow[i] ? "" : " style=\"display:none\"");
    b += lb;
  }

  char v[24];
  auto nodeText = [&b](const char *id, int x, int y, const char *cls,
                       const char *t) {
    char tb[96];
    if (id != nullptr) {
      snprintf(tb, sizeof(tb), "<text id=\"%s\" x=\"%d\" y=\"%d\" class=\"%s\">%s</text>",
               id, x, y, cls, t);
    } else {
      snprintf(tb, sizeof(tb), "<text x=\"%d\" y=\"%d\" class=\"%s\">%s</text>",
               x, y, cls, t);
    }
    b += tb;
  };
  auto power = [&v](bool show, float w) -> const char * {
    if (show) {
      fmtPower(v, sizeof(v), w);
    } else {
      strlcpy(v, "--", sizeof(v));
    }
    return v;
  };

  // PV - the node that always exists: the panel's sun-over-panel glyph
  // (dome and rays above a panel divided into four cells), centred in its
  // circle at 80 %. Its value stands outside, lower left (pvValDx -53,
  // pvValDy 29; the y here is the baseline, the panel's dy is the label's
  // top, 11 px above it at this font size).
  b += F("<g id=\"nPv\"><circle cx=\"75.2\" cy=\"86.5\" r=\"30\" class=\"node\"/>");
  b += F("<g class=\"ico ico3\" transform=\"translate(75.2 86.5) scale(0.8) "
         "translate(-66 -98)\">"
         "<path d=\"M59,89 A7.5,7.5 0 0,1 73,89\"/>"
         "<path d=\"M49,83 L54,83 M78,83 L83,83 M52,95 L55,92 "
         "M80,95 L77,92 M66,93 L66,97\"/>"
         "<path d=\"M52,101 L80,101 L83,115 L49,115 Z M66,101 L66,115 "
         "M51,108 L81,108\"/>"
         "</g>");
  nodeText("vPv", 22, 127, red[0] ? "nv on" : "nv",
           power(s.haveData, ruleGenerationW(s)));
  b += F("</g>");

  // Grid. The glyph is the panel's own: GuiApp draws MDI
  // "transmission-tower" (kFlowGridIcon) from its icon font, so the same
  // path stands here, filled, scaled from its 24-unit box into the node.
  // The hand-drawn pylon it replaced had two full crossbars and an X brace
  // - a different sign than the panel's.
  //
  // Island mode (grid gone) swaps in the panel's second glyph, MDI
  // "transmission-tower-off", in FLOW_RED, and puts the warning triangle
  // on the house-grid connector - the same two marks the panel makes
  // (LV_SYMBOL_WARNING above that connector, the crossed-out tower in
  // the node). The flag arrives with the device group, so both stay
  // hidden until the device has answered once, as on the panel. The
  // flow script swaps the two tower paths from /api/fluss.json's island
  // field; the browser decides nothing here either.
  const bool isl = s.islandMode && s.islandKnown && showG;
  snprintf(lb, sizeof(lb),
           "<g id=\"nGrid\"%s><circle cx=\"284.8\" cy=\"86.5\" r=\"30\" class=\"node\"/>",
           showG ? "" : " style=\"display:none\"");
  b += lb;
  b += F("<g transform=\"translate(284.8 86.5) scale(1.15) translate(-12 -12)\">"
         "<path id=\"gridTower\" class=\"icof\" d=\"M8.28,5.45L6.5,4.55L7.76,2H16.23L17.5,4.55"
         "L15.72,5.44L15,4H9L8.28,5.45M18.62,8H14.09L13.3,5H10.7L9.91,8H5.38"
         "L4.1,10.55L5.89,11.44L6.62,10H17.38L18.1,11.45L19.89,10.56L18.62,8"
         "M17.77,22H15.7L15.46,21.1L12,15.9L8.53,21.1L8.3,22H6.23L9.12,11"
         "H11.19L10.83,12.35L12,14.1L13.16,12.35L12.81,11H14.88L17.77,22"
         "M11.4,15L10.5,13.65L9.32,18.13L11.4,15M14.68,18.12L13.5,13.64"
         "L12.6,15L14.68,18.12Z\"");
  if (isl) {
    b += F(" style=\"display:none\"");
  }
  b += F("/>"
         "<path id=\"gridTowerOff\" class=\"icof islOff\" "
         "d=\"M22.1 21.5L2.4 1.7L1.1 3L6.1 8H5.4L4.1 10.5L5.9 11.4L6.6 10"
         "H8.1L9.1 11L6.2 22H8.3L8.5 21.1L12 15.9L15.5 21.1L15.7 22H17.8"
         "L17 18.8L20.9 22.7L22.1 21.5M9.3 18.1L10.5 13.6L11.4 14.9L9.3 18.1"
         "M14.7 18.1L12.6 15L12.8 14.7L14.1 16L14.7 18.1M14.2 11H14.9"
         "L15.1 11.9L14.2 11M14.1 8H18.6L19.9 10.6L18.1 11.5L17.4 10H13.2"
         "L10.2 7L10.7 5H13.3L14.1 8M8.4 5.2L6.9 3.7L7.8 2H16.3L17.6 4.5"
         "L15.8 5.4L15 4H9L8.4 5.2Z\"");
  if (!isl) {
    b += F(" style=\"display:none\"");
  }
  b += F("/></g>");
  // Outside, lower right (gridValDx 58, gridValDy 28), mirrored to the PV.
  nodeText("vGrid", 343, 126, red[2] ? "nv on" : "nv",
           power(s.haveData && showG, s.gridExchangeW));
  b += F("</g>");
  // The warning triangle, centred above the house-grid connector's
  // midpoint (232.4,116.8) - the panel centres its warning on that
  // connector too. It needs both ends of the connector, house and grid.
  snprintf(lb, sizeof(lb),
           "<g id=\"isl\"%s>"
           "<path d=\"M232.4,81 L244,101 L220.8,101 Z\" fill=\"none\" "
           "stroke=\"#ca0c0f\" stroke-width=\"2.2\" stroke-linejoin=\"round\"/>"
           "<path d=\"M232.4,90 L232.4,96.5\" stroke=\"#ca0c0f\" "
           "stroke-width=\"2.2\" stroke-linecap=\"round\"/>"
           "<circle cx=\"232.4\" cy=\"99\" r=\"1.3\" fill=\"#ca0c0f\"/></g>",
           (isl && showH) ? "" : " style=\"display:none\"");
  b += lb;

  // House - the hub.
  snprintf(lb, sizeof(lb),
           "<g id=\"nHouse\"%s><circle cx=\"180\" cy=\"147\" r=\"34\" class=\"node\"/>",
           showH ? "" : " style=\"display:none\"");
  b += lb;
  // The house glyph is centred in its circle now that the value has moved
  // out (the panel centres it too); the value stands lower right
  // (hubValDx 53, hubValDy 29), right of the battery spoke.
  b += F("<path class=\"icof\" transform=\"translate(180 147) scale(0.8) "
         "translate(-180 -140)\" d=\"M180,125 L198,139 L194,139 L194,155 "
         "L186,155 L186,145 L174,145 L174,155 L166,155 L166,139 L162,139 Z\"/>");
  nodeText("vHouse", 233, 187, red[1] ? "nv on" : "nv",
           power(s.haveData && showH, ruleHouseW(s)));
  b += F("</g>");

  // Battery: icon (at 80 %, still above the middle) and state of charge
  // inside the node, as on the panel; the power stands outside to the
  // lower right (batValDx 60, batValDy 19), not centred under the node -
  // there is no room under it, the node is the ring's lowest point.
  snprintf(lb, sizeof(lb),
           "<g id=\"nBat\"%s><circle cx=\"180\" cy=\"268\" r=\"30\" class=\"node\"/>",
           showB ? "" : " style=\"display:none\"");
  b += lb;
  b += F("<g transform=\"translate(181 257.5) scale(0.8) translate(-181 -257.5)\">");
  b += F("<g class=\"ico\"><rect x=\"166\" y=\"250\" width=\"26\" height=\"15\" rx=\"2\"/></g>");
  b += F("<rect x=\"192\" y=\"254.5\" width=\"4\" height=\"6\" class=\"icof\"/>");
  b += F("<rect x=\"169\" y=\"253\" width=\"17\" height=\"9\" class=\"icof\"/>");
  b += F("</g>");
  char soc[16];
  if (s.haveData && showB) {
    snprintf(soc, sizeof(soc), "%.0f %%", (double)s.socPct);
  } else {
    soc[0] = '\0';
  }
  nodeText("vSoc", 180, 284, "nv", soc);
  nodeText("vBat", 240, 298, red[3] ? "nv on" : "nv",
           power(s.haveData && showB, s.batW));
  b += F("</g>");

  b += F("</svg></div>");

  // The three pills under the diagram, words as on the panel; the colours
  // in the style above are the panel's too (COL_OK, ST_ORANGE, FLOW_RED
  // and COL_BAR in GuiApp.cpp), not web colours of our own.
  b += F("<div class=\"pills\">");
  for (int i = 0; i < 3; i++) {
    char eb[48];
    escape(pills[i].word, eb, sizeof(eb));
    snprintf(lb, sizeof(lb), "<span class=\"pill p%d\" id=\"pill%d\">%s</span>",
             pills[i].state, i, eb);
    b += lb;
  }
  b += F("</div>");

}

// GET /fluss - the Energy page: the overview's four day cards at
// the top, then the panel's energy bars by period (the section that used
// to stand on the overview) under their own "Overview" heading - the word
// the panel gives the page these bars came from. The chart script
// (kScript) draws the bars from /api/energie.json, as it did on the
// overview; the flow diagram that shared this route's name has moved to
// the overview, where its script went with it.
void handleFlow() {
  String b;
  b.reserve(1500);
  buildDayCards(b);
  b += F("<h2>");
  b += tr(T_D_HEAD_OVERVIEW);
  b += F("</h2>");
  buildEnergyBars(b);
  sendNavPage(tr(T_PAGE_FLOW), "/fluss", b, nullptr, true);
}

// GET /verlauf - the 24 h line chart and the history browser.
//
// The page carries the words, the colours, the date format and the 23 column
// names of the CSV; the drawing and the whole calculation happen in the browser
// (web::kLogic and web::kScript). That is what keeps the drawing code and the
// buffer it would need off the panel: the numbers of a month are a difference
// of two counters out of a file the panel has already written, and doing that
// per request would cost the panel a pass over a megabyte of card.
void handleVerlauf() {
  String b;
  b.reserve(2600);
  // The range: the ring in the panel's memory, or a period out of the files.
  {
    static const char *kRange[4] = {"live", "day", "week", "month"};
    static const LangId kRangeId[4] = {T_RANGE_LIVE, T_RANGE_DAY,
                                       T_RANGE_WEEK, T_RANGE_MONTH};
    b += F("<div class=\"seg\" id=\"range\">");
    for (int i = 0; i < 4; i++) {
      b += F("<button");
      if (i == 0) {
        b += F(" class=\"on\"");
      }
      b += F(" data-r=\"");
      b += kRange[i];
      b += F("\">");
      b += tr(kRangeId[i]);
      b += F("</button>");
    }
    b += F("</div>");
  }
  // Step back and forth. Hidden while the 24 h view is on: it has no past in it
  // that is not already shown.
  b += F("<div class=\"nav\" id=\"nav\" style=\"display:none\">");
  b += F("<button class=\"btn gray\" id=\"prev\" title=\"");
  b += tr(T_BTN_PREV);
  b += F("\">&lsaquo;</button>");
  b += F("<span id=\"rangetext\"></span>");
  b += F("<button class=\"btn gray\" id=\"next\" title=\"");
  b += tr(T_BTN_NEXT);
  b += F("\">&rsaquo;</button>");
  b += F("</div>");

  // The heading follows the range (24 h, day, week, month): the script
  // rewrites it from the data-t* words on #verlauf when the range changes,
  // so the page does not keep saying "24 h" over a week view.
  b += F("<h2 id=\"charttitle\">");
  b += tr(T_D_HEAD_GRAPH);
  b += F("</h2>");
  static const LangId kSerId[kChartSeries] = {
      T_D_SER_GRID, T_D_SER_CONSUMPTION, T_D_SER_PV,
      T_D_SER_EXT,  T_D_SER_BATTERY,      T_D_SER_SOC};
  b += F("<div id=\"verlauf\" data-sep=\"");
  b += langDecPoint();
  b += F("\" data-col=\"");
  for (int i = 0; i < kChartSeries; i++) {
    if (i > 0) {
      b += F(",");
    }
    // The colour the way the browser writes it: six hex digits, no 0x.
    char hex[8];
    snprintf(hex, sizeof(hex), "%06x", (unsigned)kChartColor[i]);
    b += hex;
  }
  b += F("\" data-lab=\"");
  for (int i = 0; i < kChartSeries; i++) {
    if (i > 0) {
      b += F("|");
    }
    b += tr(kSerId[i]);
  }
  // The date order follows the language, not the logic: the browser fills in
  // {Y}, {M} and {D} and nothing else. The short pattern is the same without
  // the year, for the days along the bottom of a week or a month.
#if defined(RCT_LANG_EN)
  b += F("\" data-dfmt=\"{Y}-{M}-{D}\" data-sfmt=\"{M}-{D}\"");
#else
  b += F("\" data-dfmt=\"{D}.{M}.{Y}\" data-sfmt=\"{D}.{M}.\"");
#endif
  // The column names of the CSV, from the code that writes them, so they cannot
  // go stale. The browser reads the rows by name, so the order may change; and
  // a row that is shorter than this list is one from before the sums were added
  // to the format, which the page then names.
  b += F("\" data-cols=\"");
  b += csvrow::kHeader;
  b += F("\" data-stampfmt=\"");
  b += tr(T_NOTE_UPDATED);
  b += F("\" data-live=\"");
  b += tr(T_NOTE_LIVE);
  b += F("\" data-load=\"");
  b += tr(T_NOTE_LOADING);
  b += F("\" data-old=\"");
  b += tr(T_NOTE_OLD_SUMS);
  b += F("\" data-none=\"");
  b += tr(T_NOTE_NO_DATA);
  b += F("\" data-nofile=\"");
  b += tr(T_NOTE_NO_FILE);
  b += F("\" data-tlive=\"");
  b += tr(T_D_HEAD_GRAPH);
  b += F("\" data-tday=\"");
  b += tr(T_D_HEAD_DAY);
  b += F("\" data-tweek=\"");
  b += tr(T_D_HEAD_WEEK);
  b += F("\" data-tmonth=\"");
  b += tr(T_D_HEAD_MONTH);
  b += F("\" data-gap1=\"");
  b += tr(T_D_GAP_ONE);
  b += F("\" data-gapn=\"");
  b += tr(T_D_GAP_MANY);
  b += F("\" data-err=\"");
  b += tr(T_ERR_LOAD_FAILED);
  b += F("\"></div>");
  b += F("<div id=\"hinweis\" data-old=\"");
  b += tr(T_NOTE_OLD_SUMS);
  b += F("\"></div>");
  // The gap sentence, filled in by the browser: the empty slots of the ring, or
  // the missing samples between two timestamps in a file.
  b += F("<div id=\"luecken\"></div>");
  // The energy of the chosen period, over the same five bars as the Energy page.
  // Wording, colours and both rates come out of one function, so the two pages
  // cannot drift apart.
  b += F("<div id=\"periode\"");
  addBarAttrs(b);
  b += F("></div>");
  b += F("<p class=\"stamp\">");
  b += tr(T_NOTE_REFRESHED);
  b += F("</p>");
  sendNavPage(tr(T_PAGE_VERLAUF), "/verlauf", b, nullptr, true);
}

// ---------------------------------------------------------------------------
// Listings
// ---------------------------------------------------------------------------

void renderList(const char *title, const char *nav, const char *dir, bool csv,
                const char *refreshTag = nullptr);

// The card belongs to the worker task, so the web task never reads it. The worker
// keeps a listing per directory up to date instead, and this handler answers from
// that cache - which is why the page appears in the same pass the request arrived
// in.
//
// The obvious alternative, "ask here, answer on the next loop pass", does not work
// with this WebServer: handleClient() drops its client as soon as the handler
// returns, and WiFiClient's assignment calls stop() on the old socket. A handler
// that sends nothing therefore has no connection left to answer on, and the
// browser gets an empty reply. Hence the cache, and a 503 while it is still cold.
void askListing(const char *title, const char *nav, const char *dir, bool csv,
                const char *refreshTag = nullptr, bool freshList = false) {
  sdRequestListing(dir, freshList);
  const int n = sdListingText(dir, s_listing, sizeof(s_listing) - 1);
  if (n == kListingUnavailable) {
    sendMsg(503, tr(T_ERR_SD_UNREADABLE));
    return;
  }
  s_listingLen = n > 0 ? (size_t)n : 0;
  renderList(title, nav, dir, csv, refreshTag);
}

// Both lists look the same; only the directory, the route and the wording
// differ. csvCol != nullptr marks the CSV list (download link, tail offered).
//
// Single characters go in as `b += '/'`, never as F('/'): F() is the macro for
// a *string* literal in flash and hands on its address, so F('/') passes the
// pointer value 0x2F. That compiles, strlen() then reads from address 47, and
// the panel reboots with a LoadProhibited - which is what the first build on the
// wall did, the moment someone opened /daten or /bilder.
void renderList(const char *title, const char *nav, const char *dir, bool csv,
                const char *refreshTag) {
  String b;
  b.reserve(2400);
  // A note with a value in it: the sentence is in src/i18n, the value (a route
  // or a directory) goes in as a %s.
  char note[300];
  // Before the loop below, not after: that loop overwrites the line breaks in
  // place, so afterwards the last byte is always '\0' and the check would claim
  // a full buffer on every page that has files at all.
  const bool listingTruncated =
      s_listingLen > 0 && s_listing[s_listingLen - 1] != '\n';
  // The section heading the other pages carry (and that the capture form
  // below already had): the page word as <h2> over its list.
  b += F("<h2>");
  b += title;
  b += F("</h2>");
  if (s_listingLen == 0) {
    snprintf(note, sizeof(note), tr(T_NOTE_EMPTY), dir);
    b += F("<div class=\"note\">");
    b += note;
    b += F("</div>");
  } else {
    b += F("<ul class=\"plain\">");
    char *line = s_listing;
    while (line != nullptr && *line != '\0') {
      char *nl = strchr(line, '\n');
      if (nl != nullptr) {
        *nl = '\0';
      }
      // "name|size|epoch" - the pipe cannot occur in a FAT name. The size is the
      // field *between* the two pipes; reading the one behind the second pipe
      // gives the timestamp, which is a nine- to ten-digit number and turns a
      // 19 kB file into "1707,8 MB" (that is what the page showed).
      char *bar1 = strchr(line, '|');
      if (bar1 != nullptr) {
        *bar1 = '\0';
        char *bar2 = strchr(bar1 + 1, '|');
        uint32_t size = 0;
        if (bar2 != nullptr) {
          *bar2 = '\0';
          size = (uint32_t)strtoul(bar1 + 1, nullptr, 10);
        }
        // A name that tries to climb out of the directory is not rendered as a
        // link. The download route checks the prefix anyway.
        const bool safeName =
            strstr(line, "..") == nullptr && line[0] != '/' &&
            strchr(line, '\\') == nullptr;
        char name[48];
        escape(line, name, sizeof(name));
        char sz[20];
        humanSize(size, sz, sizeof(sz));
        b += F("<li><div class=\"g\"><b>");
        b += name;
        b += F("</b></div><span class=\"m\">");
        b += sz;
        b += F("</span> ");
        if (safeName) {
          b += F("<a class=\"btn\" href=\"");
          b += nav;
          b += '/';
          b += name;
          b += "\">";
          b += csv ? tr(T_LINK_LOAD) : tr(T_LINK_VIEW);
          b += F("</a>");
        }
        b += F("</li>");
      }
      line = nl != nullptr ? nl + 1 : nullptr;
    }
    b += F("</ul>");

    // The worker fills a fixed buffer; a full one ends mid-line and means there
    // are more files than fit. Say so instead of showing a silently short list.
    if (listingTruncated) {
      snprintf(note, sizeof(note), tr(T_NOTE_TRUNC), nav);
      b += F("<div class=\"note\">");
      b += note;
      b += F("</div>");
    }
  }

  if (!csv) {
    // Taking a picture belongs under the picture list: whoever is reading the
    // list wants the next picture without walking over to the device. Behind the
    // code like every other write - a screenshot puts 691 kB onto the card.
    //
    // Without the 5 s countdown the panel's own button has. There the delay buys
    // time to navigate to the page to be photographed; here the browser is
    // already showing it, so waiting would only make the button feel broken.
    const bool running = guiShotRunning();
    b += F("<h2>");
    b += tr(T_H_CAPTURE);
    b += F("</h2>");
    b += F("<form action=\"/aktion\" method=\"POST\">");
    b += F("<input type=\"hidden\" name=\"was\" value=\"bild\">");
    b += F("<input type=\"text\" name=\"code\" inputmode=\"numeric\" "
           "maxlength=\"4\" placeholder=\"Code\">");
    b += F("<button class=\"btn\">");
    b += tr(T_BTN_SHOT);
    b += F("</button>");
    b += F("</form>");
    b += F("<p><a class=\"btn gray\" href=\"");
    b += nav;
    b += F("\">");
    b += tr(T_BTN_RELOAD);
    b += F("</a></p>");
    b += F("<div class=\"note\">");
    b += tr(running ? T_NOTE_SHOT_RUN : T_NOTE_SHOT_IDLE);
    b += F("</div>");
  }

  sendNavPage(title, nav, b, refreshTag);
}

void handleData() { askListing(tr(T_PAGE_DATA), "/daten", "/hist", true); }
void handleLogs() { askListing(tr(T_PAGE_LOGS), "/logs", "/logs", true); }

// ---------------------------------------------------------------------------
// /ereignisse  The device's own event log
// ---------------------------------------------------------------------------
//
// The list comes from the device, and the panel asks for it by itself once an
// hour (RctDriver, RCT_EVENT_FETCH_MS): the button below only makes it happen
// now. It fills from the side too - when another client on the bus (the app)
// asks, the panel decodes that answer - so the page is not empty just because
// nobody pressed the button. Every decoded table is also offered to the card
// worker, which writes the entries the month files under /logs do not hold yet
// (src/storage/sdlog.cpp).
//
// The request is asynchronous: the panel's next poll sends it, up to 10 s later
// (RCT_POLL_MS), so the page shown right after the press is the one *before*
// the answer and carries two reloads. "?hol=1" is that press; "?nach=1" is the
// first reload's target and asks for nothing.
//
// The columns are the entry as it stands, not an interpretation: the first
// three words are a time, an end time and two numbers whose meaning depends on
// the type (a parameter change puts an object id where the end time stands), and
// naming those needs per-type knowledge this panel does not have. What it does
// have is the name: the type is a fault bit number, so the 128 texts the
// display already shows name every entry. The two raw numbers go under the name
// in small print, so the table has three columns and fits a phone.
void handleEvents() {
  // The press: ask, and show the list as it stands with one reload. No code
  // needed - this reads the device, it does not change the panel, and the app
  // may ask for the same table at any time.
  const bool hol = s_server.hasArg("hol");
  if (hol) {
    deviceRequestEventLog();
  }
  // The second reload stage: "?hol=1" asks, "?nach=1" is the page that stage
  // lands on and asks for nothing. Both are read-only routes.
  const bool nach = s_server.hasArg("nach");

  const DeviceState &s = deviceState();
  String b;
  b.reserve(1400 + (size_t)(s.eventCount < 0 ? 0 : s.eventCount) * 150);
  b += F("<div class=\"note\">");
  b += tr(T_EV_INTRO);
  b += F("</div>");
  if (hol) {
    b += F("<div class=\"note\">");
    b += tr(T_EV_ASK_SENT);
    b += F("</div>");
  }

  // The date in this language's order (langDateFmt) plus the time, so a row
  // reads like the calibration date on the panel.
  char fmt[24];
  snprintf(fmt, sizeof(fmt), "%s %%H:%%M:%%S", langDateFmt());

  if (s.eventCount <= 0) {
    b += F("<div class=\"note\">");
    b += tr(T_EV_NONE);
    b += F("</div>");
  } else {
    b += F("<table class=\"ev\"><tr><td class=\"h\">");
    b += tr(T_EV_TIME);
    b += F("</td><td class=\"h\">");
    b += tr(T_EV_TYPE);
    b += F("</td><td class=\"h v\">");
    b += tr(T_EV_DURATION);
    b += F("</td></tr>");
    for (int i = 0; i < s.eventCount && i < (int)DeviceState::kEventMax; i++) {
      const DeviceState::DeviceEvent &e = s.events[i];
      char zeit[32];
      if (!eventtime::formatUnix(e.startUnix, fmt, zeit, sizeof(zeit))) {
        // The device's clock was not set when it wrote this. The number is
        // more honest than "1970-01-01".
        snprintf(zeit, sizeof(zeit), "%u", (unsigned)e.startUnix);
      }
      char dauer[16];
      eventtime::formatDuration(e.startUnix, e.endUnix, dauer, sizeof(dauer));
      char werte[24];
      // The two raw words go under the name and not into a fourth column: at
      // 360 px the four columns together are wider than the phone, and the
      // numbers belong to the event above them anyway. Zero and zero is shown
      // as nothing - most entries carry no value at all.
      const bool hatWerte = !(e.value1 == 0 && e.value2 == 0);
      if (hatWerte) {
        snprintf(werte, sizeof(werte), "0x%08x 0x%08x", (unsigned)e.value1,
                 (unsigned)e.value2);
      }
      char unbekannt[24];
      char art[96];
      // T_FAULT_0 + type covers the 128 fault bits and the three types only
      // the event table has (0x80..0x82); anything above that gets the number.
      if (e.type <= (uint8_t)(T_FAULT_130 - T_FAULT_0)) {
        escape(tr((LangId)(T_FAULT_0 + e.type)), art, sizeof(art));
      } else {
        snprintf(unbekannt, sizeof(unbekannt), tr(T_EV_UNKNOWN),
                 (unsigned)e.type);
        escape(unbekannt, art, sizeof(art));
      }
      b += F("<tr><td>");
      b += zeit;
      b += F("</td><td>");
      b += art;
      if (hatWerte) {
        b += F("<div class=\"r\">");
        b += werte;
        b += F("</div>");
      }
      b += F("</td><td class=\"v\">");
      b += dauer;
      b += F("</td></tr>");
    }
    b += F("</table>");

    // Up to when the list was read, and how much of it there is. A device that
    // has more to give pages backwards through it - the panel does not, so the
    // window is where this page ends.
    char fenster[32];
    if (!eventtime::formatUnix(s.eventQueryUnix, fmt, fenster,
                               sizeof(fenster))) {
      snprintf(fenster, sizeof(fenster), "%u", (unsigned)s.eventQueryUnix);
    }
    char gefragt[200];
    snprintf(gefragt, sizeof(gefragt), tr(T_EV_ASKED), fenster, s.eventCount);
    b += F("<div class=\"note\">");
    b += gefragt;
    b += F("</div>");
  }

  b += F("<p><a class=\"btn\" href=\"/ereignisse?hol=1\">");
  b += tr(T_EV_ASK);
  b += F("</a> <a class=\"btn gray\" href=\"/ereignisse\">");
  b += tr(T_BTN_RELOAD);
  b += F("</a></p>");
  // Two reloads, because the device does not answer every ask. The pair goes
  // out with the next poll (up to 10 s, RCT_POLL_MS) and a press is asked for
  // up to three times, one ask per poll (RCT_EVENT_MAX_ASKS); which ask is
  // answered varies - measured on the device, the table came 0.6-0.9 s after
  // the ask that was answered, and sometimes after none of them. 13 s catches
  // the first and usually the second ask, the second stage 20 s later catches
  // the third. Neither stage can ask again: "?nach=1" is a page that only
  // reads, and the last one is plain /ereignisse.
  static const char kEventReload[] =
      "<meta http-equiv=\"refresh\" content=\"13;url=/ereignisse?nach=1\">";
  static const char kEventReloadLate[] =
      "<meta http-equiv=\"refresh\" content=\"20;url=/ereignisse\">";
  sendNavPage(tr(T_PAGE_EVENTS), "/ereignisse", b,
              hol ? kEventReload : (nach ? kEventReloadLate : nullptr));
}

// The picture list, with the trigger button for a new screenshot.
//
// "?neu" counts the steps of the one reload that belongs to a capture:
//
//   1  where the button's answer lands. Same list as before, plus a refresh
//      after 6 s - long enough for 691 kB to reach the card.
//   2  that reload: it reads the directory from the card again, bypassing the
//      listing cache, because that cache is at most 5 s old and would otherwise
//      still hide the file that was just written.
//
// From 2 on the page stands still. The one exception: if the write is still
// running (a card that fell back to a slow clock), step 2 asks once more instead
// of showing a list that quietly lacks the picture - up to kShotReloadMax steps,
// then it gives up and the "Seite neu laden" button is there.
void handleShots() {
  int step = 0;
  if (s_server.hasArg("neu")) {
    const String arg = s_server.arg("neu");
    step = atoi(arg.c_str());
    if (step < 0 || step > kShotReloadMax) {
      step = 0; // not ours; a big number would keep the page reloading
    }
  }
  if (step == 1) {
    askListing(tr(T_PAGE_SHOTS), "/bilder", "/shot", false, kShotReloadTag);
    return;
  }
  if (step >= 2) {
    char tag[64];
    const char *next = nullptr;
    if (guiShotRunning() && step < kShotReloadMax) {
      snprintf(tag, sizeof(tag), "<meta http-equiv=\"refresh\" "
                                  "content=\"6;url=/bilder?neu=%d\">",
               step + 1);
      next = tag;
    }
    askListing(tr(T_PAGE_SHOTS), "/bilder", "/shot", false, next, true);
    return;
  }
  askListing(tr(T_PAGE_SHOTS), "/bilder", "/shot", false);
}

// ---------------------------------------------------------------------------
// Downloads
// ---------------------------------------------------------------------------

static void streamStep();

// Backstop for a transfer that never finishes, in ms. A month of CSV is a few
// hundred kB and a screenshot a few hundred kB more; a minute is already far
// beyond what any of them needs.
constexpr uint32_t kStreamMaxMs = 60000;

// Opening a stream: remember what was asked for, hand it to the worker, and then
// pump the whole transfer *from inside the handler*.
//
// The pump has to be here. The obvious design - start the download in the handler
// and send it on the following loop iterations - cannot work with this WebServer:
// handleClient() assigns _currentClient = WiFiClient() as soon as the handler
// returns, and WiFiClient's assignment calls stop() on the old socket. The
// download then writes to a closed socket and the browser gets an empty reply.
//
// So the handler stays until the file is out, and the yield hook hands rendering
// back between chunks: the panel keeps drawing, and the loop task's other work
// (polling the inverter, writing the next CSV row) waits for the transfer - which
// is the same trade the earlier design made, only without a dead socket.
//
// The header goes out once the worker has reported the byte count (that count is
// the Content-Length, and it is why a progress bar works).
void openStream(const char *path, uint32_t tail, StreamKind kind) {
  if (s_streamKind != StreamKind::None) {
    sendMsg(409, tr(T_ERR_DOWNLOAD_RUNNING));
    return;
  }
  if (s_otaOpen) {
    sendMsg(503, tr(T_ERR_FW_WRITING));
    return;
  }
  if (!sdMounted()) {
    sendMsg(503, tr(T_ERR_NO_SDCARD));
    return;
  }
  // Only the directories this page serves. A name like "../../nvs" is
  // rejected here, before it reaches the card worker.
  const bool isCsv = strncmp(path, "/hist/", 6) == 0;
  const bool isShot = strncmp(path, "/shot/", 6) == 0;
  const bool isLog = strncmp(path, "/logs/", 6) == 0;
  if (!isCsv && !isShot && !isLog) {
    sendMsg(404, tr(T_ERR_NO_FILE_DIR));
    return;
  }
  if (isCsv && kind != StreamKind::Csv) {
    sendMsg(404, tr(T_ERR_NO_FILE_DIR));
    return;
  }
  if (isShot && kind != StreamKind::Shot) {
    sendMsg(404, tr(T_ERR_NO_FILE_DIR));
    return;
  }
  if (isLog && kind != StreamKind::Log) {
    sendMsg(404, tr(T_ERR_NO_FILE_DIR));
    return;
  }
  strlcpy(s_streamFile, path, sizeof(s_streamFile));
  s_streamTail = tail;
  s_streamKind = kind;
  s_streamLen = 0;
  s_streamHeaderSent = false;
  s_streamOpenedMs = millis();
  Serial.printf("Web: Download %s (tail %u)\n", s_streamFile, (unsigned)tail);
  // Before the ask, not after: the worker resets the same state, but in its own
  // task, and the loop below reads it in the next iteration. The reset has to be
  // in this task or the first chunk ask still sees the previous download's "done"
  // - a complete HTTP 200 with an empty body, on every download after the first.
  sdBeginStreamRequest();
  sdRequestStream(s_streamFile, s_streamTail);

  // One chunk per pass, with the display in between. kStreamMaxMs is the backstop
  // for a card that stops answering mid-file: better a broken transfer the
  // browser can see than a request that never ends.
  const uint32_t until = millis() + kStreamMaxMs;
  while (s_streamKind != StreamKind::None) {
    streamStep();
    if (s_yieldHook) {
      s_yieldHook();
    } else {
      delay(1);
    }
    if ((int32_t)(millis() - until) >= 0) {
      Serial.printf("Web: Download %s abgebrochen (Zeitueberschreitung)\n",
                    s_streamFile);
      sdStopStream();
      s_streamKind = StreamKind::None;
      s_streamFile[0] = '\0';
      s_streamHeaderSent = false;
      s_sendLen = 0;
      s_client = WiFiClient();
      break;
    }
  }
}

// One step of the open download. Called every loop iteration, and it is the
// *only* thing called while a download runs (see webUpdate) - which is what
// keeps the socket alive for as long as the transfer needs.
//
// Two independent steps, both without waiting:
//
//   socket out  s_sendBuf[] holds what the worker delivered; whatever
//               sendContent() did not accept (a full TCP window returns short)
//               stays in the buffer for the next iteration.
//   worker in   sdTakeStreamChunk() copies the next piece, or 0 when the worker
//               has not filled its chunk yet.
//
// A write never blocks: WiFiClient::write() uses select() with a 35 ms timeout
// and MSG_DONTWAIT, four times over - at most ~140 ms in the worst case, and
// only while a browser has stopped reading.
void streamStep() {
  if (s_streamKind == StreamKind::None) {
    return;
  }
  if (!s_streamHeaderSent) {
    const uint32_t total = sdStreamTotal();
    if (total == 0) {
      if (sdStreamFailed()) {
        s_streamKind = StreamKind::None;
        s_streamFile[0] = '\0';
        sendMsg(404, tr(T_ERR_NO_FILE));
        return;
      }
      if ((int32_t)(millis() - s_streamOpenedMs) > 6000) {
        // The worker did not come back with a size. Do not hold the browser.
        sdStopStream();
        s_streamKind = StreamKind::None;
        s_streamFile[0] = '\0';
        sendMsg(500, tr(T_ERR_READ_FAILED));
        return;
      }
      diagPhase("web.openwait");
      return;
    }
    // Header, then the body in pieces. The size is the file's own, not what we
    // managed to read: a download that is cut short is then visible as a failed
    // transfer in the browser instead of a silently truncated file.
    const bool isCsv = s_streamKind == StreamKind::Csv;
    const bool isLog = s_streamKind == StreamKind::Log;
    s_server.setContentLength(total);
    s_server.sendHeader("Cache-Control", "no-store");
    if (isCsv || isLog) {
      const char *slash = strrchr(s_streamFile, '/');
      const char *fname = (slash && slash[1] != '\0') ? (slash + 1) : s_streamFile;
      s_server.sendHeader("Content-Disposition",
                          String("attachment; filename=\"") + fname + "\"");
    }
    // Empty body: this writes the status line and the headers and nothing else.
    s_server.send(200, (isCsv || isLog) ? "text/csv; charset=utf-8" : "image/bmp", "");
    // Our own handle on the same socket, for the body (see s_client).
    s_client = s_server.client();
    s_streamLen = total;
    s_streamHeaderSent = true;
    s_sendLen = 0;
    s_sendPos = 0;
    s_lastWriteMs = millis();
    diagPhase("web.stream");
  }

  // Out: whatever is still in the socket buffer.
  if (s_sendLen > 0) {
    const size_t w = s_client.write(s_sendBuf + s_sendPos, s_sendLen - s_sendPos);
    s_sendPos += w;
    if (w > 0) {
      s_lastWriteMs = millis();
    } else if ((int32_t)(millis() - s_lastWriteMs) > 4000) {
      // Nothing accepted for four seconds: the browser is gone (or the network
      // is). Give up instead of keeping the card busy for minutes.
      Serial.printf("Web: Download %s abgebrochen (Browser weg)\n",
                    s_streamFile);
      sdStopStream();
      s_streamKind = StreamKind::None;
      s_streamFile[0] = '\0';
      s_streamHeaderSent = false;
      s_sendLen = 0;
      s_client = WiFiClient();
      return;
    }
    if (s_sendPos < s_sendLen) {
      diagBeat();
      return; // window full, try again next iteration
    }
    s_sendLen = 0;
    s_sendPos = 0;
  }

  // In: the next piece from the card worker. 2048 bytes is well inside the
  // worker's 16 kB buffer, so this never waits for more than one worker pass.
  const int n = sdTakeStreamChunk(s_sendBuf, sizeof(s_sendBuf));
  if (n == 0) {
    diagBeat(); // worker still filling - expected, not a hang
    return;
  }
  if (n < 0) {
    // The card side is done and the socket buffer is empty: the file is out.
    Serial.printf("Web: Download %s fertig (%u bytes, %lu ms)\n", s_streamFile,
                  (unsigned)s_streamLen,
                  (unsigned long)(millis() - s_streamOpenedMs));
    s_streamKind = StreamKind::None;
    s_streamFile[0] = '\0';
    s_streamHeaderSent = false;
    s_streamLen = 0;
    s_client = WiFiClient(); // drop our reference; the server keeps the socket
    return;
  }
  s_sendLen = (size_t)n; // written out on the next iterations
  s_sendPos = 0;
}

void handleCsvFile() {
  // "/daten/<name>" - the name comes in as a path argument and is checked
  // against the /hist prefix in openStream() before the worker sees it.
  const String name = s_server.pathArg(0);
  char path[40];
  snprintf(path, sizeof(path), "/hist/%s", name.c_str());
  uint32_t tail = 0;
  if (s_server.hasArg("tail")) {
    const long t = strtol(s_server.arg("tail").c_str(), nullptr, 10);
    tail = t <= 0 ? 0u : (uint32_t)(t > (long)kMaxTail ? (long)kMaxTail : t);
  }
  openStream(path, tail, StreamKind::Csv);
}

void handleShotFile() {
  const String name = s_server.pathArg(0);
  char path[40];
  snprintf(path, sizeof(path), "/shot/%s", name.c_str());
  openStream(path, 0, StreamKind::Shot);
}

void handleLogFile() {
  const String name = s_server.pathArg(0);
  char path[40];
  snprintf(path, sizeof(path), "/logs/%s", name.c_str());
  uint32_t tail = 0;
  if (s_server.hasArg("tail")) {
    const long t = strtol(s_server.arg("tail").c_str(), nullptr, 10);
    tail = t <= 0 ? 0u : (uint32_t)(t > (long)kMaxTail ? (long)kMaxTail : t);
  }
  openStream(path, tail, StreamKind::Log);
}

// ---------------------------------------------------------------------------
// The online version check (/update's second section, /api/version.json)
//
// Deliberately only a check: the panel fetches the installer's device list
// (a text of well under 2 kB) and compares its release with its own version.
// Installing stays with the browser installer and the upload below - a
// firmware download through the panel's TLS stack would be the heavy part,
// and the browser already does it better. The one TLS handshake this costs
// happens on the check, its result is cached for five minutes, and a failed
// check (no internet, no Wi-Fi) is an answer, not an error page.
// ---------------------------------------------------------------------------

// Dotted-numeric compare ("1.10" > "1.9"): a trailing suffix ends a
// component's number ("1.4-rc1" counts as 1.4) - good enough to order
// releases, which is all this is used for.
static bool versionNewerThan(const char *a, const char *b) {
  for (;;) {
    const int x = atoi(a), y = atoi(b);
    if (x != y) {
      return x > y;
    }
    const char *da = strchr(a, '.');
    const char *db = strchr(b, '.');
    if (da != nullptr && db == nullptr) {
      return atoi(da + 1) > 0;
    }
    if (da == nullptr) {
      return false; // a is exhausted: equal, or b has more components
    }
    a = da + 1;
    b = db + 1;
  }
}

static const char kLatestJsonUrl[] =
    "https://fboor.github.io/rct-panel/install/devices.json";
static char s_latestVersion[24] = "";
static unsigned long s_latestAtMs = 0;

static bool fetchLatestVersion(bool force) {
  if (!force && s_latestVersion[0] != '\0' &&
      millis() - s_latestAtMs < 300000ul) {
    return true;
  }
#ifdef PANEL_SIM
  return false; // the emulator has no network stack to ask with
#else
  WiFiClientSecure client;
  client.setInsecure(); // a version list, not a secret: no CA bundle to carry
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, kLatestJsonUrl)) {
    return false;
  }
  const int code = http.GET();
  if (code != 200) {
    http.end();
    return false;
  }
  const String body = http.getString();
  http.end();
  // "release": "v1.3" - the one field pack_web_install.sh keeps current.
  // The value's opening quote is the first quote *after* the colon - from
  // the key's own quote onwards strchr would find that one again and the
  // "version" would come out as the word release (measured on the panel).
  const char *p = strstr(body.c_str(), "\"release\":");
  if (p == nullptr) {
    return false;
  }
  p = strchr(p, ':');
  if (p == nullptr) {
    return false;
  }
  p = strchr(p + 1, '"');
  if (p == nullptr) {
    return false;
  }
  const char *start = ++p; // past the opening quote of the value
  const char *end = strchr(start, '"');
  if (end == nullptr || end == start) {
    return false;
  }
  if (*start == 'v') {
    start++;
  }
  const size_t len = (size_t)(end - start);
  if (len == 0 || len >= sizeof(s_latestVersion)) {
    return false;
  }
  memcpy(s_latestVersion, start, len);
  s_latestVersion[len] = '\0';
  s_latestAtMs = millis();
  return true;
#endif
}

// GET /api/version.json - this build's version and the newest release on the
// installer page. "?neu=1" ignores the five-minute cache (the check-again
// button); a failed fetch answers ok=false instead of an error.
static void handleApiVersion() {
  const bool ok = fetchLatestVersion(s_server.hasArg("neu"));
  String j;
  j.reserve(120);
  j += F("{\"cur\":");
  jsonAddString(j, RCT_FW_VERSION);
  j += F(",\"latest\":");
  jsonAddString(j, ok ? s_latestVersion : "");
  j += ok ? F(",\"newer\":") : F(",\"newer\":false,\"ok\":false}");
  if (ok) {
    j += versionNewerThan(s_latestVersion, RCT_FW_VERSION) ? F("true,\"ok\":true}")
                                                           : F("false,\"ok\":true}");
  }
  s_server.sendHeader("Cache-Control", "no-store");
  s_server.send(200, "application/json; charset=utf-8", j);
}

// ---------------------------------------------------------------------------
// /update - firmware upload
//
// The Updater erases lazily: begin() only picks the target slot and mallocs a
// 4 kB buffer; sectors and 64 kB blocks are erased per written block inside
// _writeBuffer. So the longest stall is a single block erase in tens of ms, not
// a multi-second partition erase - the panel stays on screen throughout the
// upload. A failed update cannot brick anything: the image is magic-checked
// before it is booted, and the other 7 MB slot stays intact, so the worst case
// is a reboot into the old firmware.
// ---------------------------------------------------------------------------

void handleUpdatePage() {
  String b;
  b.reserve(1400);
  b += F("<h2>");
  b += tr(T_H_FIRMWARE);
  b += F("</h2>");
  b += F("<div class=\"note\">");
  b += tr(T_NOTE_FIRMWARE);
  b += F("</div>");
  b += F("<form action=\"/update\" method=\"POST\" "
         "enctype=\"multipart/form-data\">");
  // The code field comes *before* the file on purpose: the WebServer parses the
  // parts in order, so at UPLOAD_FILE_START it is already known - and a wrong
  // code is refused before a single byte is written to flash.
  b += F("<input type=\"text\" name=\"code\" inputmode=\"numeric\" "
         "maxlength=\"4\" placeholder=\"Code\">");
  b += F("<input type=\"file\" name=\"fw\" accept=\".bin\">");
  b += F("<button class=\"btn\">");
  b += tr(T_BTN_FW_WRITE);
  b += F("</button>");
  b += F("</form>");

  // The online check below the upload: what is installed here, and whether
  // the installer page already carries a newer release. The check itself
  // runs in the browser against /api/version.json (kUpdateScript); the
  // installed line is rendered here, so it is right even before (and
  // without) that answer.
  b += F("<h2>");
  b += tr(T_H_NETVERSION);
  b += F("</h2>");
  b += F("<div class=\"note\">");
  b += tr(T_LBL_INSTALLED);
  b += F(" <b>");
  b += RCT_FW_VERSION_FULL;
  b += F(" ");
  b += RCT_LANG_NAME;
  b += F("</b></div>");
  b += F("<div class=\"note\" id=\"netversion\" data-checking=\"");
  b += tr(T_NOTE_NET_CHECKING);
  b += F("\" data-newer=\"");
  b += tr(T_NOTE_NET_NEWER);
  b += F("\" data-current=\"");
  b += tr(T_NOTE_NET_CURRENT);
  b += F("\" data-fail=\"");
  b += tr(T_NOTE_NET_FAIL);
  b += F("\">");
  b += tr(T_NOTE_NET_CHECKING);
  b += F("</div>");
  b += F("<p><button class=\"btn gray\" id=\"netcheck\" type=\"button\">");
  b += tr(T_BTN_CHECKAGAIN);
  b += F("</button></p>");
  b += F("<div class=\"note\">");
  b += tr(T_NOTE_NET_INSTALL);
  b += F(" <a href=\"https://fboor.github.io/rct-panel/install/\">"
         "fboor.github.io/rct-panel/install/</a></div>");
  sendNavPage(tr(T_PAGE_UPDATE), "/update", b, nullptr, false, false, false,
              true);
}

// The code check, in one place: used before the write starts and again after it
// (a hand-made request may put the file part first, in which case the field is
// not known yet when the upload begins).
//
// The code is only ever *compared*, never written into a page, so it is checked
// as four digits instead of being HTML-escaped into a buffer. That escape used to
// be the whole bug: its loop keeps 8 bytes in reserve for the worst-case entity,
// so a buffer of 8 - which is all a 4-digit code needs - came out empty, and
// every code compared against "" and was refused.
bool codeOk() {
  if (!s_server.hasArg("code")) {
    return false;
  }
  // arg() returns a String *by value*, so it has to be kept in a named variable:
  // s_server.arg("code").c_str() on its own line hands out the buffer of a
  // temporary that is already destroyed, and the comparison then runs against
  // whatever the freed heap block holds by then (an empty string, in practice).
  const String got = s_server.arg("code");
  const char *in = got.c_str();
  int n = 0;
  while (in[n] != '\0') {
    if (n >= 4 || in[n] < '0' || in[n] > '9') {
      return false; // not a 4-digit number: not our code
    }
    n++;
  }
  if (n != 4 || strncmp(in, s_code, 4) != 0) {
    // The number of digits received is worth having: it separates "the code was
    // wrong" from "the form sent something else entirely". The code itself stays
    // out of the log.
    Serial.printf("Web: Code abgelehnt, %d Ziffern erhalten\n", n);
    return false;
  }
  return true;
}

// Runs while the request body arrives, chunk by chunk.
void handleUpdateUpload() {
  HTTPUpload &up = s_server.upload();
  switch (up.status) {
  case UPLOAD_FILE_START: {
    Serial.printf("Web: Update angefordert, %s (%s)\n", up.name.c_str(),
                  up.filename.c_str());
    // Reject before writing: a wrong file would otherwise cost the whole upload
    // and only then fail.
    if (!codeOk()) {
      Serial.println(F("Web: Update abgelehnt (kein passender Code)"));
      s_otaOk = false;
      return;
    }
    // HTTPUpload::name is the *form field* name, not the file name - for this
    // form both are "fw", and checking name for ".bin" turned every upload away
    // (measured: "Update abgelehnt (keine .bin-Datei)" for a perfectly good
    // firmware.bin). filename is the name the browser sent with the part, which
    // is what the .bin check belongs to.
    if (up.filename.indexOf(".bin") < 0) {
      Serial.printf("Web: Update abgelehnt (keine .bin-Datei: '%s')\n",
                    up.filename.c_str());
      s_otaOk = false;
      return;
    }
    // No size from the request: this WebServer version only sums up the chunks
    // as they arrive, so up.totalSize is 0 at UPLOAD_FILE_START - the file's
    // Content-Length is not handed to the handler at all. Asking Update.begin()
    // for that 0 failed every upload with "Groesse passt nicht", i.e. the
    // update could not be carried out with this library version. UPDATE_SIZE_UNKNOWN
    // takes the whole slot instead, and end(true) cuts the image back to what
    // really arrived - the size check that is kept is the one on the bytes
    // written, below.
    s_otaOk = Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH);
    s_otaOpen = s_otaOk;
    if (!s_otaOk) {
      Serial.printf("Web: Update.begin(): %s\n", Update.errorString());
    }
    s_otaBytes = 0;
    s_otaStartMs = millis();
    break;
  }
  case UPLOAD_FILE_WRITE:
    if (s_otaOk) {
      // A firmware image is longer than the app slot? Then it is not a firmware.
      // Checked while it streams, because there is no announced size to check
      // against up front; the partition itself refuses anything over its size.
      if (s_otaBytes + up.currentSize > kMaxFirmware) {
        Serial.println(F("Web: Update abgebrochen, groesser als der Speicherplatz"));
        Update.abort();
        s_otaOk = false;
        s_otaOpen = false;
        return;
      }
      s_otaOk = Update.write(up.buf, up.currentSize) == up.currentSize;
      if (!s_otaOk) {
        Serial.printf("Web: Update.write(): %s\n", Update.errorString());
      }
      s_otaBytes += up.currentSize;
    }
    break;
  case UPLOAD_FILE_ABORTED:
    if (s_otaOpen) {
      Update.abort();
    }
    s_otaOk = false;
    s_otaOpen = false;
    Serial.println(F("Web: Update abgebrochen"));
    break;
  default:
    break;
  }
}

// Runs after the body, with the form fields available.
void handleUpdateDone() {
  // Whatever happens below, the upload slot is closed again - a flag left set
  // would keep every later download from being served.
  const bool ok = s_otaOk;
  const bool code = codeOk();
  s_otaOpen = false;
  if (!code) {
    Serial.println(F("Web: Update ohne passenden Code abgelehnt"));
    sendMsg(403, tr(T_ERR_CODE));
    return;
  }
  if (!ok) {
    sendMsg(400, tr(T_ERR_FW_NOTRUN));
    return;
  }
  const uint32_t took = millis() - s_otaStartMs;
  // end(true) because the slot was opened with UPDATE_SIZE_UNKNOWN: the image is
  // cut back to the bytes that really arrived, and the bootloader's own checksum
  // decides whether the result is a valid firmware. Nothing written without a
  // valid image: the other app slot still holds the running one.
  if (!Update.end(true)) {
    Serial.printf("Web: Update.end(): %s\n", Update.errorString());
    s_otaOpen = false;
    sendMsg(500, tr(T_ERR_FW_END));
    return;
  }
  s_otaOpen = false;
  Serial.printf("Web: Update fertig, %u bytes in %lu ms, Neustart\n",
                (unsigned)s_otaBytes, (unsigned long)took);
  String b;
  b.reserve(460);
  b += F("<div class=\"note ok\">");
  b += tr(T_OK_FW_WRITTEN);
  b += F("</div>");
  sendNavPage(tr(T_PAGE_UPDATE), "/update", b);
  delay(800); // let the reply reach the browser before the radio goes down
  webStop();
  ESP.restart();
}

// ---------------------------------------------------------------------------
// /aktion - screenshot, restart and re-provisioning, all behind the code
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// The settings page
// ---------------------------------------------------------------------------
//
// Where the device is configured, now that there is more than one kind of
// device. Two fields come from Configuration (device_type/host/port) and one
// from the GUI (the background theme). All of them are stored in NVS, but they
// do not all need a restart, and the difference is the point of this block.
//
// Why a restart rather than swapping the driver in place: the driver owns its
// link, its buffers and the state it has already published, and giving all of
// that a defined end of life is the part that has to be written once and
// carefully. A restart does it for free and it is what the firmware update and
// the settings page then behave alike as: answer first, restart afterwards, so
// the browser never waits on a device that is going away.
//
// But only for what a restart is for. The theme is applied by guiSetTheme while
// this handler runs - it walks the objects that exist - so it needs no restart,
// and charging one for it meant that switching the panel from dark to light
// dropped a running connection to the inverter for no reason. The comparison is
// on type, host and port, decided before the globals are overwritten: afterwards
// the old values are gone and every save looks unchanged.
//
// Not behind the code: this page changes which device the panel talks to, not
// what it does with the values. The actions that touch the hardware - firmware
// write, output test, screenshot, Wi-Fi reset - keep the code, and so does
// anything that can start a second connection.

// The two sections that moved here from the overview, kept as functions so
// that both are one block of markup each and neither handler carries the
// other's.
// The switched output. Its state belongs with the other read-outs, but changing
// the function is a write and therefore behind the code - the same rule the
// update follows. The panel display can cycle the function by tapping, which is
// the quicker way; this form is where the threshold in watts goes, and where the
// test sits next to the thing it tests.
//
// Moved off the overview with the settings: it is a form, and the overview is
// for read-outs. The state line is kept - it is the only place in the browser
// that says what the output is doing right now, and somebody landing on the
// settings page is exactly the person who wants to know before changing it.
void addOutputSection(String &b) {
  char v[48];
  auto row = [&b, &v](LangId k, const char *value) {
    b += F("<tr><td class=\"k\">");
    b += tr(k);
    b += F("</td><td class=\"v\">");
    b += value;
    b += F("</td></tr>");
  };
  b += F("<h2>");
  b += tr(T_H_OUTPUT);
  b += F("</h2><table>");
  {
    const RelayMode m = relayMode();
    const bool hasThreshold =
        (m == RelayMode::GridDraw || m == RelayMode::PvSurplus);
    row(T_ROW_FUNCTION, relayModeNameLong(m));
    if (relayTestRunning()) {
      row(T_ROW_STATE, tr(T_STATE_TEST));
    } else if (hasThreshold) {
      snprintf(v, sizeof(v), tr(T_STATE_ON_NOW),
               relayIsOn() ? tr(T_STATE_ON) : tr(T_STATE_OFF),
               (int)lroundf(relayTriggerValue()));
      row(T_ROW_STATE, v);
    } else {
      row(T_ROW_STATE, relayIsOn() ? tr(T_STATE_ON) : tr(T_STATE_OFF));
    }
  }
  b += F("</table>");
  b += F("<div class=\"note\">");
  b += tr(T_NOTE_OUTPUT);
  b += F("</div>");
  b += F("<form action=\"/aktion\" method=\"POST\">");
  b += F("<input type=\"text\" name=\"code\" inputmode=\"numeric\" "
         "maxlength=\"4\" placeholder=\"Code\">");
  b += F("<select name=\"funktion\">");
  for (int i = 0; i < kRelayModeCount; i++) {
    b += F("<option value=\"");
    b += i;
    b += F("\"");
    if ((int)relayMode() == i) {
      b += F(" selected");
    }
    b += F(">");
    b += relayModeNameLong((RelayMode)i);
    b += F("</option>");
  }
  b += F("</select>");
  b += F("<input type=\"number\" name=\"schwelle\" min=\"0\" max=\"5000\" "
         "step=\"50\" value=\"");
  b += relayThreshold();
  b += F("\" title=\"");
  b += tr(T_TITLE_THRESHOLD);
  b += F("\">");
  b += F("<button class=\"btn\" name=\"was\" value=\"ausgang\">");
  b += tr(T_BTN_APPLY);
  b += F("</button> ");
  b += F("<button class=\"btn gray\" name=\"was\" value=\"test\">");
  b += tr(T_BTN_TEST);
  b += F("</button>");
  b += F("</form>");

}

// Restart and Wi-Fi reset. Nothing here changes what the panel shows; both stop
// it and start it again, which is why they belong at the end of the settings
// rather than on a page somebody reads values from.
void addMaintSection(String &b) {
  b += F("<h2>");
  b += tr(T_H_MAINT);
  b += F("</h2>");
  b += F("<div class=\"note\">");
  b += tr(T_NOTE_MAINT);
  b += F("</div>");
  b += F("<form action=\"/aktion\" method=\"POST\">");
  b += F("<input type=\"text\" name=\"code\" inputmode=\"numeric\" "
         "maxlength=\"4\" placeholder=\"Code\">");
  b += F("<button class=\"btn gray\" name=\"was\" value=\"neustart\">");
  b += tr(T_BTN_RESTART);
  b += F("</button> ");
  b += F("<button class=\"btn gray\" name=\"was\" value=\"setup\">");
  b += tr(T_BTN_SETUP);
  b += F("</button>");
  b += F("</form>");
}

void handleSettingsPage() {
  String b;
  b.reserve(2200);

  addOutputSection(b);

  b += F("<h2>");
  b += tr(T_H_SET_DEVICE);
  b += F("</h2><div class=\"note\">");
  b += tr(T_NOTE_RESTART);
  b += F("</div><form action=\"/einstellungen\" method=\"POST\">");

  b += F("<label for=\"typ\">");
  b += tr(T_LBL_DEVICE_TYPE);
  b += F("</label><select id=\"typ\" name=\"typ\">");
  // The option list is the list of implemented drivers, not a copy of it: one
  // entry per family the factory knows. A type nobody implements cannot be
  // chosen here, which is the point - the page cannot offer a device family the
  // firmware has no driver for.
  {
    struct Typ {
      const char *id;
      LangId label;
    };
    Typ types[3] = {{"RCT", T_OPT_TYPE_RCT}, {"OIG", T_OPT_TYPE_OIG}, {"", (LangId)0}};
    int typeAnzahl = 2;
#ifdef PANEL_SIM
    // Only in a simulator build. A panel has no emulated inverter to choose, and
    // listing one there would offer a selection that answers with invented numbers
    // - so the option is compiled in only where the driver is. The array has three
    // slots either way, so the loop below is not written twice.
    types[2] = {"SIM", T_OPT_TYPE_SIM};
    typeAnzahl = 3;
#endif
    for (int ti = 0; ti < typeAnzahl; ti++) {
      const Typ &ty = types[ti];
      const bool on = strcmp(device_type, ty.id) == 0;
      b += F("<option value=\"");
      b += ty.id;
      // The port this family answers on, so the field below can be filled from
      // the choice above instead of from the reader's memory. The number comes
      // from the factory, which is where the families are written down.
      b += F("\" data-port=\"");
      b += deviceDefaultPort(ty.id);
      b += F("\"");
      if (on) {
        b += F(" selected");
      }
      b += F(">");
      b += tr(ty.label);
      b += F("</option>");
    }
  }
  b += F("</select>");

  char esc[48];
  b += F("<label for=\"host\">");
  b += tr(T_LBL_DEVICE_HOST);
  b += F("</label><input type=\"text\" id=\"host\" name=\"host\" value=\"");
  escape(device_host, esc, sizeof(esc));
  b += esc;
  b += F("\">");
  b += F("<label for=\"port\">");
  b += tr(T_LBL_DEVICE_PORT);
  // The opening quote belongs to the second half: without it the attribute reads
  // inputmode=numeric" and the browser throws the rest of the line away, port
  // included.
  b += F("</label><input type=\"text\" id=\"port\" name=\"port\" "
         "inputmode=\"numeric\" value=\"");
  escape(device_port, esc, sizeof(esc));
  b += esc;
  b += F("\">");

  b += F("<h2>");
  b += tr(T_H_SET_THEME);
  b += F("</h2><label for=\"theme\">");
  b += tr(T_LBL_THEME);
  b += F("</label><select id=\"theme\" name=\"theme\">");
  b += guiThemeHell() ? F("<option value=\"hell\" selected>hell</option>")
                      : F("<option value=\"hell\">hell</option>");
  b += guiThemeHell() ? F("<option value=\"dunkel\">dunkel</option>")
                      : F("<option value=\"dunkel\" selected>dunkel</option>");
  b += F("</select>");

  b += F("<button class=\"btn\">");
  b += tr(T_BTN_SAVE);
  b += F("</button></form>");

  // Fill the port when the type changes. The two are one setting, not two: a RCT
  // Power speaks its protocol on 8899 and a stick answers HTTP on 80, so a type
  // change that leaves the old port standing produces a panel that connects to
  // nothing and reports nothing - which looks like a broken device, not like a
  // forgotten number. Filled rather than suggested: the field is right there, and
  // a value that needs a second thought is the one people leave alone.
  b += F("<script>(function(){var t=document.getElementById('typ'),"
         "p=document.getElementById('port');if(!t||!p)return;"
         "t.addEventListener('change',function(){var d=t.selectedOptions[0];"
         "if(d&&d.getAttribute('data-port'))p.value=d.getAttribute('data-port');"
         "});})();</script>");

  addMaintSection(b);
  sendNavPage(tr(T_PAGE_SETTINGS), "/einstellungen", b);
}

// Copy a form field into a settings buffer, refusing anything that does not fit.
// The values end up in NVS and in the request the driver builds, so the length
// is checked here against the size the struct declares rather than copied
// optimistically: a field longer than its buffer would be written past its end.
static bool copyField(const String &in, char *dst, size_t cap) {
  if (in.length() >= cap) {
    return false;
  }
  strlcpy(dst, in.c_str(), cap);
  return true;
}

void handleSettingsSave() {
  // The type is checked against the list the page offered, not against anything
  // free: a hand-made request could otherwise name a family no driver implements,
  // and the panel would come up with no device at all - a setting that looks
  // saved and is not.
  const String typ = s_server.arg("typ");
  bool typOk = (typ == "RCT" || typ == "OIG");
#ifdef PANEL_SIM
  // The emulated inverter is a family like the others here, and the same check that
  // refuses an unknown one accepts it - because the driver is in THIS build. On a
  // panel the name is not in the list and not accepted here, so the two cannot drift.
  typOk = typOk || (typ == "SIM");
#endif
  if (!typOk) {
    sendMsg(400, tr(T_ERR_BAD_TYPE));
    return;
  }

  // The host may be empty only for the emulated inverter, which connects to nothing.
  // For every other family it is the one field there is no default for.
  const String host = s_server.arg("host");
  bool hostOk = host.length() > 0;
#ifdef PANEL_SIM
  hostOk = hostOk || (typ == "SIM");
#endif
  if (!hostOk) {
    sendMsg(400, tr(T_ERR_BAD_HOST));
    return;
  }

  // The port is a number in a range, checked as a number and not as a string:
  // atoi() reads "80abc" as 80, and a driver that then connects to a port the
  // person did not type is worse than a refusal.
  const String portStr = s_server.arg("port");
  char *end = nullptr;
  const long port = strtol(portStr.c_str(), &end, 10);
  bool portOk = (end != portStr.c_str() && *end == '\0' && port >= 1 && port <= 65535);
#ifdef PANEL_SIM
  // The emulated inverter has no port: it opens none. Its default from the factory is
  // "0", so the form sends "0" and the check above refuses it - which is what happened,
  // and the settings page could not be switched TO the simulator, only away from it.
  // So port 0 is allowed for SIM alone, and the range check stands for everyone else.
  portOk = portOk || (typ == "SIM" && end != portStr.c_str() && *end == '\0' &&
                      port >= 0 && port <= 65535);
#endif
  if (!portOk) {
    sendMsg(400, tr(T_ERR_BAD_PORT));
    return;
  }

  char portText[6];
  snprintf(portText, sizeof(portText), "%ld", port);

  // Whether a restart is needed is decided BEFORE the globals are overwritten, because
  // afterwards the old values are gone and the comparison would always find equality.
  // The theme is not part of it: it is applied here and now by guiSetTheme below, and
  // dark-to-light must not cost a panel its connection.
  const bool zugangAendert =
      typ != device_type || host != device_host || portText != device_port;

  // Into the globals first, all of them, and only then into NVS: a save that
  // refuses one field must not have written the others, and the log line below
  // names what is about to take effect.
  if (!copyField(typ, device_type, sizeof(device_type)) ||
      !copyField(host, device_host, sizeof(device_host)) ||
      !copyField(portText, device_port, sizeof(device_port))) {
    sendMsg(400, tr(T_ERR_BAD_HOST));
    return;
  }

  // The theme is stored by the GUI, which owns the flag and the walk over the
  // objects that exist - so the form and the Service page's button are the same
  // two calls and cannot drift apart.
  guiSetTheme(s_server.arg("theme") == "hell");

  saveConfig();
  Serial.printf("Web: Einstellungen gespeichert - Typ %s, %s:%s, %s%s\n",
                device_type, device_host, device_port,
                guiThemeHell() ? "hell" : "dunkel",
                zugangAendert ? "" : " - ohne Neustart");

  if (!zugangAendert) {
    // Nothing a restart is needed for has changed. The theme is already applied by
    // guiSetTheme, which walks the objects that exist rather than waiting for new ones
    // to be built, so it is on screen now and stays on screen. The confirmation says so,
    // because announcing a restart that does not come leaves the reader waiting for a
    // panel that never goes away.
    sendMsg(200, tr(T_OK_SAVED_NO_RESTART));
    return;
  }

  // Answer before restarting, as everywhere else that stops the device: the
  // browser gets the confirmation while there is still a server to send it.
  sendMsg(200, tr(T_OK_SAVED));
  delay(500);
#ifdef PANEL_SIM
  // On a panel the save is followed by a restart, which is what makes the new device
  // take effect. A simulator has no restart - ESP.restart() here does nothing on
  // purpose - so without this line the settings page would save the choice, show it,
  // and go on talking to the old device. Switching has to ACT, which is the whole
  // point of switching from a browser.
  webDeviceSwitch();
#else
  webStop();
  ESP.restart();
#endif
}

void handleAction() {
  if (!codeOk()) {
    Serial.println(F("Web: Aktion abgelehnt (kein passender Code)"));
    sendMsg(403, tr(T_ERR_CODE));
    return;
  }
  const String was = s_server.arg("was");
  if (was == "neustart") {
    Serial.println(F("Web: Neustart angefordert"));
    sendMsg(200, tr(T_OK_RESTART));
    delay(500);
#ifdef PANEL_SIM
    // The same as on a panel, which really restarts: restart the process. The
    // command line is KEPT here, because the person typing it meant it - and it is
    // DROPPED after a device change, which is the other caller. Two callers, two
    // meanings, and the difference is written down in sim_restart.h.
    webRestart();
#else
    webStop();
    ESP.restart();
#endif
    return;
  }
  if (was == "setup") {
    Serial.println(F("Web: WLAN-Einrichtung angefordert"));
    sendMsg(200, tr(T_OK_SETUP));
    delay(500);
    webStop(); // frees port 80 and the radio for the portal
    restartProvisioning();
    return;
  }
  if (was == "bild") {
    // A screenshot is a write like the rest: 691 kB onto the card, and a capture
    // blocks the card worker while it runs, so a download asked for at that
    // moment waits. Behind the code, reached from the button under /bilder.
    const bool started = guiRequestShot();
    Serial.printf("Web: Screenshot %s\n",
                  started ? "gestartet" : "nicht moeglich (laeuft noch oder "
                                          "keine SD-Karte)");
    if (!started) {
      sendMsg(409, tr(T_ERR_SHOT_RUNNING));
      return;
    }
    // Straight back to the list, which reloads itself once so the new file is in
    // it (see handleShots). A message page in between would only be a step
    // nobody needs: the list is where the picture shows up, and the reload
    // carries the waiting.
    s_server.sendHeader("Location", "/bilder?neu=1");
    s_server.send(303);
    return;
  }
  if (was == "test") {
    // Drives the output, so it belongs behind the code like everything else that
    // touches the panel. The answer is sent first: the test runs 20 s and the
    // panel keeps drawing, but the browser should not wait for it.
    const bool started = relayStartTest();
    Serial.printf("Web: Ausgang-Test %s\n", started ? "gestartet" : "laeuft schon");
    sendMsg(started ? 200 : 409,
            tr(started ? T_OK_TEST_RUN : T_ERR_TEST_RUNNING));
    return;
  }
  if (was == "ausgang") {
    // Both fields belong to the same form; the select decides the function, the
    // number its threshold. The threshold is stored even for a function that has
    // none, so switching back to a threshold function keeps the value.
    const String f = s_server.arg("funktion");
    const int m = f.toInt();
    const int w = s_server.arg("schwelle").toInt();
    if (m < 0 || m >= kRelayModeCount) {
      sendMsg(400, tr(T_ERR_FUNCTION));
      return;
    }
    relaySetThreshold(w);
    relaySetMode((RelayMode)m);
    Serial.printf("Web: Ausgang auf '%s', Schwelle %d W\n",
                  relayModeNameLong((RelayMode)m), relayThreshold());
    sendMsg(200, tr(T_OK_APPLIED));
    return;
  }
  sendMsg(400, tr(T_ERR_ACTION));
}

// GET /.well-known/security.txt
//
// RFC 9116 (IETF, April 2022) says where such a file belongs, which media type it
// must have and which fields are mandatory. Two fields are MUST: Contact (2.5.3)
// and Expires (2.5.5). Everything else - Encryption, Policy, Canonical, Hiring,
// Acknowledgments - is optional and stays out: a field with a value nobody
// maintains is worse than a missing one, and 5.3 counts staleness against the
// whole file.
//
// The path is the one from 3 and RFC 8615, /.well-known/. The top-level
// /security.txt is legacy compatibility, and where both exist the .well-known one
// is the one that counts - so only that one is served here.
//
// Expires is the one moving part: one year from the moment of the request. A
// date baked into the source stops being current the day nobody ships a release,
// and 5.3 says a stale file is worse than none at all. Before SNTP has delivered
// a time there is nothing to add a year to - the check is the project's own, the
// same one monthKey() uses - and then the date from the source answers; move it
// with the release.
//
// Plain HTTP, because the panel has no TLS port, and RFC 9116 5.7 asks for HTTPS.
// Without a name and a key there is nothing a reader could verify anyway, so this
// file points at a contact and proves nothing - 5.1, and the comment in the body
// says so for the reader instead of leaving it to be found out.
static void handleWellKnownSecurity() {
  // 365 days, which is at most one calendar year and never more - that is what 2.5.5
  // asks for. The sum goes into its own variable: "&jetzt + 365 * 86400" parses as a
  // pointer plus a number, and gmtime_r then segfaults on it - which the simulator
  // showed with a core dump, and a green build did not.
  char expires[24];
  const time_t jetzt = time(nullptr);
  const time_t inEinemJahr = jetzt + 365 * 86400;
  struct tm tmv;
  if (jetzt > 1000000000 && gmtime_r(&inEinemJahr, &tmv)) {
    strftime(expires, sizeof(expires), "%Y-%m-%dT%H:%M:%SZ", &tmv); // RFC 3339, UTC
  } else {
    strlcpy(expires, "2027-10-16T00:00:00Z", sizeof(expires));
  }

  String s;
  s.reserve(512);
  // The comments are for the person who fetches the file. They are ignored by every
  // parser (2.1) and cost nothing; the language is English, because the reader of
  // this file is not the person who set the panel up.
  s += F("# Security contact for this panel - RFC 9116 (IETF, April 2022).\n"
         "# It applies to the host this file was fetched from, not to the project's\n"
         "# domain (3.1).\n"
         "Contact: https://github.com/fboor\n"
         "\n"
         "# The panel has German and English; without this line the RFC assumes English.\n"
         "Preferred-Languages: de, en\n"
         "\n"
         "# Served over plain HTTP, because the panel has no TLS port: this file is a\n"
         "# pointer to a contact and not a proof (5.7, 5.1).\n"
         "Expires: ");
  s += expires;
  s += F("\n");
  s_server.send(200, "text/plain; charset=utf-8", s);
}

void handleNotFound() { sendMsg(404, tr(T_ERR_PAGE)); }

// A fresh code per boot: a code that survives a restart could be replayed from
// an old terminal log or a sticky note.
void makeCode() {
  uint32_t r = esp_random();
  for (int i = 0; i < 4; i++) {
    s_code[i] = (char)('0' + (int)(r % 10));
    r /= 10;
  }
  s_code[4] = '\0';
  Serial.printf("Web: Wartungscode %s\n", s_code);
}

} // namespace

void webSetYieldHook(void (*fn)()) { s_yieldHook = fn; }


void webStart() {
  if (s_serverStarted || provisioningApActive()) {
    return; // never both on port 80
  }
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  makeCode();
  // Plain URIs match exactly (Uri::canHandle), so the file routes need the
  // brace form: "/daten/{}" takes the name as path argument 0.
  s_server.on(Uri("/"), HTTP_GET, handleRoot);
  s_server.on(Uri("/fluss"), HTTP_GET, handleFlow);
  s_server.on(Uri("/verlauf"), HTTP_GET, handleVerlauf);
  s_server.on(Uri("/info"), HTTP_GET, handleInfo);
  s_server.on(Uri("/ereignisse"), HTTP_GET, handleEvents);
  s_server.on(Uri("/api/energie.json"), HTTP_GET, handleApiEnergy);
  s_server.on(Uri("/api/fluss.json"), HTTP_GET, handleApiFlow);
    s_server.on(Uri("/api/px.json"), HTTP_GET, handleApiPixel);
    s_server.on(Uri("/api/lcd.json"), HTTP_GET, handleApiLcd);
  s_server.on(Uri("/api/verlauf.json"), HTTP_GET, handleApiHistory);
  s_server.on(Uri("/api/info.json"), HTTP_GET, handleApiInfo);
  s_server.on(Uri("/api/version.json"), HTTP_GET, handleApiVersion);
  s_server.on(Uri("/daten"), HTTP_GET, handleData);
  s_server.on(Uri("/bilder"), HTTP_GET, handleShots);
  s_server.on(Uri("/logs"), HTTP_GET, handleLogs);
  s_server.on(UriBraces("/daten/{}"), HTTP_GET, handleCsvFile);
  s_server.on(UriBraces("/bilder/{}"), HTTP_GET, handleShotFile);
  s_server.on(UriBraces("/logs/{}"), HTTP_GET, handleLogFile);
  s_server.on(Uri("/.well-known/security.txt"), HTTP_GET, handleWellKnownSecurity);
  s_server.on(Uri("/update"), HTTP_GET, handleUpdatePage);
  s_server.on(Uri("/update"), HTTP_POST, handleUpdateDone, handleUpdateUpload);
  s_server.on(Uri("/einstellungen"), HTTP_GET, handleSettingsPage);
  s_server.on(Uri("/einstellungen"), HTTP_POST, handleSettingsSave);
  s_server.on(Uri("/aktion"), HTTP_POST, handleAction);
  s_server.onNotFound(handleNotFound);
  s_server.begin();
  s_serverStarted = true;

  // mDNS is a convenience: the address also appears in the overview and on the
  // panel. A network that blocks mDNS loses nothing but the name.
  if (MDNS.begin("rct-panel") == 0) {
    Serial.println(F("Web: mDNS nicht verfuegbar, Adresse ueber IP nutzen"));
  } else {
    MDNS.addService("http", "tcp", 80);
    s_mdnsStarted = true;
  }
  Serial.printf("Web: http://%s/ (mDNS: %s)\n",
                WiFi.localIP().toString().c_str(),
                s_mdnsStarted ? "rct-panel.local" : "aus");
}

void webStop() {
  if (s_streamKind != StreamKind::None) {
    sdStopStream();
    s_streamKind = StreamKind::None;
    s_streamHeaderSent = false;
    s_sendLen = 0;
    s_client = WiFiClient();
  }
  if (s_serverStarted) {
    s_server.stop();
    s_server.close();
    s_serverStarted = false;
    Serial.println(F("Web: Server gestoppt"));
  }
  if (s_mdnsStarted) {
    MDNS.end();
    s_mdnsStarted = false;
  }
}

bool webRunning() { return s_serverStarted; }

void webUpdate() {
  if (!s_serverStarted) {
    return;
  }
  diagPhase("web.handle");
  // Downloads are pumped inside their own handler (see openStream), so there is
  // nothing to keep alive here: while a file is on the wire this task is inside
  // that handler. One request at a time, which is what the page says out loud.
  s_server.handleClient();
  diagBeat();
}

// Pump the download of a stream that is already running, but not the server
// itself. Called from the provisioning path, where port 80 belongs to the
// WiFiManager portal: an in-flight download is stopped before the portal takes
// the radio, and this is the belt to that braces - it closes an open stream
// even if webStop() was not called.
void webAbortStreams() {
  if (s_streamKind != StreamKind::None) {
    sdStopStream();
    s_streamKind = StreamKind::None;
    s_streamHeaderSent = false;
    s_sendLen = 0;
    s_client = WiFiClient();
    s_streamFile[0] = '\0';
  }
}

const char *webCode(const char *newCode) {
  if (s_code[0] == '\0') {
    makeCode();
  }
  if (newCode != nullptr) {
    for (int i = 0; i < 4; i++) {
      const char c = newCode[i];
      s_code[i] = (c >= '0' && c <= '9') ? c : '0';
    }
    s_code[4] = '\0';
    Serial.printf("Web: Wartungscode jetzt %s\n", s_code);
  }
  return s_code;
}

const char *webNewCode() {
  makeCode();
  return s_code;
}