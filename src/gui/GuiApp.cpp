// LVGL panel UI.
//
// Page 1 mirrors the RCT Portal "Energiefluss" pane (see examples/):
// a central household node with PV / batterie / netz nodes around it,
// connector lines that light up red in the direction of the actual energy
// flow, live kW values under each node, and a status table below. The RCT
// logo is intentionally omitted (the center shows a house icon instead).
// Direction is not spelled out in words at the netz node: the arrow on the
// connector carries it, the table below repeats it as a value.
//
// Island mode (grid outage, prim_sm.island_flag) puts a red warning triangle on
// the severed grid connector between haus and netz, and the status table then
// reads "Unabhängig" for both Netz and Verbrauch - the house runs on PV and
// battery alone. The flag arrives with the 10 s device group, so the triangle
// stays hidden until the device has answered once.
//
// Data note: PV = dc_conv.dc_conv_struct[0|1].p_dc_lp plus the S0 meter
// (io_board.s0_external_power, merged as "EXT." in the portal), household =
// g_sync.p_ac_load[0..2], battery = battery.soc/current/voltage and
// g_sync.p_acc_lp (positive = charging). Nodes stay "-" until the device
// answers the respective OIDs.
//
// Pages: 1 Energiefluss, 2 Energie (accumulated energies per period as bars,
// selectable Tag/Monat/Jahr/Gesamt), 3 Heute (day summary), 4 Verlauf (24 h
// power graph; one sample every 5 minutes, PV A+B and the S0 meter as separate
// series), 5 Info (host / link / meter list), 6 Gerät (device info polled
// every 10 s), 7 Service.
//
// Layout:
//   +-----------------------------+  <- status bar (title / link badge)
//   |       PV     [haus]   NETZ   |
//   |         \      |      /      |  <- energy flow diagram (480x280)
//   |           \  [bat]  /        |
//   |  Erzeugung/Verauch/N/B table |  <- status table (2x2)
//   +------+------+------+--------+  <- nav bar (left | home | right)
//
// SPDX-License-Identifier: MIT
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef PANEL_SIM
#include <nvs.h>
#include <nvs_flash.h>
#endif
#include <WiFi.h>

#include "GuiApp.h"
#include "FlowLayout.h"
#include "Theme.h"

#include "../Charts.h"
#include "../board/BoardPins.h"
#include "../ui/UiLayout.h"
#include "../DataStatus.h"
#include "../NumFmt.h"
#include "../config/Configuration.h"
#include "../Diag.h"
#include "../display/Backlight.h"
#include "../display/Display.h"
#include "../display/Touch.h"
#include "../i18n/Lang.h"
#include "../output/Relay.h"
#include "../device/Device.h"
#include "../device/BatteryStatus.h"
#include "../device/Rules.h"
#include "../storage/sdlog.h"
#include "../web/WebServer.h"
#include "fonts/lv_font_mdi_icons_24.h"
#include "fonts/lv_font_mdi_icons_28.h"
#include "fonts/lv_font_mdi_icons_136.h"
// Montserrat with German umlauts (Latin-1 supplement), falling back to the
// LVGL built-ins for the LV_SYMBOL_* glyphs. See OFL-Montserrat.txt.
#include "fonts/lv_font_montserrat_14_uml.h"
#include "fonts/lv_font_montserrat_16_uml.h"
#include "fonts/lv_font_montserrat_16_uml_bold.h"
#include "fonts/lv_font_montserrat_20_uml.h"
#include "fonts/lv_font_montserrat_28_uml.h"

#include "FirmwareVersion.h"

// The board's geometry, in one place. Everything below that used to be a #define
// or a literal is now a question to the board, which is what stage 5 of the
// hardware plan asks for: placement per board, content once.
//
// The numbers did not change. That is checked twice - flow_layout_test for the
// invariants, and the simulator for all seven pages, before and after.
static inline const UiLayout &ui() { return uiLayout(); }

// Y of the page heading inside a page root. Every page uses this one value
// (placed centrally at page creation, see guiInit), so the heading sits at the
// same spot on all seven pages.
#define HEAD_Y (ui().headY)

// First row y on the "Info" / "Gerät" list pages, below the heading.
#define ROW_Y0 (ui().rowY0)
// Row pitch there. 14 rows must fit in ui().contentH(): 40 + 13*22 + 20 = 346 < 364
// (16 px font has a 20 px line box, so 22 leaves 2 px of air per row).
#define ROW_PITCH (ui().rowPitch)

// ---------------------------------------------------------------------------
// Palette (from the RCT Portal Energiefluss: white nodes, red active flows)
// ---------------------------------------------------------------------------
// The page background and the text on it are the two colours that follow the
// theme; everything else is one fixed value. Which two depends on s_hell, and
// that is the whole mechanism of the switch - see uiBg() and themeWechseln().
//
// The greys are the portal's luminance without its blue, which ran 3 to 10 %
// too high (in RGB888). MEASURED on both panels.
static const lv_color_t COL_BG_DUNKEL = lv_color_hex(0x141414);
static const lv_color_t COL_BG_HELL = lv_color_hex(0xFFFFFF);
static const lv_color_t COL_TEXT_DUNKEL = lv_color_hex(0xECECEC);
// Not pure black: the dark theme's background serves well as the light theme's
// text, and it is easier on the eyes at night without costing any contrast.
static const lv_color_t COL_TEXT_HELL = lv_color_hex(0x141414);
static bool s_hell = false; // from NVS, read before the first colour is used
// Which flow-diagram layout is on the wall, as the four facts it depends on.
// 0xFF is not a key any device can produce, so a page that has just been built
// always applies its layout once. See flowCapsKey() further down.
static uint8_t s_flowKey = 0xFF;
static const lv_color_t COL_CARD = lv_color_hex(0x232323);
static const lv_color_t COL_BAR = lv_color_hex(0x454545); // top / bottom bars (clearly brighter than cards)
static const lv_color_t COL_ACCENT = lv_color_hex(0x2E93E5);
static const lv_color_t COL_MUTED = lv_color_hex(0x959595);
// Green for "on" and "no faults". Ready to follow the theme like the two
// colours above - the walk compares and swaps it like them - but deliberately
// the same value in both modes for now: #3EC97A on white is the one weak spot
// of the light theme (about 1.9:1 contrast), and a darker green for it is a
// decision to make with the colours side by side, not one to guess here.
static const lv_color_t COL_OK = lv_color_hex(0x3EC97A);
static const lv_color_t COL_ERR = lv_color_hex(0xE5484D);
static const lv_color_t COL_WARN = lv_color_hex(0xEBD300); // waiting, not broken
static const lv_color_t COL_BORDER = lv_color_hex(0x313131); // stat card ring

// The three states a button under the diagram can be in, and the colours that
// say so. Green is the project's own green, grey is the colour the other rows on
// the Service page have, and the amber is the one the battery series wears in the
// history chart (kChartColor[4]) - three existing colours rather than three new
// ones, so the same green means the same thing on both pages of the display.
static const lv_color_t ST_GRUEN = COL_OK;
static const lv_color_t ST_ORANGE = lv_color_hex(0xF0A202);
static const lv_color_t ST_GRAU = COL_BAR;

// The page background, and the text that sits directly on it. Everything with a
// background of its own - cards, the code row, the mode row, the buttons, the
// status and navigation bars - keeps its colour in both modes.
static inline lv_color_t uiBg() {
  return s_hell ? COL_BG_HELL : COL_BG_DUNKEL;
}
static inline lv_color_t uiText() {
  return s_hell ? COL_TEXT_HELL : COL_TEXT_DUNKEL;
}
// Green, ready to differ between the themes. One function, so the switch has
// nothing to know about it later: the day the light mode gets its own green, it
// is a second constant and a ternary here, and nothing else in the file moves.
static inline lv_color_t uiOk() { return COL_OK; }

// ---------------------------------------------------------------------------
// The switch: what it writes, and the walk that writes it
// ---------------------------------------------------------------------------
// The pages are built once at boot, so a change at runtime has to go over the
// objects that already exist. What is written and what is compared against,
// kept as pairs - the walk then needs no knowledge of which colour is which.
static lv_color_t s_altBg = COL_BG_DUNKEL, s_neuBg = COL_BG_DUNKEL;
static lv_color_t s_altText = COL_TEXT_DUNKEL, s_neuText = COL_TEXT_DUNKEL;
static lv_color_t s_altOk = COL_OK, s_neuOk = COL_OK;

// One object and everything below it.
//
// `aufBg` says that nothing between here and the page has a background of its
// own - which is what "this text sits on the background" means. It falls out of
// the same colour test as the swap, because both are the same question: a card,
// a row and a bar are exactly the objects whose background is not the page
// background.
//
// Two details of LVGL make that test necessary in this form. The getters return
// the *resolved* value, inheritance included, so a label inside a card reports
// the card's colour and is correctly treated as being on it. And an object
// without a background of its own reports the default colour (white, which in
// the light theme even collides with the new background) - so opacity has to
// be asked as well, otherwise the first plain label on a page would end the
// chain and leave everything below it untouched.
// lv_color_t as the 24-bit RGB the decision in Theme.h compares. lv_color_hex()
// takes this form and lv_color_to32() does not exist in LVGL 9, so the three
// bytes are packed here.
static inline int32_t themeRgb(lv_color_t c) {
  return ((int32_t)c.red << 16) | ((int32_t)c.green << 8) | (int32_t)c.blue;
}

static void themeDurchlaufen(lv_obj_t *o, bool aufBg) {
  // The decision itself is in Theme.h, host-tested (tools/theme_test): it is a
  // handful of colour comparisons, and one of them was wrong for as long as the
  // light theme existed - the node fill was pure white, also the light page
  // background, so a white node was taken for something sitting on the page and
  // switching to dark repainted it. Only the theme button runs this walk, which
  // is why no screenshot showed it. What is left here are the LVGL calls.
  const bool undurchsichtig =
      lv_obj_get_style_bg_opa(o, LV_PART_MAIN) != LV_OPA_TRANSP;
  const int32_t bg = themeRgb(lv_obj_get_style_bg_color(o, LV_PART_MAIN));
  const int32_t txt = themeRgb(lv_obj_get_style_text_color(o, LV_PART_MAIN));
  const ThemeDecision d =
      themeDecision(undurchsichtig, bg, themeRgb(s_altBg), themeRgb(s_neuBg), txt,
                    themeRgb(s_altText), themeRgb(s_neuText), themeRgb(s_altOk),
                    themeRgb(s_neuOk), aufBg);
  if (d.bg != -1) {
    lv_obj_set_style_bg_color(o, lv_color_hex((uint32_t)d.bg), LV_PART_MAIN);
  }
  if (d.text != -1) {
    lv_obj_set_style_text_color(o, lv_color_hex((uint32_t)d.text), LV_PART_MAIN);
  }
  const uint32_t n = lv_obj_get_child_count(o);
  for (uint32_t i = 0; i < n; i++) {
    themeDurchlaufen(lv_obj_get_child(o, i), d.childAufBg);
  }
}

// The theme and the layout key are the only things of ours in the "gui" namespace,
// which keeps "what does the panel remember" answerable by looking in two places.
//
// Both go in through the NVS API and not through Arduino's Preferences. Preferences
// refused the write on this panel for as long as anybody remembers: begin() answered
// yes, putUChar() answered no, the partition had 466 free entries, and the same key
// written with nvs_set_u8 in the same call landed. Nothing ever said so - the return
// value was ignored - so the theme was dark again after every restart and the diagram
// was rebuilt on every boot. Measured 2026-10-11; the failure is silent, so the write
// says what it did.
#ifdef PANEL_SIM
// The emulator has no NVS and nothing to remember: it starts in the dark theme and
// rebuilds its diagram on every run, which is what a fresh panel does.
static bool guiU8(const char *, uint8_t *, bool) { return false; }
#else
static bool guiU8(const char *key, uint8_t *wert, bool schreiben) {
  nvs_handle_t h = 0;
  if (nvs_open("gui", schreiben ? NVS_READWRITE : NVS_READONLY, &h) != ESP_OK) {
    return false;
  }
  bool ok;
  if (schreiben) {
    ok = nvs_set_u8(h, key, *wert) == ESP_OK && nvs_commit(h) == ESP_OK;
  } else {
    ok = nvs_get_u8(h, key, wert) == ESP_OK;
  }
  nvs_close(h);
  return ok;
}
#endif  // PANEL_SIM

static void themeLaden() {
  uint8_t thema = 0;
  guiU8("theme", &thema, false);
  s_hell = thema != 0;
  uint8_t key = 0xFF;
  guiU8("flowcaps", &key, false);
  s_flowKey = key;
}


// Called once when the live capabilities turn out to be different from what the
// page was built with - i.e. when this device is not the one that was there at
// the last boot. One line in the log, because a diagram that changed shape is
// something to be able to explain afterwards.
static void flowKeySpeichern(uint8_t key) {
  guiU8("flowcaps", &key, true);
  Serial.printf("gui: Diagramm neu aufgebaut - Haus %s, Akku %s, Netz %s\n",
                (key & 1u) ? "ja" : "nein", (key & 2u) ? "ja" : "nein",
                (key & 4u) ? "ja" : "nein");
}

static void themeSpeichern() {
  uint8_t wert = s_hell ? 1 : 0;
  if (!guiU8("theme", &wert, true)) {
    Serial.printf("gui: Theme %s liess sich nicht speichern - nach dem Neustart"
                  " wieder dunkel\n", s_hell ? "hell" : "dunkel");
  }
}

  // Energiefluss palette (reference values)
  static const lv_color_t FLOW_RED = lv_color_hex(0xCA0C0F);   // active flow / value
  static const lv_color_t FLOW_GRAY = lv_color_hex(0x565656);  // icon inside nodes
  // The greys are a ladder, lightest to darkest, and they are meant to be read as one:
  // the node's own fill, then a line that carries nothing, then the node's ring, then
  // the icon inside it. Both idle greys came down together - 0xCBCBCD was so light that
  // an idle connector read as a scratch on the page rather than as a connection, and
  // 0x6E6F72 beside it left a jump from 203 straight to 110 with nothing in between.
  // It is 244 / 150 / 103 / 86 now, in even steps, and neutral: the portal's values
    // ran 2 to 6 percent too blue. FLOW_WHITE is the first rung and has
  // the story below.
  static const lv_color_t FLOW_BORDER = lv_color_hex(0x676767); // node ring
  static const lv_color_t FLOW_LINE = lv_color_hex(0x969696);   // idle connector, idle arc
// The node fill, and deliberately not pure white.
//
// It was 0xFFFFFF, which is exactly COL_BG_HELL - the light theme's page
// background. themeDurchlaufen() decides "panel of its own, or sitting on the
// background?" by comparing an object's background with the background of the
// theme being left, so in the light theme a white node compared equal to a
// white page and was classified as sitting on it: switching to dark then
// painted it with the new background and the nodes went dark. Only the switch
// runs the walk, which is why this showed in no screenshot.
//
// An almost-white is not the page in either theme, so the nodes are what they
// are meant to be in both: a light disc with a grey ring. On the dark page it
// reads as before; on the light one it is a faint raised disc, which is the
// point of a node rather than a hole.
static const lv_color_t FLOW_WHITE = lv_color_hex(0xF4F4F4); // node fill

// The two flow-diagram icons, from Material Design Icons (Community),
// Apache-2.0, https://github.com/pictogrammers/material-design-icons - see
// NOTICE. They replace the two glyphs lifted from the portal's own embedded
// icon font, whose origin could not be established: U+E039 and U+E044 do not
// match today's Google Material Icons at those code points, so nothing could be
// attributed. MDI carries the same Apache-2.0 that ESP-IDF and the ported RCT
// client already bring, so no new licence enters the tree.
//
// Two glyphs baked into lv_font_mdi_icons_28 (see src/gui/fonts/). The built-in
// Montserrat has neither a pylon nor a solar panel, and its symbols stop at the
// LV_SYMBOL_* glyphs.
//
// Written as UTF-8 bytes, not as \uXXXX: a universal character name in a
// narrow string literal consumed only four hex digits here, so "\uF0D3E"
// became U+F0D3 followed by a literal 'E' - the panel then drew a
// placeholder box and the letter. LVGL declares its LV_SYMBOL_* glyphs the
// same way for the same reason.
// The three glyphs of the buttons under the diagram, baked into
// lv_font_mdi_icons_24 (see NOTICE). Written as UTF-8 bytes, not as \uXXXX for the
// same reason as the two node glyphs above.
static const char kBtnPlugIcon[] =
    "\xF3\xB0\x9A\xA5"; // power-plug U+F06A5, Verbrauch
static const char kBtnBatteryIcon[] =
    "\xF3\xB0\x81\xBE"; // battery-50 U+F007E, Batterie

static const char kFlowGridIcon[] =
    "\xF3\xB0\xB4\xBE"; // transmission-tower U+F0D3E, Netz node
// The same tower with a slash, for island mode: the node says "no grid" in the
// same picture language the tower uses for "grid".
static const char kFlowGridOffIcon[] =
    "\xF3\xB1\xA7\x9D"; // transmission-tower-off U+F19DD, island mode
// The PV glyph, used by the node above and by the button below - same sign in
// both places, and one string instead of two that could drift apart.
static const char kSolarIcon[] =
    "\xF3\xB1\xA9\xB4"; // solar-power-variant-outline U+F1A74

// The three buttons under the flow diagram: where they sit and how round they
// are. Three pills of 152 px with 6 px between them and 6 px of margin fill the
// 480 px page exactly, which is what leaves the diagram room to move down - see
// FLOW_Y. Three rather than four because the grid has nothing to add to the two
// that say where the power comes from and one that says whether it is enough: its
// own arrow on the connector already says import or export.
//
// Radius half the height, so they are pills and not rounded rectangles: these are
// the things that are happening right now, and they are meant to be read as one
// row rather than as controls.
// The three pills' measurements are the layout's, because the one-node layout
// places the value in the middle of the band above them and needs to know where
// that band begins - see FlowLayout.h. Same numbers as before, one place.
#define OV_BTN_W (ui().flow.pillW)
#define OV_BTN_H (ui().flow.pillH)
#define OV_BTN_R (OV_BTN_H / 2)
#define OV_BTN_X0 6
#define OV_BTN_DX (ui().flow.pillW + ui().flow.pillGap) // 152 px plus the 6 px gap
#define OV_BTN_Y (ui().flow.pillY)
// The pill's icon and the room beside it. Every glyph in lv_font_mdi_icons_24 has
// adv_w 384, i.e. 24 px at this size, so the icon ends at 36 whatever it is - the
// text is centred in what starts there.
#define OV_ICO_X 12
#define OV_ICO_W 24
// What counts as "nothing happening" for the buttons, and how much a node has to move
// before it is named at all: the floors in Rules.h, the same ones the lines are drawn
// with, so a button cannot announce a flow its node does not show.
// The diagram sits in a container of its own (see pageBuildOverview), so the
// space the buttons freed up can be handed to it by moving one object instead of
// fifteen coordinates that would have to stay in step. 35 px: the heading ends at
// 26, so the top of the house node is at 71 and the buttons at 316 are 14 px below
// the battery value - the diagram is centred in what is left rather than sitting
// in the middle of the page with a hole under it.
#define FLOW_Y (ui().flow.flowY)

// ---------------------------------------------------------------------------
// Page model
// ---------------------------------------------------------------------------
// Page order. PAGE_GRAPH and PAGE_INFO sit in the order they are read: the
// 24 h history first, the verbose Info list behind it.
enum PageId {
  PAGE_OVERVIEW = 0,
  PAGE_ENERGY,   // accumulated energies per period (bars, portal colors)
  PAGE_HEUTE,    // current-day summary cards
  PAGE_GRAPH,    // 24 h power history
  PAGE_INFO,     // host / link / meter detail list
  PAGE_DEVICE,   // device info (Gerät)
  PAGE_SERVICE,  // battery status, faults, provisioning
  PAGE_COUNT,
};

static const int MAX_PAGE_LABELS = 20;

// Overview page label indices.
enum OvLabel {
  OV_GRID_VAL = 0, // netz kW value (red)
  OV_HOUSE_VAL,    // haus kW value
  OV_PV_VAL,       // pv kW value
  OV_BAT_VAL,      // batterie kW value
  OV_BAT_SOC,      // SOC % inside the battery node
  // No label for the three connectors' arrowheads either: they are three-point
  // polylines on their line, like the ring's - the same mark, the same 2 px of stroke.
  OV_ISLAND,       // warning triangle on the grid connector (island mode)
  // No label for the ring's three arrowheads: they are three-point polylines next to
  // their sectors (s_keil), not text. A glyph there could not be made thinner than its
  // own 4 px stroke, and LVGL turned it about its top left corner, so it sat up to 10 px
  // from the arc it belonged to.
  OV_T_ERZ,        // status table: Erzeugung
  OV_T_VERB,       // status table: Verbrauch
  OV_T_NETZ,       // status table: Netz
  OV_T_BAT,        // status table: Batterie
  OV_LABEL_COUNT,
};

// Info page label indices.
enum InfoLabel {
  INF_NAME = 0, // device name (rows 1+2: identity first, then connection)
  INF_SW,       // control software version
  INF_HOST,
  INF_PORT,
  INF_LINK,
  INF_LAST,
  INF_UPTIME,
  INF_L1,   // combined grid L1/L2/L3
  INF_PV,   // PV A/B/S0
  INF_CORE, // core temperature
  INF_HTEMP, // heat sink temperature
  INF_FREQ, // grid frequency
  INF_LABEL_COUNT,
};

// Heute (day summary) page label indices. Mirrors the portal "Übersicht"
// boxes (Erzeugt / Eigenverbrauch / Eingespeist) and "Energiestatistiken"
// (Autarkie / Eigenverbrauch). Value and caption share alternating slots.
enum EnLabel {
  EN_GEN_VAL = 0, EN_GEN_LBL, // Erzeugt (kWh)
  EN_SELF_VAL, EN_SELF_LBL,   // Eigenverbrauch from PV (kWh)
  EN_FEED_VAL, EN_FEED_LBL,   // Eingespeist (kWh)
  EN_VERB_VAL, EN_VERB_LBL,   // Verbrauch / household (kWh)
  EN_BEZU_VAL, EN_BEZU_LBL,   // Bezug / grid draw (kWh)
  EN_AUT_VAL, EN_AUT_LBL,     // Autarkie (%)
  EN_EVB_VAL, EN_EVB_LBL,     // Eigenverbrauch (%)
  EN_LABEL_COUNT,
};

// "Energie" page. Five bar rows in the portal's series colors. Each label sits
// above its own bar, left aligned, with the value right aligned on the same
// line - that makes the colored bar itself the legend entry, so no separate
// color chips and no legend block are needed. Only the value labels are
// refreshed by the 1 Hz timer, the bars are resized there too.
enum EbLabel {
  EB_VAL_PV = 0,  // PV Erzeugung
  EB_VAL_SELF,    // Eigenverbrauch (Verbrauch − Netzbezug)
  EB_VAL_FEED,    // Netzeinspeisung
  EB_VAL_GRID,    // Netzbezug
  EB_VAL_LOAD,    // Verbrauch
  EB_LABEL_COUNT,
};

static const int ENERGY_ROWS = 5;
static const int ENERGY_PERIODS = 4; // Tag | Monat | Jahr | Gesamt
// Portal palette (examples/RCT Portal _ ...-page2.html).
static const uint32_t kEnergyColor[ENERGY_ROWS] = {0xEBD300, 0x12A40A, 0xF48756,
                                                   0xCA0C0F, 0x3CBCD4};
// The five energy rows and the four periods, as IDs: the wording comes from
// src/i18n, so the names here cannot drift apart from the web page.
static const LangId kEnergyId[ENERGY_ROWS] = {
    T_D_EN_PV, T_D_EN_SELFUSE, T_D_EN_EXPORT, T_D_EN_IMPORT, T_D_EN_LOAD};
static const LangId kPeriodId[ENERGY_PERIODS] = {
    T_D_PER_DAY, T_D_PER_MONTH, T_D_PER_YEAR, T_D_PER_TOTAL};
static lv_obj_t *s_ebarFill[ENERGY_ROWS] = {nullptr}; // bar fills, resized live
static lv_obj_t *s_ebarBtn[ENERGY_PERIODS] = {nullptr};
static int s_energyPeriod = 0; // selected period, 0 = Tag

// 24 h history (graph) page label indices. The page heading is not one of
// them: it is created centrally for every page (see guiInit).
enum GhLabel {
  GH_GAPS = 0, // summary of missing samples in the 24 h window
  GH_LABEL_COUNT,
};

// Akku (battery) page label indices: everything battery-specific moved here
// from the old "Gerät" page (name/software/temperatures went the other way to
// Info). Renamed "Gerät" -> "Akku" as requested.
enum DevLabel {
  DEV_SOC = 0,   // battery SOC (from Info)
  DEV_BAT,       // battery power / current / voltage (from Info)
  DEV_BTEMP,     // battery temperature
  DEV_CALIB,     // next battery calibration
  DEV_CYCLES,    // charge/discharge cycles
  DEV_SOH,       // battery state of health
  DEV_BAT_STATUS,// decoded battery status (moved here from the Service page)
  DEV_LABEL_COUNT,
};

// Service page label indices.
enum SvLabel {
  // Island mode (grid separated), a property of the whole system and not of the
  // battery - which is why it sits here and the battery status sits on the Akku
  // page.
  SV_ISLAND = 0,
  SV_FLT_LIST,   // decoded faults, one per line
  SV_SD,         // SD history log status
  SV_SHOT,       // screenshot state ("geschrieben" / "wird geschrieben")
  SV_WEB,        // panel's own address (web interface, normal operation)
  SV_CODE,       // 4-digit code for the web interface's write actions
  SV_RELAY,      // function the switched output follows (tappable)
  SV_RELAY_ST,   // what it is doing now, with the value it watches
  SV_LABEL_COUNT,
};

// --- 24 h power history ----------------------------------------------------
// One sample every 5 minutes while the device is running; the ring buffer
// holds 288 samples (= exactly 24 h). Values are W, mirrored as float for the
// Y autoscale and fed to the LVGL chart as int32. S0 is kept as its own series
// (not merged into the PV A+B total), mirroring the portal's separate "+EXT."
// node. Battery/grid may be negative (discharge / feed-in). The last series,
// SOC, is a percent value on its own chart axis (0..100), scaled to fill the
// whole chart height.
static const int HIST_POINTS = 288;              // 288 * 5 min = 24 h
static const int HIST_SERIES = 6;                // grid, house(+ext), PV, EXT, battery, SOC
static const uint32_t HIST_INTERVAL_MS = 300000; // 5 min
static const uint32_t HIST_SEED_WINDOW_MS = 60000; // boot grace without a card
// The colours and the number of series come from src/Charts.h: the web
// interface draws the same six lines, and two written-down colour lists would
// mean the battery is orange on the panel and yellow on the phone.
static const uint32_t kHistColor[HIST_SERIES] = {kChartColor[0], kChartColor[1],
                                                 kChartColor[2], kChartColor[3],
                                                 kChartColor[4], kChartColor[5]};
static const LangId kHistId[HIST_SERIES] = {
    T_D_SER_GRID, T_D_SER_CONSUMPTION, T_D_SER_PV,
    T_D_SER_EXT,  T_D_SER_BATTERY,      T_D_SER_SOC};
// Chart frame on the Verlauf page. The card starts near the left edge because
// the min/0/max scale markers sit inside it (see applyScaleMarkers) instead of
// in a gutter beside it: the width that went into those labels goes into the
// plot area instead.
// The chart's card is the board's (src/ui/UiLayout.h). It does not start 10 px from
// both sides and stop: the scale markers sit INSIDE the card (see applyScaleMarkers)
// instead of in a gutter beside it, so the width that would have gone into a gutter
// goes into the plot area instead - which is why the card is 458 px wide and not
// 460.
static lv_obj_t *s_chart = nullptr;
// The chart is rasterised once per sample into an RGB565 buffer and shown as a
// canvas: LVGL's chart widget turns every one of the 288 points of every series
// into its own draw task, and a page switch redraws the whole chart. As an image
// the same switch is one opaque blit. If the PSRAM buffer cannot be allocated,
// the page keeps the chart widget instead (s_chartCanvas stays false).
static uint16_t *s_chartPixels = nullptr;
static bool s_chartCanvas = false;
static int s_chartW = 0, s_chartH = 0;
static int32_t s_chartLoW = 0, s_chartHiW = 3000; // power axis, in W
static lv_chart_series_t *s_chartSer[HIST_SERIES] = {nullptr}; // widget fallback
static void renderChartImage();
// Scale markers of the primary (power) axis, drawn over the left end of the
// plot area, refreshed by updateChartRange(). The SOC series gets no markers:
// its own fixed 0..100 axis spans the whole chart height by construction.
static lv_obj_t *s_scaleMax = nullptr, *s_scaleZero = nullptr,
                *s_scaleMin = nullptr;
static float s_hist[HIST_POINTS * HIST_SERIES] = {0.0f}; // packed [pt][ser]
static uint32_t s_histTs[HIST_POINTS] = {0};   // unix s per slot, 0 = unknown
static uint8_t s_histOk[HIST_POINTS] = {0};    // 1 = measured, 0 = gap marker
static int s_histCount = 0; // slots stored so far (measured + gap markers)
static int s_histNext = 0;  // next write slot (ring cursor)
static uint32_t s_lastHistMs = 0; // time of the last stored sample
static uint32_t s_lastHistTs = 0; // unix s of the last stored sample
static bool s_histSeeded = false; // history seeded once from the SD log
static bool s_chartStale = false; // samples landed while dark, chart not redrawn yet
static uint32_t s_histSeedStartMs = 0; // boot time used for the no-card grace
static int s_gapCount = 0;          // gaps in the current 24 h window
static uint32_t s_gapSeconds = 0;   // total time missing from them

// --- Access for the web interface -------------------------------------------
// The history ring lives here, so the web interface asks for its points instead
// of keeping a second copy of the numbers. It reads point by point: a copy for
// one request would be 288 * 6 floats plus timestamps, about 8 kB of RAM, and
// the answer is thrown away as soon as it has been sent.

int guiHistoryPoints() { return s_histCount; }

bool guiHistoryPoint(int idx, uint32_t *ts, float *w) {
  if (idx < 0 || idx >= s_histCount) {
    return false;
  }
  // The ring is a ring: the oldest point is not at index 0 but wherever the
  // write cursor is now that many slots ahead. Counting from there is the same
  // order the chart gets (see updateChartRange).
  const int slot = (s_histNext - s_histCount + idx + HIST_POINTS) % HIST_POINTS;
  if (!s_histOk[slot] || s_histTs[slot] == 0) {
    return false; // gap marker, nothing was measured
  }
  *ts = s_histTs[slot];
  memcpy(w, &s_hist[slot * HIST_SERIES], sizeof(float) * HIST_SERIES);
  return true;
}

// Defined below refreshCb (which calls it): ring + chart share one writer so
// restored rows and live samples land in identical state.
static void histPush(const float v[HIST_SERIES], uint32_t ts);

struct AppPage {
  const char *title;
  lv_obj_t *root;                          // page container in the content area
  lv_obj_t *labels[MAX_PAGE_LABELS];       // labels refreshed by the 1 Hz timer
  size_t labelCount;
  void (*build)(AppPage *);
};

// The three buttons under the diagram, in the order Erzeugung / Verbrauch /
// Batterie. Their text lives in the page's label array; the pills themselves are
// only needed here, to change their colour. The label indices are kept next to
// them because the three are not consecutive - the grid button is gone and its
// slot is still in the enum.
static lv_obj_t *s_ovBtn[3] = {nullptr, nullptr, nullptr};
static int s_ovLabel[3] = {0, 0, 0};

// Connector lines of the flow diagram; updated per second.
static lv_obj_t *s_lineGrid = nullptr;   // haus <-> netz
static lv_obj_t *s_linePv = nullptr;     // haus <-> pv
static lv_obj_t *s_lineBat = nullptr;    // haus <-> batterie

// The nodes themselves, with their icons. The diagram is built once and then
// moved rather than rebuilt, because a rebuild would throw away the state that
// lives in it - the connector colours, the arrow directions, the percentage
// inside the battery node - and a page that rearranges itself has to be given a
// new layout at least once.
//
// The node of a node-with-an-icon is the icon's parent (makeNode centres the
// label in the circle), so no second return value was needed for it.
static lv_obj_t *s_nodePv = nullptr;
static lv_obj_t *s_nodeHaus = nullptr;
static lv_obj_t *s_nodeGrid = nullptr;
static lv_obj_t *s_nodeBat = nullptr; // not a makeNode(): icon and SOC together
static lv_obj_t *s_icoPv = nullptr;
static lv_obj_t *s_icoGrid = nullptr;
static lv_obj_t *s_batSoc = nullptr;   // the percentage inside the battery node
static lv_obj_t *s_batIco = nullptr;

// The layout functions, defined further down next to the theme walk's helpers -
// they are one block with it. The page is built before they exist, and the
// layout is part of how the page comes up.
static uint8_t flowCapsKey(const DeviceCaps &c);
static DeviceCaps capsFromKey(uint8_t key);
static void applyFlowLayout(const FlowLayout &L, float houseToBattery, AppPage *ov);

static lv_obj_t *s_statusLabel = nullptr; // link/status badge top-right
static lv_obj_t *s_splashLabel = nullptr; // splash page label
static int s_page = PAGE_OVERVIEW;
static AppPage s_pages[PAGE_COUNT];
static lv_timer_t *s_refreshTimer = nullptr;

// Wi-Fi setup overlay (full-screen QR + SSID), shown while the provisioning
// AP is up and during a short boot test window.
static lv_obj_t *s_apOverlay = nullptr;
static lv_obj_t *s_apQr = nullptr;
static lv_obj_t *s_apSsid = nullptr;
static uint32_t s_apTestUntil = 0; // boot test deadline (ms), 0 = none

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
// Format a label. Uses the C library vsnprintf instead of lv_vsnprintf:
// LVGL's built-in printf gates %f behind LV_USE_FLOAT (which we keep off to
// avoid switching lv_value_precise_t/lv_point_precise_t to float), so every
// "%.2f kW" would otherwise print as a literal 'f'.
//
// The sign rule from NumFmt.h applies here too: a value that rounds to zero is
// shown without its minus.

// Write a label only when the text actually differs.
//
// lv_label_set_text() frees the old string, allocates and formats the new one,
// lays the text out again and ends in lv_obj_invalidate() - even when the new
// text is the one the label already shows. The refresh callback runs every
// second while the device reports every ten, so nine of ten writes would repaint
// the same text and churn the heap for nothing. The formatters below therefore
// compare first; a direct lv_label_set_text() is only for text that is set once.
static void setLabelText(lv_obj_t *label, const char *text) {
  if (label == nullptr) {
    return;
  }
  const char *current = lv_label_get_text(label);
  if (current != nullptr && strcmp(current, text) == 0) {
    return;
  }
  lv_label_set_text(label, text);
}

// The same for the three style properties the refresh writes. A style write goes
// through lv_obj_refresh_style(), which invalidates the object whatever the value
// was - on the flow page that is the bounding box of a whole ring sector per
// write. Compare what the object resolves and write only a real change.
static void setTextColor(lv_obj_t *obj, lv_color_t color) {
  if (obj == nullptr) {
    return;
  }
  if (lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), color)) {
    return;
  }
  lv_obj_set_style_text_color(obj, color, LV_PART_MAIN);
}

static void setLineColor(lv_obj_t *obj, lv_color_t color) {
  if (obj == nullptr) {
    return;
  }
  if (lv_color_eq(lv_obj_get_style_line_color(obj, LV_PART_MAIN), color)) {
    return;
  }
  lv_obj_set_style_line_color(obj, color, LV_PART_MAIN);
}

static void setBgColor(lv_obj_t *obj, lv_color_t color) {
  if (obj == nullptr) {
    return;
  }
  if (lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_MAIN), color)) {
    return;
  }
  lv_obj_set_style_bg_color(obj, color, LV_PART_MAIN);
}

// A power on the display: whole watts below 1 kW, kilowatts above it, and the
// decimal point of the language this firmware was built for. The four values of
// the overview went through setText() until now, which put a dot in a German
// build while the energy page beside it writes a comma.
static void setPower(lv_obj_t *label, float watts) {
  char buf[48];
  fmtPower(buf, sizeof(buf), watts);
  setLabelText(label, buf);
}

static void setText(lv_obj_t *label, const char *fmt, ...) {
  char buf[64];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  numDropNegZero(buf);
  setLabelText(label, buf);
}

// Same, but for rows that print numbers: the decimal separator is a comma, as
// on the Energie page and in the portal. snprintf always writes a point, so it
// is swapped afterwards. Never use this for text rows - a date like
// "29.09.2026" would come out as "29,09,2026".
static void setNum(lv_obj_t *label, const char *fmt, ...) {
  char buf[64];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  for (char *q = buf; *q; q++) {
    if (*q == '.') {
      *q = ',';
    }
  }
  numDropNegZero(buf);
  setLabelText(label, buf);
}

static lv_obj_t *makeLabel(lv_obj_t *parent, const char *text,
                           const lv_font_t *font, lv_color_t color) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, text);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  return l;
}

// Corner radius of everything that can be pressed. One value for the whole
// interface: it was 8 for the buttons and 6 for the three rows on the Service
// page, and next to each other the two radii read as two different kinds of
// control rather than as one. 8 px is what the buttons already had, and it still
// looks right on a 26 px row (half the height would be 13).
#define ROW_RADIUS 8

static lv_obj_t *makeButton(lv_obj_t *parent, const char *symbol,
                            lv_event_cb_t cb, void *userData) {
  lv_obj_t *btn = lv_button_create(parent);
  // No shadow, like every other button in this UI. LVGL's own button style
  // carries one - 3 px wide, half opaque, 4 px down - and where our code forgets
  // to switch it off, that one button looks like it came from somewhere else.
  // The language of the interface is flat panels with a 1 px border; a drop
  // shadow is not part of it.
  lv_obj_set_style_shadow_width(btn, 0, 0);
  lv_obj_set_style_bg_color(btn, COL_BAR, 0);
  lv_obj_set_style_bg_color(btn, COL_ACCENT, LV_STATE_PRESSED);
  lv_obj_set_style_radius(btn, ROW_RADIUS, 0);
  lv_obj_set_style_border_width(btn, 1, 0);
  lv_obj_set_style_border_color(btn, COL_MUTED, 0);
  lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, userData);
  lv_obj_t *l = lv_label_create(btn);
  lv_label_set_text(l, symbol);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_28_uml, 0);
  // White, and not uiText(), for the reason the code row on the Service page
  // gives: a button sits on the navigation bar, the bar is COL_BAR in both
  // themes, so the text must not follow the theme. With uiText() this was only
  // wrong after a boot into the light theme - the walk leaves a label inside the
  // bar alone, so a theme switch kept the boot colour and hid the mistake.
  lv_obj_set_style_text_color(l, FLOW_WHITE, 0);
  lv_obj_center(l);
  return btn;
}

// White circular node with centered inner text (reference "flow-item__icon").
// Returns the inner label so callers can update it (battery SOC).
static lv_obj_t *makeNode(lv_obj_t *parent, int x, int y, int d,
                          const char *inner, const lv_font_t *font) {
  lv_obj_t *node = lv_obj_create(parent);
  lv_obj_set_size(node, d, d);
  lv_obj_set_pos(node, x - d / 2, y - d / 2);
  lv_obj_set_style_radius(node, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(node, FLOW_WHITE, 0);
  lv_obj_set_style_border_width(node, 2, 0);
  lv_obj_set_style_border_color(node, FLOW_BORDER, 0);
  lv_obj_set_style_pad_all(node, 0, 0);
  lv_obj_set_style_shadow_width(node, 0, 0);
  lv_obj_t *lbl = makeLabel(node, inner, font, FLOW_GRAY);
  lv_obj_center(lbl);
  return lbl;
}

// Value label under a node: red number when live, gray when "no data".
static lv_obj_t *makeValueLabel(lv_obj_t *parent, int x, int y) {
  lv_obj_t *l = makeLabel(parent, "--", &lv_font_montserrat_16_uml, FLOW_LINE);
  lv_obj_set_pos(l, x, y);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_width(l, 120);
  return l;
}

// Position a label so its centre sits exactly on (cx, cy). Used for the flow
// arrows so the glyph sits precisely on the connector line.
static void placeArrow(lv_obj_t *label, lv_coord_t cx, lv_coord_t cy) {
  lv_obj_update_layout(label);
  lv_obj_set_pos(label, cx - lv_obj_get_width(label) / 2,
                  cy - lv_obj_get_height(label) / 2);
}

// One sector of the ring: a single polyline from one node's angle to the next.
//
// Not an lv_arc, which would be the obvious tool: it takes its radius from
// min(width, height), so it can only ever draw a circle, and the ring here is 172 x 92.
//
// The points go into a static array and stay there: lv_line_set_points() keeps the
// pointer it is handed, and a local array would be gone before the first draw. Four
// degrees a step, so 45 points for the long sector - 1.5 px of deviation on a 172 px
// ellipse - and 544 bytes for all three.
struct KeilLinie {
  lv_obj_t *ln;
  lv_point_precise_t p[46];
  // Where this sector's arrowhead stands. Kept here because the arrowhead's three
  // points are written again on every refresh - the direction is a run-time thing -
  // and this is the only place that knows the angle.
  float pfeilGrad;
  // The sector's arrowhead: one three-point polyline, tip in the middle. Its own
  // object and its own points for the same reason the sector has them - lv_line keeps
  // the array it is handed.
  lv_obj_t *pfeil;
  lv_point_precise_t sp[3];
  // Whether sp[] already holds the points of the direction now on screen. The
  // refresh calls this once per sector per second and the direction only changes
  // when a flow turns, so rewriting the same three points would invalidate the
  // mark for nothing. applyFlowLayout() hides the marks when the geometry moves,
  // which clears this with them.
  bool pfeilAn;
  bool pfeilAuf;
};
static KeilLinie s_keil[3]; // 0 = PV -> Netz, 1 = PV -> Akku, 2 = Akku <-> Netz

// The three connectors' arrowheads: the same three-point polyline on a straight line.
// 0 = PV, 1 = Netz, 2 = Akku - the order the refresh uses.
struct SpeerLinie {
  lv_obj_t *ln;
  lv_point_precise_t p[3];
};
static SpeerLinie s_speer[3];
// Whether the battery arrowhead currently points house -> battery (the house
// exports into the charging battery) instead of the stored hub -> node
// direction. It is a merk and not a computation because the swap in the refresh
// exchanges the two stored ends: doing it unconditionally on every tick would
// flip the arrow back and forth each second while the export lasts.
static bool s_batPfeilGedreht = false;
// The same merk for the grid connector: while the household exports, the arrow
// on the grid link points out of the hub into the meter instead of the stored
// hub -> node direction.
static bool s_gridPfeilGedreht = false;

// ONE width for every line and every mark in the diagram: the ring's three sectors, the
// three connectors and all six arrowheads. 3 px, tried at the user's request - the two
// steps before, and what each of them showed:
//
//   5 px red / 3 px grey for the ring, 4 px red / 2 px grey for the connectors, and a
//   4 px font glyph for the arrowheads. Four weights for lines that are all the same kind
//   of thing, and the weight said "flow" twice over - once as a width and once as a
//   colour. It is the colour alone now.
//
//   2 px everywhere after that: no ladder left, but the ring became a hairline and the
//   eye had nothing to hang the structure on, because nothing in the drawing was heavier
//   than anything else.
//
//   3 px everywhere is the middle of the two. If the connectors turn out to be too heavy
//   next to the ring, this is the one number to change - and it is then worth splitting
//   in two again, because the ring is the drawing and the marks are annotations on it.
static const int kLinieBreite = 3;

// Show one connector's arrowhead when there is a connector to put it on and something
// runs along it - both, and never one alone. The layout owns the first, the refresh the
// second, and this is where the two meet.
static void speerPfeilSetzen(int k, bool sichtbar, bool fliesst) {
  lv_obj_t *pfeil = s_speer[k].ln;
  if (pfeil == nullptr) {
    return;
  }
  if (sichtbar && fliesst) {
    lv_obj_remove_flag(pfeil, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(pfeil, LV_OBJ_FLAG_HIDDEN);
  }
}

static int16_t keilPunkte(lv_point_precise_t *p, int16_t max, const UiFlow &f,
                          float vonGrad, float bisGrad) {
  int16_t n = (int16_t)((bisGrad - vonGrad) / 4.0f);
  if (n > max - 2) {
    n = max - 2;
  }
  if (n < 1) {
    n = 1; // a sector narrower than a step still has two ends to draw
  }
  for (int16_t i = 0; i <= n; i++) {
    const float g =
        (vonGrad + (bisGrad - vonGrad) * (float)i / (float)n) * 0.0174532925f;
    p[i].x = (int16_t)(f.hubX + f.rx * cosf(g));
    p[i].y = (int16_t)(f.hubY + f.ry * sinf(g));
  }
  return n + 1;
}

// Colour one sector's two polylines and write the figure in its gap.
//
// BOTH FROM ONE NUMBER, which is the point: a sector that is red while its figure says
// "--" would be a diagram arguing with itself, and this way it cannot - the colour and
// the text are decided by the same comparison against the same threshold.
// Colour one sector: red and thick while something goes that way, thin and grey while
// nothing does.
//
// The FIGURE that used to stand on each sector is gone, and the gap it stood in with it
// - a hole in the ring with nothing in it is not a design, it is a gap. Seven numbers on
// a 480 px screen is one too many: four of them are the values under the nodes, and
// three more on the ring were more than the picture could carry at a glance. What the
// ring still has to say is which ways are open, and that is what a lit arc says.
//
// The WIDTH is not touched here any more: it was a ladder, 5 px red while something ran
// and 3 px grey while nothing did, and that is two signals for one fact. It is written
// once, at kLinieBreite, and the colour alone says which ways are open.
static void keilSetzen(int k, bool fliesst) {
  // fliesst, not aktiv: the i18n check reads the sources with the comments stripped
  // and refuses a German UI text appearing in an identifier, and "aktiv" is the text
  // of T_D_BADGE_LIVE. The panel already calls this fliesst everywhere else.
  setLineColor(s_keil[k].ln, fliesst ? FLOW_RED : FLOW_LINE);
}

// The arrowhead on the sector. Where it stands, which way it points and how far its two
// barbs reach is flowKeilPfeil()'s work and is host-tested there; this hands the three
// points to LVGL and shows or hides the object.
//
// The points are rewritten only when the direction differs from the one already
// drawn, because they depend on the direction and the direction is a run-time
// thing: the lower right sector can be lit either way round. There is no
// rotation and no font involved: the mark is three points of a 2 px line, so
// nothing here can be off by a label box.
static void keilPfeilSetzen(int k, bool fliesst, bool laeuftAuf) {
  lv_obj_t *pfeil = s_keil[k].pfeil;
  if (pfeil == nullptr) {
    return;
  }
  if (!fliesst) {
    s_keil[k].pfeilAn = false;
    lv_obj_add_flag(pfeil, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  if (!s_keil[k].pfeilAn || s_keil[k].pfeilAuf != laeuftAuf) {
    const FlowPfeil fp = flowKeilPfeil(ui().flow, s_keil[k].pfeilGrad, laeuftAuf);
    s_keil[k].sp[0].x = fp.armX[0];
    s_keil[k].sp[0].y = fp.armY[0];
    s_keil[k].sp[1].x = fp.spitzeX;
    s_keil[k].sp[1].y = fp.spitzeY;
    s_keil[k].sp[2].x = fp.armX[1];
    s_keil[k].sp[2].y = fp.armY[1];
    lv_line_set_points(pfeil, s_keil[k].sp, 3);
    setLineColor(pfeil, FLOW_RED);
    s_keil[k].pfeilAn = true;
    s_keil[k].pfeilAuf = laeuftAuf;
  }
  lv_obj_remove_flag(pfeil, LV_OBJ_FLAG_HIDDEN);
}

// Summary card (portal "info-box"): one red value line with the unit appended
// inline ("12,3 kWh", "87 %") and a muted caption at the bottom. The value is
// refreshed from data; the caption stays static.
static void makeStatCard(lv_obj_t *parent, int x, int y, int w, int h,
                         const char *caption, lv_obj_t **valOut,
                         lv_obj_t **capOut) {
  lv_obj_t *card = lv_obj_create(parent);
  lv_obj_set_size(card, w, h);
  lv_obj_set_pos(card, x, y);
  // The same grey as the bars, the rows and the bars in the navigation, not the
  // darker card colour the chart card and the energy buttons use: one grey for
  // every panel-shaped field on the display reads as one family, and the two
  // greys next to each other only said "these two kinds of field". The border
  // goes with it - COL_BORDER is darker than the fill, which on a card is an
  // inner groove, and a field that is lighter than the page needs no edge.
  lv_obj_set_style_bg_color(card, COL_BAR, 0);
  lv_obj_set_style_radius(card, 10, 0);
  lv_obj_set_style_border_width(card, 0, 0);
  lv_obj_set_style_pad_all(card, 0, 0);
  lv_obj_set_style_shadow_width(card, 0, 0);

  lv_obj_t *val = makeLabel(card, "--", &lv_font_montserrat_28_uml, FLOW_RED);
  lv_obj_align(val, LV_ALIGN_TOP_MID, 0, 17);
  lv_obj_t *cap = makeLabel(card, caption, &lv_font_montserrat_16_uml, COL_MUTED);
  lv_obj_align(cap, LV_ALIGN_BOTTOM_MID, 0, -11);

  if (valOut) {
    *valOut = val;
  }
  if (capOut) {
    *capOut = cap;
  }
}

// ---------------------------------------------------------------------------
// "Energie" page helpers
// ---------------------------------------------------------------------------
// The bar geometry lives in the board's layout now - see UiBars. It used to be the
// six literals below, and a second board could not widen its bars because this page
// asked for 440 px and got 440 px whatever the screen was: on an 800 px panel the
// track stopped at 460 and the right third of the screen stayed empty.

// "< 1000 kWh" prints as "12,4 kWh", above that in MWh ("1,23 MWh"). The
// decimal separator is a comma, as in the portal.
static void setEnergyValue(lv_obj_t *label, float wh) {
  char buf[32];
  if (wh < 1000000.0f) {
    fmtNumComma(buf, sizeof(buf), "%.1f kWh", (double)(wh / 1000.0f));
  } else {
    fmtNumComma(buf, sizeof(buf), "%.2f MWh", (double)(wh / 1000000.0f));
  }
  setLabelText(label, buf);
}

// The meter values of the selected period, in Wh, in the panel's terms.
//
// The whole arithmetic is in rulePeriod() (src/device/Rules.h): which counter
// belongs to which period, what to do with an external generator that the
// device's own counters do not see, that the feed-in counter arrives negative,
// and that own use is clamped at zero. What that leaves here is only the order
// the bars are drawn in - and the note on the battery, which is why own use is
// generation minus feed-in and not a separate number: everything the device
// produced that was not fed in was used here, directly, through the external
// generator, or as charge in the battery. That charge counts because this
// battery supplies the house alone and never feeds in, so its discharge shows
// up in a different period as consumption - which is why nothing is counted
// twice here.
static void energyPeriodValues(const DeviceState &s, int period,
                               float out[ENERGY_ROWS]) {
  const PeriodValues v = rulePeriod(s, period);
  out[EB_VAL_PV] = v.genWh;
  out[EB_VAL_FEED] = v.feedWh;
  out[EB_VAL_GRID] = v.gridDrawWh;
  out[EB_VAL_LOAD] = v.houseWh;
  out[EB_VAL_SELF] = v.ownWh;
}

// The five figures of one period plus the two percentages, for whoever needs
// them as numbers instead of as bars. The web interface asks here, so its JSON
// and the Energie page cannot report different numbers for the same period.
//
// period is 0 day, 1 month, 2 year, 3 total.
//
// The two percentages are different questions and are answered differently:
//
//   Autarkie             = Eigenverbrauch / Verbrauch
//                       = what the household covered itself
//   Eigenverbrauchsquote = Eigenverbrauch / (Eigenverbrauch + Einspeisung)
//                       = of everything the plant handed to the house or to the
//                         grid, how much went to the house
//
// The denominator of the quote is *not* the generation: what went into the
// battery during the period is neither of the two, and counting it would give a
// plant that charges at noon a better quote than one that does not. The clamp
// stays for the same reason it was there: the counters run apart for a moment
// after a device restart.
//
// Both are NaN where the meters they need are not there (ruleOwnKnown()): the
// caller writes a dash, and the JSON turns NaN into null. "100 %" for a device
// that measures no consumption would be an answer nobody asked for.
void guiEnergyPeriod(int period, float wh[5], float *autarky,
                     float *ownShare) {
  const DeviceState &s = deviceState();
  energyPeriodValues(s, period, wh);
  const float own = wh[EB_VAL_SELF];
  const float feed = wh[EB_VAL_FEED];
  const float load = wh[EB_VAL_LOAD];
  if (!ruleOwnKnown(s)) {
    *autarky = NAN;
    *ownShare = NAN;
    return;
  }
  *autarky = load > 0.0f ? own / load * 100.0f : NAN;
  if (*autarky < 0.0f) {
    *autarky = 0.0f;
  }
  const float gehabt = own + feed;
  *ownShare = gehabt > 0.0f ? own / gehabt * 100.0f : NAN;
  if (*ownShare > 100.0f) {
    *ownShare = 100.0f;
  }
}

// Highlight the active period button (portal dashboard style).
//
// The text of the active button is one fixed colour, not the page background:
// the button has a background of its own, and the theme walk deliberately leaves
// the text on such objects alone - a themed colour here would keep whatever the
// theme was when the pages were built and disagree with the rest of the page
// after a switch. Dark on the blue is also the better of the two (about 5.4:1
// against white on it).
static const lv_color_t COL_ON_ACCENT = lv_color_hex(0x141414);

static void energySelectStyle() {
  for (int i = 0; i < ENERGY_PERIODS; i++) {
    if (!s_ebarBtn[i]) {
      continue;
    }
    lv_obj_set_style_bg_color(s_ebarBtn[i],
                              i == s_energyPeriod ? COL_ACCENT : COL_CARD, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_ebarBtn[i], 0),
                                i == s_energyPeriod ? COL_ON_ACCENT : COL_MUTED,
                                0);
  }
}

static void energyPeriodCb(lv_event_t *e) {
  s_energyPeriod = (int)(intptr_t)lv_event_get_user_data(e);
  energySelectStyle();
  // The values follow on the next 1 Hz tick; no immediate redraw needed.
}

// ---------------------------------------------------------------------------
// Page builders
// ---------------------------------------------------------------------------

// Energiefluss diagram (reference layout: PV left, haus center, batterie
// bottom-centre below haus, netz right).
// Defined further down with flowCapsKey(), and used up here: the ring's six polylines
// need the layout's sector angles, and the layout needs the stored capabilities. The
// declaration is here rather than the definition because the page that draws the
// diagram comes first.
static DeviceCaps capsFromKey(uint8_t key);

static void pageBuildOverview(AppPage *p) {
  lv_obj_t *root = p->root;

  // The layout of the last device that answered, not of this one: the caps are in the
  // answer and the answer has not come yet. With nothing stored the key is 0xFF, which
  // yields the full layout - the one this page was drawn for. Built first because the
  // ring's three polylines need the sector angles and the netz node needs its place;
  // every position below that looks hardcoded is overwritten by applyFlowLayout() with
  // these same values.
  const FlowLayout fl = flowLayoutFor(capsFromKey(s_flowKey), ui());
  const UiFlow &fu = ui().flow;

  // The diagram gets a container of its own, so the room the four buttons free up
  // below can be given to the whole thing by moving one object. Its background is
  // transparent on purpose: the theme walk treats "no background of its own" as
  // "still on the page background", so the values and the legend inside it follow
  // the theme like everything else on the background.
  lv_obj_t *flow = lv_obj_create(root);
  lv_obj_set_size(flow, ui().screenW, ui().flow.flowH);
  lv_obj_set_pos(flow, 0, FLOW_Y);
  lv_obj_set_style_bg_opa(flow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(flow, 0, 0);
  lv_obj_set_style_pad_all(flow, 0, 0);

  // Node circles. Everything from here to the island warning is a child of the
  // container, with the coordinates it had on the page. The house and the
  // battery come from the built-in Montserrat (it has no pylon and no solar
  // panel), the other two from the MDI font.
  // haus. Drawn at its own size, from the font that has the glyph in it.
  //
  // The house has always come out of the 28 px uml font - and out of its
  // fallback, because that font carries no symbols at all: it was generated with
  // --lv-fallback lv_font_montserrat_28, so LV_SYMBOL_HOME was drawn by LVGL's
  // built-in 28 px and then stretched to 320 % to fill the node. A glyph stretched
  // three times its own size is a blur, the same lesson the PV icon has already
  // taught twice today.
  //
  // lv_font_montserrat_36 has the symbol itself (62 of them, 0xF015 among them),
  // and its house is about 26 px tall - at 100 % that is the same 66 px in the
  // 92 px circle as before, drawn from 36 px of information instead of 28 px, and
  // with nothing scaled. The uml variant of that size would add ~8 kB of flash for
  // the two letters the house does not have.
  lv_obj_t *hausIco =
      makeNode(flow, 240, 82, 92, LV_SYMBOL_HOME, &lv_font_montserrat_36);
  s_nodeHaus = lv_obj_get_parent(hausIco);
  s_icoPv = makeNode(flow, 60, 80, 60, kSolarIcon, &lv_font_mdi_icons_28); // pv
  // The pivot is the middle: the default is the top left corner, and a scaled
  // icon grows to the lower right from there instead of staying in its circle.
  lv_obj_set_style_transform_pivot_x(s_icoPv, LV_PCT(50), 0);
  lv_obj_set_style_transform_pivot_y(s_icoPv, LV_PCT(50), 0);
  s_nodePv = lv_obj_get_parent(s_icoPv);
  // Battery node: battery icon on top, SOC % below (inside the node).
  lv_obj_t *bat = lv_obj_create(flow);
  lv_obj_set_size(bat, 60, 60);
  lv_obj_set_pos(bat, 240 - 30, 210 - 30); // centred below the house
  lv_obj_set_style_radius(bat, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(bat, FLOW_WHITE, 0);
  lv_obj_set_style_border_width(bat, 2, 0);
  lv_obj_set_style_border_color(bat, FLOW_BORDER, 0);
  lv_obj_set_style_pad_all(bat, 0, 0);
  lv_obj_set_style_shadow_width(bat, 0, 0);
  // Battery icon + SOC % grouped near the node centre (icon just above the
  // centre line, percentage just below it). BATTERY_3 is the three-quarter
  // glyph: a completely full battery next to a "71 %" reading below it just
  // looks wrong. Resolved through the font fallback chain (uml -> montserrat,
  // which covers the 0xF240 symbol block).
  s_batIco =
      makeLabel(bat, LV_SYMBOL_BATTERY_3, &lv_font_montserrat_20_uml, FLOW_GRAY);
  lv_obj_align(s_batIco, LV_ALIGN_CENTER, 0, -7);
  s_batSoc = makeLabel(bat, "--", &lv_font_montserrat_14_uml, FLOW_GRAY);
  lv_obj_align(s_batSoc, LV_ALIGN_CENTER, 0, 9);
  p->labels[OV_BAT_SOC] = s_batSoc;
  s_nodeBat = bat;

  // NETZ node: the transmission tower.
  s_icoGrid = makeNode(flow, fl.grid.x, fl.grid.y, ui().flow.sideD, kFlowGridIcon,
                       &lv_font_mdi_icons_28);
  s_nodeGrid = lv_obj_get_parent(s_icoGrid);

  // Connector lines (haus <-> node), animated later via color/style.
  static const lv_point_precise_t ptsGrid[2] = {{240, 82}, {420, 80}};
  static const lv_point_precise_t ptsPv[2] = {{240, 82}, {60, 80}};
  static const lv_point_precise_t ptsBat[2] = {{240, 82}, {240, 210}};
  s_lineGrid = lv_line_create(flow);
  s_linePv = lv_line_create(flow);
  s_lineBat = lv_line_create(flow);
  lv_line_set_points(s_lineGrid, ptsGrid, 2);
  lv_line_set_points(s_linePv, ptsPv, 2);
  lv_line_set_points(s_lineBat, ptsBat, 2);
  // ONE width for all three connectors, lit or not, and the same 2 px the arrowheads
  // are drawn in. It was a ladder: 4 px red while something ran, 2 or 3 px grey while
  // nothing did, and the two were never the same grey - the netz line rested at 3 px and
  // the other two at 2. A 4 px line under a 2 px arrowhead is a line and a mark that do
  // not belong to each other, so the weight now says nothing at all and the colour says
  // everything: red where the power runs, grey where it does not.
  lv_obj_set_style_line_width(s_lineGrid, kLinieBreite, 0);
  lv_obj_set_style_line_width(s_linePv, kLinieBreite, 0);
  lv_obj_set_style_line_width(s_lineBat, kLinieBreite, 0);
  lv_obj_set_style_line_rounded(s_lineGrid, true, 0);
  lv_obj_set_style_line_rounded(s_linePv, true, 0);
  lv_obj_set_style_line_rounded(s_lineBat, true, 0);
  lv_obj_set_style_line_color(s_lineGrid, FLOW_LINE, 0);
  lv_obj_set_style_line_color(s_linePv, FLOW_LINE, 0);
  lv_obj_set_style_line_color(s_lineBat, FLOW_LINE, 0);
  lv_obj_move_background(s_lineGrid);
  lv_obj_move_background(s_linePv);
  lv_obj_move_background(s_lineBat);

  // The ring, and its three sectors. This is the part of the diagram that changed for
  // the design: the three outer nodes now stand ON an ellipse, and the three direct
  // ways between them - panels into the meter over the top, panels into the battery
  // down the left, battery and meter across the lower right - are three sectors cut out
  // of that ellipse. The connection is not drawn as a line of its own; the sector IS the
  // connection, and a lit one reads as a way from one node to the next because both its
  // ends land on nodes.
  //
  // Grey while nothing goes that way, red while something does, which is why all six
  // polylines exist from the start and are only recoloured: the ring has to be there
  // when nothing moves, or the diagram loses its shape.
  //
  // Drawn before the nodes, like the connectors: a node circle is opaque and covers the
  // end of the sector it stands on.
  {
    const FlowArc *keile[3] = {&fl.keilOben, &fl.keilAkku, &fl.keilNetz};
    for (int k = 0; k < 3; k++) {
      const int16_t n = keilPunkte(s_keil[k].p, 46, fu, keile[k]->vonGrad,
                                    keile[k]->bisGrad);
      s_keil[k].ln = lv_line_create(flow);
      lv_line_set_points(s_keil[k].ln, s_keil[k].p, n);
      lv_obj_set_style_line_rounded(s_keil[k].ln, true, 0);
      lv_obj_set_style_line_width(s_keil[k].ln, kLinieBreite, 0);
      lv_obj_set_style_line_color(s_keil[k].ln, FLOW_LINE, 0);
      lv_obj_move_background(s_keil[k].ln);
      // The arrowhead on the same sector. Its three points are written in
      // keilPfeilSetzen() and not here, because they depend on the direction and the
      // direction is a run-time thing - so this only creates the object, styles it and
      // gives it a first set of points to own. Created after the arc and NOT moved to
      // the background, because it has to be in front of it: a 2 px mark across a 5 px
      // arc is only readable if it is on top. 2 px and not 3: the arc it lies across is
      // 5 px thick, and a mark as thick as the line it interrupts says nothing.
      s_keil[k].pfeilGrad = keile[k]->pfeilGrad;
      const FlowPfeil fp = flowKeilPfeil(fu, keile[k]->pfeilGrad, true);
      s_keil[k].sp[0].x = fp.armX[0];
      s_keil[k].sp[0].y = fp.armY[0];
      s_keil[k].sp[1].x = fp.spitzeX;
      s_keil[k].sp[1].y = fp.spitzeY;
      s_keil[k].sp[2].x = fp.armX[1];
      s_keil[k].sp[2].y = fp.armY[1];
      s_keil[k].pfeil = lv_line_create(flow);
      lv_line_set_points(s_keil[k].pfeil, s_keil[k].sp, 3);
      lv_obj_set_style_line_rounded(s_keil[k].pfeil, true, 0);
      lv_obj_set_style_line_width(s_keil[k].pfeil, kLinieBreite, 0);
      lv_obj_set_style_line_color(s_keil[k].pfeil, FLOW_RED, 0);
      lv_obj_add_flag(s_keil[k].pfeil, LV_OBJ_FLAG_HIDDEN);
    }
  }

  // Values under each node. The netz direction ("Bezug" / "Einspeisung") is not
  // spelled out: the sign is already visible in the value, the arrow on the
  // connector shows where the power goes, and the status table below names it.
  p->labels[OV_GRID_VAL] = makeValueLabel(flow, 360, 118);

  // Haus value sits right of the vertical battery line (x=240) so the line no
  // longer runs through the text.
  // House consumption: nudged up and left (10 up / 5 right, then 5 up / 5 left)
  // so the number visually belongs to the house node above it.
  p->labels[OV_HOUSE_VAL] = makeValueLabel(flow, 250, 120);
  p->labels[OV_PV_VAL] = makeValueLabel(flow, 0, 116);
  p->labels[OV_BAT_VAL] = makeValueLabel(flow, 180, 247);

  // The three connectors' arrowheads: three-point polylines on the line, like the
  // ring's own. Their points are written in applyFlowLayout(), which is where the
  // lines' midpoints are worked out anyway; here they only come into being.
  for (int k = 0; k < 3; k++) {
    s_speer[k].ln = lv_line_create(flow);
    s_speer[k].p[1] = {240, 126};
    s_speer[k].p[0] = {233, 126};
    s_speer[k].p[2] = {247, 126};
    lv_line_set_points(s_speer[k].ln, s_speer[k].p, 3);
    lv_obj_set_style_line_rounded(s_speer[k].ln, true, 0);
    lv_obj_set_style_line_width(s_speer[k].ln, kLinieBreite, 0);
    lv_obj_set_style_line_color(s_speer[k].ln, FLOW_RED, 0);
    lv_obj_add_flag(s_speer[k].ln, LV_OBJ_FLAG_HIDDEN);
  }

  // Island mode (grid outage): a red warning triangle between haus and netz,
  // just above the grid connector. Centred on the connector's midpoint (x=330)
  // and 25 px above the line, so it reads as a marker for that link rather than
  // as something attached to a node. Hidden while the grid is connected.
  p->labels[OV_ISLAND] =
      makeLabel(flow, LV_SYMBOL_WARNING, &lv_font_montserrat_20_uml, FLOW_RED);
  placeArrow(p->labels[OV_ISLAND], 330, 56);
  lv_obj_add_flag(p->labels[OV_ISLAND], LV_OBJ_FLAG_HIDDEN);

  // --- The three buttons under the diagram ---
  // One pill per quantity: the icon says which one it is, the text says what is
  // happening, and the colour of the pill says which of the three states it is
  // in. The icons are the ones from the nodes above, so the diagram and the row
  // under it are written in the same picture language - the solar panel comes
  // from the same MDI glyph the PV node uses.
  //
  // They report and are not tappable: a control that changes nothing when it is
  // pressed reads as one that does not work, which is the same argument the
  // pressed colour of the code row makes.
  // All three icons come from one font and one size, and their glyphs have the
  // same advance width, so one x for the icons and one for the texts lines the
  // row up. The power plug is what says "Verbrauch": the house symbol says where
  // the power goes, the plug says that it is being used.
  struct {
    const char *icon;
    const lv_font_t *font;
    LangId id;
    int labelIdx;
  } pills[3] = {
      {kSolarIcon, &lv_font_mdi_icons_24, T_D_ROW_PRODUCTION, OV_T_ERZ},
      {kBtnPlugIcon, &lv_font_mdi_icons_24, T_D_ROW_CONSUMPTION, OV_T_VERB},
      {kBtnBatteryIcon, &lv_font_mdi_icons_24, T_D_ROW_BATTERY, OV_T_BAT},
  };
  for (int i = 0; i < 3; i++) {
    lv_obj_t *btn = lv_obj_create(root);
    lv_obj_set_size(btn, OV_BTN_W, OV_BTN_H);
    lv_obj_set_pos(btn, OV_BTN_X0 + i * OV_BTN_DX, OV_BTN_Y);
    lv_obj_set_style_bg_color(btn, ST_GRAU, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, OV_BTN_R, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    // The icon stays where it is; the text is centred in the room the icon leaves.
    //
    // Not the two as a group: that was tried and looks wrong in a row, because the
    // icons then end up at three different x and three icons that are meant to be a
    // column are not. So the icon keeps its fixed place and the text is centred in
    // what follows it.
    //
    // The room starts at 36 because every glyph in lv_font_mdi_icons_24 has
    // adv_w 384, i.e. 24 px at this size, whatever the icon is. Centring is done in
    // an invisible object rather than by computing an x: the words change at run time
    // - "keine Batterie" is 104 px and "Verbrauch" is 68 - and a computed x has to be
    // recomputed for every one of them, where a centred child moves by itself.
    lv_obj_t *ico = makeLabel(btn, pills[i].icon, pills[i].font, FLOW_WHITE);
    lv_obj_align(ico, LV_ALIGN_LEFT_MID, OV_ICO_X, 0);

    lv_obj_t *raum = lv_obj_create(btn);
    lv_obj_set_pos(raum, OV_ICO_X + OV_ICO_W, 0);
    lv_obj_set_size(raum, ui().flow.pillW - OV_ICO_X - OV_ICO_W, ui().flow.pillH);
    lv_obj_set_style_bg_opa(raum, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(raum, 0, 0);
    lv_obj_set_style_pad_all(raum, 0, 0);
    lv_obj_remove_flag(raum, LV_OBJ_FLAG_SCROLLABLE);

    p->labels[pills[i].labelIdx] =
        makeLabel(raum, tr(pills[i].id), &lv_font_montserrat_14_uml, FLOW_WHITE);
    // CLIP, not the default WRAP: a fixed-width parent makes LVGL wrap, and a pill
    // that breaks its word over two lines is taller than the pill that holds it.
    lv_label_set_long_mode(p->labels[pills[i].labelIdx], LV_LABEL_LONG_MODE_CLIP);
    lv_obj_align(p->labels[pills[i].labelIdx], LV_ALIGN_CENTER, 0, 0);
    s_ovBtn[i] = btn;
    s_ovLabel[i] = pills[i].labelIdx;
  }
  p->labelCount = OV_LABEL_COUNT;

  applyFlowLayout(fl, 0.0f, p);
}

// ---------------------------------------------------------------------------
// The layout, applied to what was built once
// ---------------------------------------------------------------------------
//
// Everything above builds the diagram at fixed positions, because that is what
// an RCT Power needs and it is what the screenshots in the manual show. This is
// the other half: a device that cannot report a household meter or a battery
// gets the diagram its measurements deserve, instead of a house with a zero in
// it.
//
// Applied, not rebuilt. The page carries state - the connector colours, the
// arrow directions, the percentage inside the battery node - and a rebuild would
// throw all of that away. So the objects are moved, hidden and re-typed in
// place, which is also what the theme switch does with the colours.

static void setNodeShown(lv_obj_t *node, const FlowNode &n) {
  if (node == nullptr) {
    return;
  }
  if (!n.visible) {
    lv_obj_add_flag(node, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_remove_flag(node, LV_OBJ_FLAG_HIDDEN);
  lv_obj_set_size(node, n.d, n.d);
  lv_obj_set_pos(node, n.x - n.d / 2, n.y - n.d / 2);
}

// The icon of a node that becomes the hub is scaled the way the house icon is,
// with the pivot in the middle - the default pivot is the top left corner and the
// glyph would grow off to one side.
// How far the icon's label is moved *down* inside its circle, in px. A negative
// value moves it up.
//
// The arithmetic, because it is easy to have this backwards: lv_font_mdi_icons_136
// has line_height 114, base_line 6 and ofs_y -6, so an ink of 114 px begins 12 px
// above the top of the line and ends 12 px above its bottom - the ink already sits
// 12 px above the middle of the line, and lv_obj_center() puts the middle of the
// line in the middle of the circle. So +12 would put the ink exactly in the centre,
// and each step of looking has gone further up from there: 8 px, 10 px, 4 px, 7 px
// and 12 px, which leaves the ink 37 px above the centre of a 190 px circle. That is
// the fifth step in one direction and it is where the glyph belongs: the circle is
// the frame, and an icon in its middle floats between the number below and the
// empty space above instead of sitting in the upper half, where the eye looks
// first.
//
// Only for that one icon and only in that one layout. The 28 px font has an ink of
// 25 px in a 28 px line, four px above its middle, and it has been drawn centred
// since the day it arrived; correcting it would move a glyph in a 60 px circle that
// nobody had complained about, in the one diagram that every device shows.
static const int16_t kIcoLabelRunter = -37;

static void setNodeIconScale(lv_obj_t *ico, bool gross) {
  if (ico == nullptr) {
    return;
  }
  lv_obj_set_style_transform_scale(ico, gross ? 320 : 256, 0); // 256 = 1.0
  lv_obj_set_style_transform_pivot_x(ico, LV_PCT(50), 0);
  lv_obj_set_style_transform_pivot_y(ico, LV_PCT(50), 0);
}

static void setLinkShown(lv_obj_t *line, const FlowLink &l) {
  if (line == nullptr) {
    return;
  }
  if (!l.visible) {
    lv_obj_add_flag(line, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_remove_flag(line, LV_OBJ_FLAG_HIDDEN);
  // lv_line_set_points() keeps the pointer, so the points have to live as long as
  // the line does - hence static and not on the stack.
  static lv_point_precise_t pts[3][2];
  const int which = (line == s_linePv) ? 0 : (line == s_lineGrid ? 1 : 2);
  pts[which][0].x = l.x1;
  pts[which][0].y = l.y1;
  pts[which][1].x = l.x2;
  pts[which][1].y = l.y2;
  lv_line_set_points(line, pts[which], 2);
}

static void setValueShown(lv_obj_t *label, const FlowValue &v) {
  if (label == nullptr) {
    return;
  }
  if (!v.visible) {
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
  // The width comes from the layout because the font does not always fit the
  // 120 px the label was created with: in 36 px, "1,23 kW" is 133 px, and a
  // label too narrow for its text wraps it onto a second line.
  if (v.w > 0) {
    lv_obj_set_width(label, v.w);
  }
  // lv_obj_set_pos() puts a label's corner where it is told, not its middle. Four
  // of the five values were drawn that way from the start and their numbers were
  // placed for it; the one-node value says centreY, because there the number is
  // supposed to be in the middle of the band under the circle - and being 16 px
  // off is exactly what it was before this was stated.
  if (v.centreY) {
    lv_obj_update_layout(label);
    lv_obj_set_pos(label, v.x, v.y - lv_obj_get_height(label) / 2);
  } else {
    lv_obj_set_pos(label, v.x, v.y);
  }
  // The gross value is 36 px: it is the content of the page in that layout, and
  // a scaled 28 px label would have cost nothing but looked like a copy. The
  // built-in font and not one of the _uml ones - those carry the umlauts the
  // texts need, and a number with "W" and "kW" has none. That is the one label
  // that cannot show an umlaut, and it cannot need to.
  lv_obj_set_style_text_font(label,
                             v.gross ? &lv_font_montserrat_36
                                     : &lv_font_montserrat_16_uml,
                             0);
}

// Which layout is on the wall. The four facts the layout depends on as one
// byte: the three meters and whether the device has said anything at all.
//
// The byte is stored, because the capabilities arrive with the first answer -
// about ten seconds after boot - and a diagram that rearranges itself then looks
// like a fault on a panel that is meant to be looked at, not diagnosed. So the
// page is built with the layout of the last device that answered, and a device
// that says otherwise is applied once, noted, and remembered for the next boot.
static uint8_t flowCapsKey(const DeviceCaps &c) {
  return (uint8_t)((c.houseMeter ? 1u : 0u) | (c.battery ? 2u : 0u) |
                   (c.gridMeter ? 4u : 0u) | (c.isKnown() ? 8u : 0u));
}

static DeviceCaps capsFromKey(uint8_t key) {
  DeviceCaps c = {};
  c.houseMeter = (key & 1u) != 0;
  c.battery = (key & 2u) != 0;
  c.gridMeter = (key & 4u) != 0;
  // The bit that says "the device has answered" only matters for a stored key
  // that says nothing: three false bits mean a device that measures none of the
  // three, which is a real answer, and bit 3 keeps it from being mistaken for
  // "nothing answered yet".
  c.sleepsWithoutGeneration = (key & 8u) != 0; // makes isKnown() true
  return c;
}

// What is on the wall now. 0xFF is not a key any device can produce, so the
// first call always applies - which is what a page that was just built wants.
// The layout that is on the wall, kept because the refresh runs every second and
// has to know what the layout decided: an arrow belongs to a connection, and only
// the layout knows whether there is one. Without this the layout hid the three
// arrows and the refresh, on its next tick, put the PV one back - which is why a
// red arrowhead sat on the page with nothing under it.
static FlowLayout s_layout;

static void applyFlowLayout(const FlowLayout &L, float houseToBattery, AppPage *ov) {
  s_layout = L;
  // A new layout stores the links hub -> node again, so both direction merks
  // have to start over - otherwise the arrows would still read the swapped
  // ends of the device that was drawn before.
  s_batPfeilGedreht = false;
  s_gridPfeilGedreht = false;
  setNodeShown(s_nodePv, L.pv);
  setNodeShown(s_nodeHaus, L.house);
  setNodeShown(s_nodeGrid, L.grid);
  setNodeShown(s_nodeBat, L.battery);
  // Only the PV node changes its size between the layouts, so only it needs its
  // icon re-scaled; the house is the hub whenever it is there at all, and the
  // other two are always outer nodes. The percentage inside the battery node
  // needs nothing either - a hidden parent hides its children with it.
  if (L.pvIcoNative) {
    // Drawn 1:1 from a font that has this size. It was a 28 px glyph scaled to
    // 480 %, which is a 134 px glyph drawn from 28 px of information - on a
    // panel that is read from across a room that is a smudge, and this is the
    // whole page on a device without meters.
    lv_obj_set_style_text_font(s_icoPv, &lv_font_mdi_icons_136, 0);
    lv_obj_set_style_transform_scale(s_icoPv, 256, 0); // 256 = 1.0
    // Both fonts change with the layout, and the font is what decides the height
    // of the label's line box, so the place in the node has to be set again in
    // both branches. Only this branch moves it afterwards: the offset belongs to
    // the metrics of the 136 px font and to what the eye asked for on that page.
    // Applied to the small icon as well it pushed the glyph 6 px towards the top
    // of its 60 px circle, which is the one place on the panel where everybody
    // can see that a number belongs to a font and not to a picture.
    lv_obj_update_layout(s_icoPv);
    lv_obj_center(s_icoPv);
    lv_obj_set_y(s_icoPv, (int16_t)(lv_obj_get_y(s_icoPv) + kIcoLabelRunter));
  } else {
    lv_obj_set_style_text_font(s_icoPv, &lv_font_mdi_icons_28, 0);
    setNodeIconScale(s_icoPv, L.grossPvIco);
    lv_obj_update_layout(s_icoPv);
    lv_obj_center(s_icoPv);
  }

  setLinkShown(s_linePv, L.linkPv);
  setLinkShown(s_lineGrid, L.linkGrid);
  setLinkShown(s_lineBat, L.linkBattery);

  int16_t cx = 0, cy = 0;
  // The three connectors' arrowheads sit on their line's midpoint, and the island
  // triangle 25 px above the grid link - computed from the layout so they follow it.
  //
  // An arrowhead belongs to a connection: where there is none, there is none to put it
  // on. All three follow the same rule - the first version guarded only the PV one and
  // left a red arrowhead on the page with no line under it - and whether one is shown is
  // speerPfeilSetzen()'s business in the refresh.
  const FlowLink *speer[3] = {&L.linkPv, &L.linkGrid, &L.linkBattery};
  for (int k = 0; k < 3; k++) {
    if (!speer[k]->visible || s_speer[k].ln == nullptr) {
      continue;
    }
    const FlowPfeil fp = flowLinkPfeil(*speer[k]);
    s_speer[k].p[0].x = fp.armX[0];
    s_speer[k].p[0].y = fp.armY[0];
    s_speer[k].p[1].x = fp.spitzeX;
    s_speer[k].p[1].y = fp.spitzeY;
    s_speer[k].p[2].x = fp.armX[1];
    s_speer[k].p[2].y = fp.armY[1];
    lv_line_set_points(s_speer[k].ln, s_speer[k].p, 3);
  }
  // A link that just went away takes its arrowhead with it here and not a second later:
  // setLinkShown() above has already hidden the line, and an arrowhead over an empty
  // page is the one thing the old glyph version could not do - it kept its place because
  // nothing moved it off the link it belonged to.
  for (int k = 0; k < 3; k++) {
    if (!speer[k]->visible) {
      speerPfeilSetzen(k, false, false);
    }
  }
  flowLinkMidpoint(L.linkGrid, &cx, &cy);
  if (ov != nullptr && ov->labels[OV_ISLAND] != nullptr) {
    placeArrow(ov->labels[OV_ISLAND], cx, (int16_t)(cy - 25));
    if (!L.islandMark) {
      lv_obj_add_flag(ov->labels[OV_ISLAND], LV_OBJ_FLAG_HIDDEN);
    }
  }

  setValueShown(ov != nullptr ? ov->labels[OV_PV_VAL] : nullptr, L.valPv);
  setValueShown(ov != nullptr ? ov->labels[OV_HOUSE_VAL] : nullptr, L.valHouse);
  setValueShown(ov != nullptr ? ov->labels[OV_GRID_VAL] : nullptr, L.valGrid);
  setValueShown(ov != nullptr ? ov->labels[OV_BAT_VAL] : nullptr, L.valBattery);
  // The ring's three sectors and their three arrowheads. The two go together: no ring,
  // no arrowheads - where the whole ring is gone there is nothing to point at - and an
  // arrowhead without its sector would be three points of line standing in the open.
  {
    const FlowArc *keile[3] = {&L.keilOben, &L.keilAkku, &L.keilNetz};
    for (int k = 0; k < 3; k++) {
      if (keile[k]->visible) {
        lv_obj_remove_flag(s_keil[k].ln, LV_OBJ_FLAG_HIDDEN);
      } else {
        lv_obj_add_flag(s_keil[k].ln, LV_OBJ_FLAG_HIDDEN);
      }
      // The arrowhead stays hidden until its sector carries something. It is the
      // sector's own mark, and a lit sector is a thing that appears at run time.
      keilPfeilSetzen(k, false, true);
    }
  }

  // The pills: one per quantity that is drawn, centred as a group.
  for (int i = 0; i < 3; i++) {
    if (s_ovBtn[i] == nullptr) {
      continue;
    }
    if (L.pills & (1u << i)) {
      lv_obj_remove_flag(s_ovBtn[i], LV_OBJ_FLAG_HIDDEN);
      lv_obj_set_pos(s_ovBtn[i], L.pillX[i],
                   (int16_t)(ui().flow.pillY + i * ui().flow.pillDY));
    } else {
      lv_obj_add_flag(s_ovBtn[i], LV_OBJ_FLAG_HIDDEN);
    }
  }

}

// Set one of those buttons: the colour for the state and the word that goes with
// it. The text comes in ready-made rather than as a LangId, because one of the
// states has no word of its own - "nothing from the device yet" is the same dash
// the values above carry, and a dash is not something a translation table should
// have to carry twice.
static void ovSetState(int i, lv_color_t farbe, const char *wort) {
  if (s_ovBtn[i] == nullptr) {
    return;
  }
  setBgColor(s_ovBtn[i], farbe);
  setText(s_pages[PAGE_OVERVIEW].labels[s_ovLabel[i]], "%s", wort);
}

// "Energie": accumulated energies of the selected period as bars, mirroring
// the portal's "Auswahl Messungen" block. The five chip + name rows double as
// the color legend; bars are normalized to the largest value of the period.
static void pageBuildEnergy(AppPage *p) {
  lv_obj_t *root = p->root;

  // Period selector: Tag | Monat | Jahr | Gesamt. Sits just below the page
  // heading (8..28), which took the top row this page used before. Where the four
  // sit and how wide they are is the board's business (UiPeriods), like the bars
  // below them: 12 / 108 / 114 as literals is what left a third of the 800 px
  // board's row empty.
  const UiPeriods &tabs = ui().periods;
  for (int i = 0; i < ENERGY_PERIODS; i++) {
    lv_obj_t *btn = lv_button_create(root);
    // The same shadow story as makeButton(), here on the period tabs.
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_size(btn, tabs.w, tabs.h);
    lv_obj_set_pos(btn, tabs.x + i * (tabs.w + tabs.gap), tabs.y);
    lv_obj_set_style_bg_color(btn, COL_CARD, 0);
    lv_obj_set_style_bg_color(btn, COL_ACCENT, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COL_BORDER, 0);
    lv_obj_add_event_cb(btn, energyPeriodCb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)i);
    lv_obj_t *l = makeLabel(btn, tr(kPeriodId[i]), &lv_font_montserrat_14_uml,
                            COL_MUTED);
    lv_obj_center(l);
    s_ebarBtn[i] = btn;
  }

  // One row per series: label line (name left, value right) above a full-width
  // bar. The name takes the series color, the bar below it the same one - that
  // is the whole legend.
  for (int i = 0; i < ENERGY_ROWS; i++) {
    const int y = ui().bars.row0Y + i * ui().bars.rowH;
    const lv_color_t c = lv_color_hex(kEnergyColor[i]);

    // Label white: the bar underneath already carries the series color, a
    // colored name on top of a colored bar was just noise.
    lv_obj_t *name =
        makeLabel(root, tr(kEnergyId[i]), &lv_font_montserrat_16_uml, uiText());
    lv_obj_set_pos(name, ui().bars.x, y);

    p->labels[i] = makeLabel(root, "--", &lv_font_montserrat_16_uml, uiText());
    lv_obj_set_width(p->labels[i], ui().bars.valW);
    lv_obj_set_style_text_align(p->labels[i], LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(p->labels[i], ui().bars.valX, y);

    lv_obj_t *track = lv_obj_create(root);
    lv_obj_set_size(track, ui().bars.w, ui().bars.h);
    lv_obj_set_pos(track, ui().bars.x, y + ui().bars.labelGap);
    lv_obj_set_style_bg_color(track, COL_CARD, 0);
    lv_obj_set_style_radius(track, 4, 0);
    lv_obj_set_style_border_width(track, 0, 0);
    lv_obj_set_style_pad_all(track, 0, 0);
    lv_obj_set_style_shadow_width(track, 0, 0);

    lv_obj_t *fill = lv_obj_create(track);
    lv_obj_set_size(fill, 0, ui().bars.h);
    lv_obj_set_pos(fill, 0, 0);
    lv_obj_set_style_bg_color(fill, c, 0);
    lv_obj_set_style_radius(fill, 4, 0);
    lv_obj_set_style_border_width(fill, 0, 0);
    lv_obj_set_style_pad_all(fill, 0, 0);
    lv_obj_set_style_shadow_width(fill, 0, 0);
    s_ebarFill[i] = fill;
  }

  p->labelCount = EB_LABEL_COUNT;
  energySelectStyle();
}

// Current-day summary page, mirroring the portal "Übersicht" (Erzeugt /
// Eigenverbrauch / Eingespeist kWh boxes) and "Energiestatistiken" (Autarkie /
// Eigenverbrauch percentage gauges). All energy values are scaled ÷1000 → kWh.
static void pageBuildHeute(AppPage *p) {
  lv_obj_t *root = p->root;

  // Which card goes in which cell, and in what order the page reads, is CONTENT and
  // stays here. How many cards a row holds, how wide a cell is and how tall a row
  // stands is GEOMETRY and comes from the board (src/ui/UiLayout.h).
  //
  // What this replaces is a table of seven x/y/w/h pairs. The arithmetic in
  // uiCardW() reproduces both of this board's row widths exactly - 3 columns with a
  // 5 px gap give 146, 2 columns with a 4 px gap give 222 - and a wider board only
  // has to state how many cards it wants in a row.
  static const LangId kCardCaption[7] = {
      T_D_CARD_PRODUCED, T_D_CARD_SELFUSE, T_D_CARD_FEDIN, T_D_CARD_CONSUMED,
      T_D_CARD_IMPORTED, T_D_CARD_SELF,   T_D_CARD_SELFRATE};
  static const int kCardValIdx[7] = {EN_GEN_VAL, EN_SELF_VAL, EN_FEED_VAL,
                                     EN_VERB_VAL, EN_BEZU_VAL, EN_AUT_VAL,
                                     EN_EVB_VAL};
  static const int kCardCapIdx[7] = {EN_GEN_LBL, EN_SELF_LBL, EN_FEED_LBL,
                                     EN_VERB_LBL, EN_BEZU_LBL, EN_AUT_LBL,
                                     EN_EVB_LBL};

  const UiLayout &u = ui();
  const int karten = (u.cards.n < 7) ? u.cards.n : 7;
  for (int i = 0; i < karten; i++) {
    const int zeile = u.cards.cardRow[i];
    const int spalte = u.cards.cardCol[i];
    if (zeile >= u.cards.rows || spalte >= u.cards.row[zeile].cols) {
      continue;   // der Board nennt eine Zelle, die er nicht hat
    }
    const int w = uiCardW(u, zeile);
    const int x = u.cards.x0 + spalte * (w + u.cards.row[zeile].gap);
    makeStatCard(root, x, u.cards.row[zeile].y, w, u.cards.row[zeile].h,
                 tr(kCardCaption[i]), &p->labels[kCardValIdx[i]],
                 &p->labels[kCardCapIdx[i]]);
  }
  p->labelCount = EN_LABEL_COUNT;
}

// Info and device pages share one row layout: a fixed row name on the left and
// a value column at ROW_VAL_X. Name and value are separate labels, so the
// values start at the same x no matter how long they are. One padded string per
// row did align them, but right-aligned - and a negative battery power would
// have shifted its own unit by one character.
// The value column. From the board, like the row's y and pitch: a wider board puts
// the value further right, or splits into two columns.

// Add one "name / value" row. Only the value label is stored in the page: the
// names never change.
// One row: a name on the left, its value at a fixed x. Name and value are separate
// labels, so the values start at the same x however long they are.
//
// With two columns the row index says which half of the page it is in and how far
// down: row i goes into column i % cols, at index i / cols. A board that wants one
// column gets cols = 1 and the arithmetic is the identity.
static void makeRow(AppPage *p, lv_obj_t *root, int i, const char *name,
                    const char *value) {
  const UiInfoRows &r = ui().rows;
  const int spalte = r.cols > 0 ? (i % r.cols) : 0;
  const int zeile = r.cols > 0 ? (i / r.cols) : i;
  // The second column starts half a page in, and both columns keep the same
  // distances inside them - so a board states the offsets once.
  const int spaltenBreite = r.cols > 1 ? (ui().screenW / r.cols) : ui().screenW;
  const int dx = spalte * spaltenBreite;
  lv_obj_t *n = makeLabel(root, name, &lv_font_montserrat_16_uml, uiText());
  lv_obj_align(n, LV_ALIGN_TOP_LEFT, dx + r.nameX, r.y0 + zeile * r.pitch);
  p->labels[i] = makeLabel(root, value, &lv_font_montserrat_16_uml, uiText());
  lv_obj_align(p->labels[i], LV_ALIGN_TOP_LEFT, dx + r.valX,
               r.y0 + zeile * r.pitch);
}

static void pageBuildInfo(AppPage *p) {
  static const LangId names[INF_LABEL_COUNT] = {
      T_D_IF_NAME,     T_D_IF_SOFTWARE, T_D_IF_HOST,   T_D_IF_PORT,
      T_D_IF_LINK,     T_D_IF_LASTDATA, T_D_IF_UPTIME, T_D_IF_L1,
      T_D_IF_PV,       T_D_IF_CORE,     T_D_IF_HEATSINK, T_D_IF_FREQ,
  };
  static const char *const values[INF_LABEL_COUNT] = {
      "--",     "--",     "--",     "--",     "--",     "-- s",   "-- s",
      "-- kW",  "-- kW",  "-- °C",  "-- °C",  "-- Hz",
  };
  for (int i = 0; i < INF_LABEL_COUNT; i++) {
    makeRow(p, p->root, i, tr(names[i]), values[i]);
  }
  p->labelCount = INF_LABEL_COUNT;
}

// Battery ("Akku") page: SOC / battery power / temperature / next calibration
// / cycles / SOH / battery status - everything battery-specific, moved here from
// the old "Gerät" page. Same row layout as the Info page.
static void pageBuildDevice(AppPage *p) {
  static const LangId names[DEV_LABEL_COUNT] = {
      T_D_BA_SOC,    T_D_BA_POWER, T_D_BA_TEMP, T_D_BA_CALIB,
      T_D_BA_CYCLES, T_D_BA_SOH,   T_D_BA_STATUS,
  };
  static const char *const values[DEV_LABEL_COUNT] = {
      "-- %", "--", "-- °C", "--",
      "--", "-- %", "--",
  };
  for (int i = 0; i < DEV_LABEL_COUNT; i++) {
    makeRow(p, p->root, i, tr(names[i]), values[i]);
  }
  p->labelCount = DEV_LABEL_COUNT;
}

// ---------------------------------------------------------------------------
// Service page: island mode, a "back to provisioning" button and the decoded
// inverter faults.
// ---------------------------------------------------------------------------

// Fault descriptions from rctclient "Faults": the index is the bit number in
// fault[0..3].flt (bit n -> "F<n>"). The 128 texts live in src/i18n, one per
// bit, as T_FAULT_0 + n - so the wording is a table entry like every other text
// on the display, and the German build shows exactly what the list has always
// shown.
//
// Active faults -> "F<n> <description>" lines, capped so the list stays inside
// the text area reserved for it; surplus faults are summarized. Returns the
// total number of active faults (0 = none).
//
// The cap is a *character* budget, not a row count, because the label is
// narrower than the page (280 px next to the web block) and a fault text of
// 40-odd characters therefore wraps onto a second line. kCharsPerLine is
// measured from the 14 px font: 280 px fit about 38 characters. kMaxLines is
// derived from the space the block actually has - 142 to 236 px at 18 px per
// line - so the list can never reach the "SD-Log" heading below it.
static int serviceFaultText(const uint32_t *bits, char *out, size_t n) {
  const size_t kCharsPerLine = (size_t)ui().service.faultChars;
  const size_t kMaxLines = 5;
  const size_t budget = kCharsPerLine * kMaxLines;
  out[0] = '\0';
  size_t used = 0;
  int count = 0;
  int shown = 0;
  for (int bit = 0; bit < 128; bit++) {
    if (bits[bit / 32] & (1u << (bit % 32))) {
      const char *fault = tr((LangId)(T_FAULT_0 + bit));
      count++;
      if (used + 4 + strlen(fault) > budget) {
        continue; // would push the list into the heading below
      }
      int w = snprintf(out + used, n - used, tr(T_D_FAULT_LINE), bit, fault);
      if (w <= 0 || (size_t)w >= n - used) {
        break;
      }
      used += (size_t)w;
      shown++;
    }
  }
  if (count > shown) {
    if (used > 0) {
      used--; // drop the trailing newline ...
    }
    snprintf(out + used, n - used, tr(T_D_MORE_FAULTS), count - shown);
  }
  return count;
}

// "WLAN-Setup starten": re-open the provisioning access point.
static void serviceSetupCb(lv_event_t *e) {
  (void)e;
  restartProvisioning();
}

// Tap on the web code: draw a new one and show it right away. The 1 s refresh
// would get there a refresh later, and whoever taps and then reads the display
// would still see the old code - the new one only appears after the next tick,
// which is exactly the moment the code is wanted. Only useful in normal
// operation (without a web server there is no code and nothing to guard), so the
// tap does nothing visible then - the page shows "--" in that state.
static void webCodeNewCb(lv_event_t *e) {
  lv_obj_t *chip = (lv_obj_t *)lv_event_get_target(e);
  if (!webRunning()) {
    return;
  }
  setText(chip, tr(T_D_CODE), webNewCode());
}

// Tap on the output's function: the next one in the list. Stored immediately,
// because a function that silently came back after the next power cut would be
// the more surprising behaviour.
static void relayModeCb(lv_event_t *e) {
  (void)e;
  relayCycleMode();
}

// Forward declaration: the callbacks above sit next to the widgets they belong
// to, the update function further down where it can be read on its own.
static void serviceRelayState();

// The test button, so the layout below can move it with the line above it.
static lv_obj_t *s_testBtn = nullptr;

// Air between the function row and the state line, and between that line and the
// test button under it.
#define RELAY_ROW_GAP 11
#define RELAY_BTN_GAP 21

// Put the state line and the test button under the function row, whatever height
// that row has at the moment. At 160 px wide the row needs two lines for
// "Inselbetrieb > 5000 W" and for "Island mode > 5000 W" and one line for
// everything else, so a fixed pair of positions either overlaps the longer ones
// or leaves a hole under the shorter ones - and the hole is what a page looks
// like when something is sitting 30 px too low without anything being wrong with
// it. Called after the row's text is set, so the height is the current one.
static void serviceRelayLayout() {
  AppPage &sv = s_pages[PAGE_SERVICE];
  lv_obj_t *row = sv.labels[SV_RELAY];
  lv_obj_t *st = sv.labels[SV_RELAY_ST];
  if (row == nullptr || st == nullptr) {
    return;
  }
  lv_obj_update_layout(row); // the new text has to be measured before it is used
  const int ySt = (int)lv_obj_get_y(row) + (int)lv_obj_get_height(row) +
                  RELAY_ROW_GAP;
  lv_obj_set_y(st, ySt);
  if (s_testBtn != nullptr) {
    lv_obj_set_y(s_testBtn, ySt + RELAY_BTN_GAP);
  }
}

// "Test 5 s an / 5 s aus": the check that this really is the right pin and the
// right polarity, without a browser and without data from the inverter. Pressed
// again while it runs, it does nothing.
static void relayTestCb(lv_event_t *e) {
  (void)e;
  if (relayStartTest()) {
    // Show "Test: AN" in the same tap, not on the next refresh - the whole point
    // of the button is to watch it switch every 5 s.
    serviceRelayState();
  }
}

// Function name plus the threshold it compares against, for the one row that
// shows both. The threshold only means something for the two modes that have
// one; the other two show their name alone.
static void relayModeText(char *out, size_t n) {
  const RelayMode m = relayMode();
  if (m == RelayMode::GridDraw || m == RelayMode::PvSurplus) {
    snprintf(out, n, tr(T_D_OUT_THRESHOLD), relayModeName(m),
             relayThreshold());
  } else {
    snprintf(out, n, "%s", relayModeName(m));
  }
}

// What the output is doing right now, next to what it follows. Separate from the
// 1 s page refresh because the state it shows changes on its own schedule: the
// 5 s test flips every 5 s, and a line that lags a refresh behind a relay that
// has already switched says the opposite of what is happening. relayUpdate()
// calls guiRelayStateChanged() the moment it switches, so the panel is up to date
// within the same pass; the 1 s refresh still runs, for the measured value.
static void serviceRelayState() {
  AppPage &sv = s_pages[PAGE_SERVICE];
  lv_obj_t *st = sv.labels[SV_RELAY_ST];
  if (st == nullptr) {
    return;
  }
  const RelayMode m = relayMode();
  // A board with no output for this says so, instead of showing a state that
  // never changes. The block around it - mode, threshold, test button - stays:
  // the settings are still there, and the pin may yet be found.
  if (!BOARD_RELAY_PRESENT) {
    setText(st, "%s", tr(T_D_OUT_NO_OUTPUT));
    setTextColor(st, COL_MUTED);
    return;
  }
  // "AN" / "AUS" on both rows below: test and function always use the same
  // word for the same state.
  const char *on = tr(T_D_OUT_ON);
  const char *off = tr(T_D_OUT_OFF);
  if (relayTestRunning()) {
    // While the test runs, what it is doing is the point: "AN" and "AUS" every
    // 5 s, not the mode it is temporarily overriding.
    setText(st, tr(T_D_OUT_TEST), relayIsOn() ? on : off);
    setTextColor(st, relayIsOn() ? uiOk() : COL_MUTED);
    return;
  }
  // Only the two threshold modes show a number, and only they can say how old
  // that number is. The threshold for "old" is the same one the badge uses, so
  // "wartet" above and "(letzte Messung)" here always mean the same moment.
  const bool stale = dataAgeMs(millis(), deviceState().lastUpdateMs) > kDataStaleMs;
  if (m == RelayMode::Off) {
    setText(st, "%s", tr(T_D_OUT_NOTHING));
  } else if (m == RelayMode::GridDraw || m == RelayMode::PvSurplus) {
    setText(st, tr(stale ? T_D_OUT_NOW_STALE : T_D_OUT_NOW), relayIsOn() ? on : off,
            (int)lroundf(relayTriggerValue()));
  } else {
    setText(st, tr(T_D_OUT_MODE), relayIsOn() ? on : off, relayModeName(m));
  }
  // Stale and therefore no news: dimmed, whatever the contact is doing. The
  // rule may well be acting on this number for several more minutes
  // (DATA_MAX_AGE_MS in Relay.cpp), so saying so is not decoration.
  setTextColor(st, stale ? COL_MUTED : (relayIsOn() ? uiOk() : COL_MUTED));
}

void guiRelayStateChanged() {
  // relayUpdate() only ever switches on its own 1 Hz pass, so this is called
  // from the loop task just after it did - the same task and the same LVGL
  // context the refresh timer uses. Nothing here may block.
  serviceRelayState();
}

// ---------------------------------------------------------------------------
// Screenshot
//
// The whole point is to be able to see the panel without someone having to
// describe it, so the capture happens through LVGL's own snapshot API rather
// than by reading the panel's framebuffer: the driver keeps that pointer to
// itself, and LVGL's version is a defined interface.
//
// Buffer: 480 x 480 RGB565 = 460 800 B, so it has to be in PSRAM. Held for the
// duration of the card write, which is seconds - far too long to sit on the
// 8 kB GUI stack and much longer than a transient allocation should live. It is
// therefore a single static buffer that the free() below hands out, and the
// service page ignores further requests while a shot is in flight (see
// sdScreenshot(), which refuses a second one rather than reading a buffer the
// worker has already finished with).
// ---------------------------------------------------------------------------
static uint16_t *s_shotBuf = nullptr;

// The one buffer both readers of a rendered screen share: the screenshot that goes
// to the card, and the diagnostic that hands out single pixels over HTTP. Not a
// local array and not malloc: this outlives the call by seconds and has to be
// 460 kB, which is PSRAM territory.
static uint16_t *shotBuffer(size_t need) {
  if (!s_shotBuf) {
    s_shotBuf = (uint16_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
    if (s_shotBuf == nullptr) {
      s_shotBuf = (uint16_t *)heap_caps_malloc(need, MALLOC_CAP_8BIT);
    }
    if (s_shotBuf == nullptr) {
      Serial.printf("Screenshot: %lu B nicht freier\n", (unsigned long)need);
      return nullptr;
    }
  }
  return s_shotBuf;
}

// Delay between pressing the button and the capture. The button lives on the
// Service page, so an immediate shot could only ever photograph the Service
// page - the delay is what makes the button useful at all: press it, switch to
// the page that misbehaves, and the picture is taken there. The deadline lives
// outside the callback so it survives the page switch.
#define SHOT_DELAY_MS 5000
static uint32_t s_shotDueMs = 0; // capture armed, due at this tick; 0 = none

// Was the web interface running on the previous tick? Used to clear the code
// when it stops (provisioning took the radio) without blinking the two fields
// on every tick where the answer is unchanged.
static bool s_webWasUp = false;

// The actual capture, run SHOT_DELAY_MS after the button was pressed.
static void takeShotNow() {
  // Resolution from the display, not the literal 480: the panel is 480x480
  // today, and a hardcoded size here would quietly truncate a future panel
  // instead of failing. lv_display_t is opaque in LVGL 9, hence the accessors.
  lv_display_t *disp = dispGetHandle();
  if (disp == nullptr) {
    return;
  }
  const int w = (int)lv_display_get_horizontal_resolution(disp);
  const int h = (int)lv_display_get_vertical_resolution(disp);
  const size_t need = (size_t)w * (size_t)h * sizeof(uint16_t);
  if (!shotBuffer(need)) {
    lv_label_set_text(s_pages[PAGE_SERVICE].labels[SV_SHOT],
                      tr(T_D_SHOT_NOMEM));
    return;
  }

  // RGB565 is what LVGL renders into here, so the conversion on the card side
  // is a pure format change. Applying the panel's colour correction here as
  // well is what makes the file match the physical panel rather than the
  // uncorrected values LVGL holds.
  //
  // Not lv_snapshot_take_to_buf(): that deprecated wrapper takes an
  // lv_image_dsc_t* to write the result descriptor into, and on success it
  // does so unconditionally - so passing NULL, which is right here because
  // there is no descriptor to hand out and the pixels go straight to the card,
  // made it memcpy to address zero. lv_draw_buf_init() + the current API does
  // the same work on the same buffer without that trap.
  lv_draw_buf_t shot;
  if (lv_draw_buf_init(&shot, (uint32_t)w, (uint32_t)h, LV_COLOR_FORMAT_RGB565,
                       0, s_shotBuf, (uint32_t)need) != LV_RESULT_OK) {
    Serial.printf("Screenshot: draw_buf %dx%d, %lu B abgelehnt\n", w, h,
                  (unsigned long)need);
    lv_label_set_text(s_pages[PAGE_SERVICE].labels[SV_SHOT],
                      tr(T_D_SHOT_FAILED));
    return;
  }
  lv_result_t rc =
      lv_snapshot_take_to_draw_buf(lv_screen_active(), LV_COLOR_FORMAT_RGB565, &shot);
  if (rc != LV_RESULT_OK) {
    // The snapshot reshapes the buffer to the screen size plus twice the
    // screen's extra draw size (shadow, outline); every shadow in this UI is
    // explicitly 0, so the two match - this line is what tells them apart if
    // one ever appears.
    Serial.printf("Screenshot: Snapshot fehlgeschlagen (%d), Bildschirm %dx%d, "
                  "Puffer %dx%d\n",
                  (int)rc, (int)lv_obj_get_width(lv_screen_active()),
                  (int)lv_obj_get_height(lv_screen_active()), w, h);
    lv_label_set_text(s_pages[PAGE_SERVICE].labels[SV_SHOT],
                      tr(T_D_SHOT_FAILED));
    return;
  }
  const size_t px = (size_t)w * (size_t)h;
  for (size_t i = 0; i < px; i++) {
    s_shotBuf[i] = dispCorrectPixel(s_shotBuf[i]);
  }

  Serial.printf("Screenshot: %dx%d, %lu B an den SD-Worker\n", w, h,
                (unsigned long)(px * sizeof(uint16_t)));
  sdScreenshot(s_shotBuf, w, h);
  lv_label_set_text(s_pages[PAGE_SERVICE].labels[SV_SHOT],
                    tr(T_D_SHOT_WRITING));
}

static void shotTimerCb(lv_timer_t *t) {
  (void)t;
  s_shotDueMs = 0;
  takeShotNow();
}

static void shotCb(lv_event_t *e) {
  (void)e;
  AppPage &sp = s_pages[PAGE_SERVICE];
  if (s_shotDueMs != 0 || s_shotBuf != nullptr) {
    // A countdown is running, or the card worker still has the buffer from the
    // previous shot. A second capture would hand it memory it is finished with.
    setText(sp.labels[SV_SHOT], "%s", tr(T_D_SHOT_BUSY));
    return;
  }
  if (!sdMounted()) {
    setText(sp.labels[SV_SHOT], "%s", tr(T_D_SHOT_NOCARD));
    return;
  }
  s_shotDueMs = millis() + SHOT_DELAY_MS;
  setText(sp.labels[SV_SHOT], tr(T_D_SHOT_COUNT), SHOT_DELAY_MS / 1000);
  // One-shot: LVGL itself deletes the timer once its repeat count reaches 0, so
  // there is no handle to keep and nothing to free here.
  lv_timer_t *timer = lv_timer_create(shotTimerCb, SHOT_DELAY_MS, nullptr);
  lv_timer_set_repeat_count(timer, 1);
}

// The screen as LVGL renders it, in our own buffer and in the format the flush
// callback sends: what goes on the bus, before the panel has had anything to do
// with it. nullptr on failure.
//
// The screenshot renders the same picture and then writes it to the card, which
// is why this one exists separately: the 7-inch board has no usable card, and a
// photo of a panel cannot answer this question - it shows what comes out of the
// glass, with the camera's own white balance in between.
const uint16_t *guiShotRam(int *w, int *h) {
  lv_display_t *disp = dispGetHandle();
  if (disp == nullptr) {
    return nullptr;
  }
  *w = (int)lv_display_get_horizontal_resolution(disp);
  *h = (int)lv_display_get_vertical_resolution(disp);
  const size_t need = (size_t)*w * (size_t)*h * sizeof(uint16_t);
  if (shotBuffer(need) == nullptr) {
    return nullptr;
  }
  lv_draw_buf_t shot;
  if (lv_draw_buf_init(&shot, (uint32_t)*w, (uint32_t)*h, LV_COLOR_FORMAT_RGB565,
                       0, s_shotBuf, (uint32_t)need) != LV_RESULT_OK) {
    Serial.printf("Screenshot: draw_buf %dx%d, %lu B abgelehnt\n", *w, *h,
                  (unsigned long)need);
    return nullptr;
  }
  if (lv_snapshot_take_to_draw_buf(lv_screen_active(), LV_COLOR_FORMAT_RGB565,
                                   &shot) != LV_RESULT_OK) {
    Serial.printf("Screenshot: Snapshot fehlgeschlagen\n");
    return nullptr;
  }
  return s_shotBuf;
}

bool guiShotRunning() {
  // Both states count: while the countdown ticks, and afterwards while the card
  // worker still holds the image buffer of a running capture.
  return s_shotDueMs != 0 || s_shotBuf != nullptr;
}

bool guiRequestShot() {
  // The same two checks the panel's own button does - one capture at a time, and
  // no capture without a card - but without the countdown, because the caller is
  // the web interface: the browser is already showing the page that is to be
  // photographed, which is the whole reason the panel waits 5 s.
  AppPage &sp = s_pages[PAGE_SERVICE];
  if (guiShotRunning()) {
    return false;
  }
  if (!sdMounted()) {
    if (sp.labels[SV_SHOT] != nullptr) {
      setText(sp.labels[SV_SHOT], "%s", tr(T_D_SHOT_NOCARD));
    }
    return false;
  }
  takeShotNow();
  return true;
}

// The row on the Service page. A label with a background and a click flag, like
// the code row above it - not a button, because a button would bring its own
// states and the row is the same thing the other two are.
static lv_obj_t *s_themeBtn = nullptr;

// Change the theme and go over what exists. One pass over the object tree, once,
// on a tap - and not a rebuild: the pages carry state (the ring, the selected
// period, the code, the values that only change when the device answers), and a
// rebuild would throw all of that away to change two colours.
static void themeWechseln() {
  s_hell = !s_hell;
  themeSpeichern();
  // What the walk compares against is what is on screen now, which after the
  // flag has flipped is the theme we are leaving.
  if (s_hell) {
    s_altBg = COL_BG_DUNKEL;   s_neuBg = COL_BG_HELL;
    s_altText = COL_TEXT_DUNKEL; s_neuText = COL_TEXT_HELL;
  } else {
    s_altBg = COL_BG_HELL;     s_neuBg = COL_BG_DUNKEL;
    s_altText = COL_TEXT_HELL;   s_neuText = COL_TEXT_DUNKEL;
  }
  s_altOk = uiOk();
  s_neuOk = s_altOk; // one value in both modes today; see uiOk()
  themeDurchlaufen(lv_screen_active(), true);
  // The chart is a picture, and the theme walk cannot see inside it: its card
  // and the page colour behind its rounded corners are baked into the pixels.
  // Rebuild it once, as the walk repaints the labels around it.
  renderChartImage();
  if (s_themeBtn != nullptr) {
    lv_label_set_text(s_themeBtn,
                      tr(s_hell ? T_D_BTN_THEME_DARK : T_D_BTN_THEME_LIGHT));
  }
  lv_obj_invalidate(lv_screen_active());
}

static void themeCb(lv_event_t *e) {
  (void)e;
  themeWechseln();
}

// The web interface's settings page, which stores the choice. Same two calls as
// the button, in the same order - so there is no second code path that could
// forget to store it or to walk the tree.
void guiSetTheme(bool hell) {
  if (hell == s_hell) {
    return; // already there; do not walk the tree for nothing
  }
  themeWechseln();
}

bool guiThemeHell() { return s_hell; }

static void pageBuildService(AppPage *p) {
  lv_obj_t *root = p->root;
  // The two columns, from the board's profile: the 480 puts them at 20 and 300 and
  // fills its width, the 800 puts the right one at the right margin. Every position
  // on this page used to be a literal, which is why the wider board ran out of room
  // on the left and left a third of the screen empty on the right.
  const UiService &sv = ui().service;

  // x = -1 means the left column. A default argument cannot name sv: a lambda's
  // parameter list is outside what it captures.
  auto sectionHead = [&](const char *text, lv_coord_t y, lv_coord_t x = -1) {
    // Same size as the page heading: on this page the section titles carry the
    // information ("was steht hier"), the values are the small print. The
    // column is a parameter because the right one is used as well - see the web
    // block further down.
    lv_obj_t *h = makeLabel(root, text, &lv_font_montserrat_16_uml, COL_MUTED);
    lv_obj_set_pos(h, x < 0 ? sv.x0 : x, y);
    return h;
  };

  // --- Back to the provisioning portal: compact button, top right ---
  lv_obj_t *btn = lv_button_create(root);
  lv_obj_set_pos(btn, sv.col2X, 8);
  lv_obj_set_size(btn, sv.col2W, 34);
  lv_obj_set_style_bg_color(btn, COL_ACCENT, 0);
  lv_obj_set_style_bg_color(btn, lv_color_darken(COL_ACCENT, 40),
                            LV_STATE_PRESSED);
  lv_obj_set_style_radius(btn, 8, 0);
  lv_obj_set_style_border_width(btn, 0, 0);
  lv_obj_set_style_shadow_width(btn, 0, 0);
  lv_obj_set_style_pad_hor(btn, 8, 0);
  lv_obj_add_event_cb(btn, serviceSetupCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *bl = lv_label_create(btn);
  // Symbol plus text: the symbol is a glyph, not a word, so it cannot be part
  // of the table entry and is prefixed here. LVGL copies the text into the
  // label, so the buffer may be local.
  char blBuf[48];
  snprintf(blBuf, sizeof(blBuf), LV_SYMBOL_WIFI "%s", tr(T_D_BTN_SETUP));
  lv_label_set_text(bl, blBuf);
  lv_obj_set_style_text_font(bl, &lv_font_montserrat_16_uml, 0);
  lv_obj_set_style_text_color(bl, FLOW_WHITE, 0);
  lv_obj_center(bl);

  // --- Version (released firmware) + island mode ---
  {
    char ver[80];
#ifdef RCT_BUILD_SHA
    if (strcmp(RCT_BUILD_SHA, "release") == 0) {
      snprintf(ver, sizeof(ver), "%s %s", tr(T_D_IF_SOFTWARE), RCT_FW_VERSION_FULL);
    } else {
      snprintf(ver, sizeof(ver), "%s %s+%s", tr(T_D_IF_SOFTWARE), RCT_FW_VERSION, RCT_BUILD_SHA);
    }
#else
    snprintf(ver, sizeof(ver), "%s %s", tr(T_D_IF_SOFTWARE), RCT_FW_VERSION_FULL);
#endif
    sectionHead(ver, 36);
  }
  // Island mode (prim_sm.island_flag), compact into one line: "Island: yes/no/--".
  p->labels[SV_ISLAND] =
      makeLabel(root, "--", &lv_font_montserrat_16_uml, uiText());
  lv_obj_set_pos(p->labels[SV_ISLAND], sv.x0, 58);
  lv_obj_set_width(p->labels[SV_ISLAND], sv.col1W);
  // The panel's own address on the second line: it is the one thing needed to
  // open the web interface, and the top left is where the eye starts. Without a
  // network it says so - a bare dash looks like an idle reading.
  p->labels[SV_WEB] =
      makeLabel(root, "-", &lv_font_montserrat_16_uml, uiText());
  lv_obj_set_pos(p->labels[SV_WEB], sv.x0, 88);
  lv_obj_set_width(p->labels[SV_WEB], sv.webW);

  // --- SD history log (status only; the writer lives in storage/sdlog.cpp) ---
  // Above the faults, not below them: SD-Log is a single line, the fault list
  // runs over five, and next to each other they read as one field with two
  // headings. This order also puts the two things most often looked at ("is the
  // card working", "is something wrong") above the detail.
  (void)sectionHead(tr(T_D_SV_HEAD_SD), 116);
  p->labels[SV_SD] =
      makeLabel(root, sdStatusText(), &lv_font_montserrat_16_uml, uiText());
  lv_obj_set_pos(p->labels[SV_SD], sv.x0, 138);
  lv_obj_set_width(p->labels[SV_SD], sv.col1W);

  // --- Faults (decoded, multi-line; several can be active at once) ---
  sectionHead(tr(T_D_SV_HEAD_FAULTS), 184);
  p->labels[SV_FLT_LIST] =
      makeLabel(root, "--", &lv_font_montserrat_14_uml, uiText());
  lv_obj_set_pos(p->labels[SV_FLT_LIST], sv.x0, 208);
  // faultW, and the character cap follows it (serviceFaultText).
  lv_obj_set_width(p->labels[SV_FLT_LIST], sv.faultW);
  p->labelCount = SV_LABEL_COUNT;

  // --- Screenshot to the card ---
  // On demand and nowhere automatic: the point is to see what the panel shows
  // when something is wrong, which means a person has to press it while the
  // wrong thing is on screen. Automatic shots would be the wrong direction -
  // they would only ever photograph the states we already understand.
  //
  // Stacked under the setup button and in the same colour as it: the two are
  // the only actions on this page, and they read as one group of controls
  // instead of a button that hides among the read-outs. The capture itself runs
  // SHOT_DELAY_MS later so the target page can be selected after pressing.
  lv_obj_t *shot = lv_button_create(root);
  lv_obj_set_pos(shot, sv.col2X, 48);
  lv_obj_set_size(shot, sv.col2W, 34);
  lv_obj_set_style_bg_color(shot, COL_ACCENT, 0);
  lv_obj_set_style_bg_color(shot, lv_color_darken(COL_ACCENT, 40),
                            LV_STATE_PRESSED);
  lv_obj_set_style_radius(shot, ROW_RADIUS, 0);
  lv_obj_set_style_border_width(shot, 0, 0);
  lv_obj_set_style_shadow_width(shot, 0, 0);
  lv_obj_set_style_pad_hor(shot, 8, 0);
  lv_obj_add_event_cb(shot, shotCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *sl = lv_label_create(shot);
  // LVGL 9's symbol set has no camera; IMAGE reads closer to "capture" here
  // than SAVE, which suggests the file rather than taking it.
  char slBuf[48];
  snprintf(slBuf, sizeof(slBuf), LV_SYMBOL_IMAGE "%s", tr(T_D_BTN_SHOT));
  lv_label_set_text(sl, slBuf);
  lv_obj_set_style_text_font(sl, &lv_font_montserrat_16_uml, 0);
  lv_obj_set_style_text_color(sl, FLOW_WHITE, 0);
  lv_obj_center(sl);
  // State ("Aufnahme in 3 s ...", "wird geschrieben", "auf /shot gespeichert")
  // directly under its own button, left-aligned with it. The user is on another
  // page by the time the countdown ends, so this is read after coming back.
  p->labels[SV_SHOT] =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  lv_obj_set_pos(p->labels[SV_SHOT], 300, 86);
  lv_obj_set_width(p->labels[SV_SHOT], sv.col2W);

  // --- Web interface: the code that guards its write actions ---
  // In the right column, under the two buttons. The address itself sits at the
  // top left with the battery status (that is where it is looked for); what is
  // left of this block is the code, and the code belongs next to the thing it
  // unlocks. It is not on the Info page either - that one is full at 14 rows,
  // and this is maintenance information in any case.
  //
  // The code is a value, not a setting, so it is shown as text and tappable:
  // pressing it draws a new one, which is the answer to "someone read it over
  // my shoulder" (the code changes per boot anyway, so this is a convenience
  // rather than a security measure - what it really protects is a network
  // neighbour who guessed the address).
  //
  // Drawn as a button-like row: filled in the bar colour, in the accent colour
  // while pressed. The obvious earlier attempt - a light chip on this dark
  // page - had to be undone: light text on a near-white field is white on
  // white, so the code was there and could not be read. The pressed colour is
  // there for the same reason: a tap that changes nothing visible reads as a
  // field that does not work.
  (void)sectionHead(tr(T_D_SV_HEAD_WEB), 118, sv.col2X);
  // White, not uiText(). This row has a background of its own, and that
  // background is COL_BAR in both themes - it does not follow the theme, so
  // neither may its text. uiText() put the theme's text colour here, and the
  // theme walk swaps exactly that colour by value: tapping the theme button
  // repainted the code dark on the dark row, and it was unreadable in the light
  // theme only, which is why it looked right until somebody did. The three
  // buttons in this column - code, output, theme - are the same kind of object
  // and now say so in the same way.
  p->labels[SV_CODE] = makeLabel(root, tr(T_D_CODE_EMPTY),
                                 &lv_font_montserrat_14_uml, FLOW_WHITE);
  lv_obj_set_pos(p->labels[SV_CODE], sv.col2X, 140);
  lv_obj_set_width(p->labels[SV_CODE], sv.col2W);
  lv_obj_set_style_text_align(p->labels[SV_CODE], LV_TEXT_ALIGN_CENTER, 0);
  // Vertical padding instead of a fixed height: the box grows with the text and
  // is 26 px tall either way.
  lv_obj_set_style_pad_ver(p->labels[SV_CODE], 4, 0);
  lv_obj_set_style_bg_color(p->labels[SV_CODE], COL_BAR, 0);
  lv_obj_set_style_bg_opa(p->labels[SV_CODE], LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(p->labels[SV_CODE], COL_ACCENT, LV_STATE_PRESSED);
  lv_obj_set_style_radius(p->labels[SV_CODE], ROW_RADIUS, 0);
  lv_obj_add_flag(p->labels[SV_CODE], LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(p->labels[SV_CODE], webCodeNewCb, LV_EVENT_CLICKED,
                      nullptr);
  lv_obj_t *hint = makeLabel(root, tr(T_D_CODE_HINT),
                             &lv_font_montserrat_14_uml, COL_MUTED);
  lv_obj_set_pos(hint, sv.col2X, 172);

  // --- Switched output ("Ausgang") ---
  // The function it follows is a setting, but the setting that is changed most
  // often is "which of these do I actually want" - so it is a tap here rather
  // than a form in the web interface. Both are available; the tap is the quick
  // one, the web page is where the threshold in watts is entered.
  //
  // The whole block sits in the right column under the code, so the page reads
  // as two columns that each begin with their heading instead of one full-width
  // row that runs down into the navigation bar. Function and threshold share one
  // tappable row for the same reason they sit side by side on the web page:
  // the threshold belongs to the function.
  (void)sectionHead(tr(T_D_SV_HEAD_OUTPUT), 198, sv.col2X);
  // "Aus" is only what the row shows before the first pass reads the stored
  // function; after that it names the function itself. White text for the same
  // reason as the code row above: the row has COL_BAR as its own surface, which
  // is dark in both themes.
  p->labels[SV_RELAY] = makeLabel(root, relayModeName(RelayMode::Off),
                                   &lv_font_montserrat_14_uml, FLOW_WHITE);
  lv_obj_set_pos(p->labels[SV_RELAY], sv.col2X, 220);
  lv_obj_set_width(p->labels[SV_RELAY], sv.col2W);
  lv_obj_set_style_text_align(p->labels[SV_RELAY], LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_ver(p->labels[SV_RELAY], 4, 0);
  lv_obj_set_style_bg_color(p->labels[SV_RELAY], COL_BAR, 0);
  lv_obj_set_style_bg_opa(p->labels[SV_RELAY], LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(p->labels[SV_RELAY], COL_ACCENT, LV_STATE_PRESSED);
  lv_obj_set_style_radius(p->labels[SV_RELAY], ROW_RADIUS, 0);
  lv_obj_add_flag(p->labels[SV_RELAY], LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(p->labels[SV_RELAY], relayModeCb, LV_EVENT_CLICKED,
                      nullptr);
  // What the output is doing, and the value it compares against its threshold -
  // without that number a threshold in watts is a number nobody can set sensibly.
  p->labels[SV_RELAY_ST] =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  lv_obj_set_pos(p->labels[SV_RELAY_ST], sv.col2X, 257);
  lv_obj_set_width(p->labels[SV_RELAY_ST], sv.col2W);

  // Test button, on its own line under the state it overrules. 5 s on, 5 s off,
  // twice: long enough to hear or see, short enough not to leave a load running
  // if nobody is watching. It ignores the rule, which is the point - the rule
  // needs data from the inverter, the test must work without it.
  //
  // 26 px tall. Its position is not fixed here: serviceRelayLayout() puts it
  // under the state line, whose place depends on the height of the function row
  // above it. It ends at 304 with the usual one-line name, and the content area
  // reaches 364 - so the theme row below it keeps its air, and a two-line name
  // still ends 4 px above it.
  s_testBtn = lv_button_create(root);
  lv_obj_t *test = s_testBtn;
  lv_obj_set_pos(test, sv.col2X, 278);
  lv_obj_set_size(test, sv.col2W, 26);
  lv_obj_set_style_bg_color(test, COL_BAR, 0);
  lv_obj_set_style_bg_color(test, COL_ACCENT, LV_STATE_PRESSED);
  lv_obj_set_style_radius(test, ROW_RADIUS, 0);
  lv_obj_set_style_border_width(test, 0, 0);
  lv_obj_set_style_shadow_width(test, 0, 0);
  lv_obj_set_style_pad_hor(test, 8, 0);
  lv_obj_add_event_cb(test, relayTestCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *tl = lv_label_create(test);
  lv_label_set_text(tl, tr(T_D_BTN_TEST));
  lv_obj_set_style_text_font(tl, &lv_font_montserrat_14_uml, 0);
  lv_obj_set_style_text_color(tl, FLOW_WHITE, 0);
  lv_obj_center(tl);

  // --- Background: dark or light ---
  // Under the output block, at the right, because it is the one setting on this
  // page that belongs to the panel itself and not to the device: everything
  // above it is either read from the inverter or stored as a setting of the
  // output. It says the theme it switches TO, like the code row above says what
  // tapping it gets you ("ein neuer Code"), so the wording is the action.
  //
  // Its own text stays white in both themes - the row has a background, and the
  // theme walk leaves everything with a background alone on purpose.
  s_themeBtn =
      makeLabel(root, tr(s_hell ? T_D_BTN_THEME_DARK : T_D_BTN_THEME_LIGHT),
                &lv_font_montserrat_14_uml, FLOW_WHITE);
  lv_obj_set_pos(s_themeBtn, sv.col2X, 326);
  lv_obj_set_width(s_themeBtn, sv.col2W);
  lv_obj_set_style_text_align(s_themeBtn, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_pad_ver(s_themeBtn, 4, 0);
  lv_obj_set_style_bg_color(s_themeBtn, COL_BAR, 0);
  lv_obj_set_style_bg_opa(s_themeBtn, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(s_themeBtn, COL_ACCENT, LV_STATE_PRESSED);
  lv_obj_set_style_radius(s_themeBtn, ROW_RADIUS, 0);
  lv_obj_add_flag(s_themeBtn, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_themeBtn, themeCb, LV_EVENT_CLICKED, nullptr);

  // Once here so the first frame is already right, and then on every 1 s tick
  // that rewrites the function row (see serviceRelayLayout).
  serviceRelayLayout();
}

// Format one scale marker value: "0" or kW with comma decimal ("2,5",
// "-0,5"). The kW unit comes from the legend, so the numbers stay short.
static void setScaleVal(lv_obj_t *l, float v) {
  if (v == 0.0f) {
    lv_label_set_text(l, "0");
    return;
  }
  char b[16];
  fmtNumComma(b, sizeof(b), "%.1f", (double)(v / 1000.0f));
  lv_label_set_text(l, b);
}

// Move the min / 0 / max markers to the power-axis positions of loW / 0 / hiW
// over the left end of the plot area. When loW == 0 the min marker coincides
// with the zero one and stays hidden. The SOC series needs no markers: its fixed
// 0..100 axis spans the full chart height by construction.
static void applyScaleMarkers(float loW, float hiW) {
  if (s_scaleMax == nullptr) return;
  const int plotTop = ui().chart.y + ui().chart.pad;
  const int plotBot = ui().chart.y + ui().chart.h - ui().chart.pad;
  const int plotH = plotBot - plotTop;
  const float span = hiW - loW;
  auto yOf = [plotBot, plotH, span, loW](float w) -> int {
    return plotBot - (int)lroundf((w - loW) / span * (float)plotH);
  };
  const int yMax = yOf(hiW), yZero = yOf(0.0f), yMin = yOf(loW);
  // Inside the card, two pixels left of the plot area's edge: the digits cover
  // the first few pixels of every series, so the gap they cut out of the lines
  // sits as far left as it goes without clipping at the card border.
  const int labelX = ui().chart.x + ui().chart.pad - 2;
  // 14 px font, ~18 px line box plus 2 px padding per side. Both outer labels
  // ride above their line: the top one would be clipped by the card edge, the
  // bottom one by the plot edge, and a label hanging over a grid line reads
  // better than one centred on it.
  auto place = [&](lv_obj_t *l, int yv, float v, int dy) {
    setScaleVal(l, v);
    lv_obj_set_pos(l, labelX, yv - 9 + dy);
  };
  // -1, not -2: at -2 the top label stands one pixel too high, which is what
  // the eye reads as a label that does not belong to its line. Both outer
  // labels ride above their line on purpose (see above), so this corrects the
  // amount, not the decision.
  place(s_scaleMax, yMax, hiW, -1);
  place(s_scaleZero, yZero, 0.0f, 0);
  if (loW < 0.0f) {
    place(s_scaleMin, yMin, loW, -5);
  } else {
    lv_obj_add_flag(s_scaleMin, LV_OBJ_FLAG_HIDDEN);
  }
}

// --- Drawing the chart into its own image -----------------------------------
//
// The geometry is LVGL's chart widget's, so the picture keeps the card, grid
// and point positions it had before: the plot area is the card inside its 1 px
// border and the 10 px padding, and point i sits at the same x the widget
// computed. Series then blend a two-pixel stroke into the buffer; a value of
// LV_CHART_POINT_NONE-like gap is a break in the stroke.

static inline int chartPad() { return ui().chart.pad + 1; } // padding + border

static float chartYOf(int series, float value) {
  const int pad = chartPad();
  const float h = (float)(s_chartH - 2 * pad);
  if (series == HIST_SERIES - 1) {
    return (float)pad + h - (value / 100.0f) * h;
  }
  const float span = (float)(s_chartHiW - s_chartLoW);
  if (span <= 0.0f) {
    return (float)pad + h;
  }
  return (float)pad + h - ((value - (float)s_chartLoW) * h) / span;
}

// Blend one pixel of the antialiased stroke into the image. Same rounding as
// warp-panel's chart, which is the same picture this page drew before.
static void blendChartPixel(int x, int y, uint16_t color, float coverage) {
  if (x < 0 || x >= s_chartW || y < 0 || y >= s_chartH) {
    return;
  }
  uint16_t &dst = s_chartPixels[y * s_chartW + x];
  if (coverage >= 0.999f) {
    dst = color;
    return;
  }
  const int alpha = (int)lroundf(coverage * 255.0f);
  if (alpha <= 0) {
    return;
  }
  const int r0 = (dst >> 11) & 0x1f;
  const int g0 = (dst >> 5) & 0x3f;
  const int b0 = dst & 0x1f;
  const int r1 = (color >> 11) & 0x1f;
  const int g1 = (color >> 5) & 0x3f;
  const int b1 = color & 0x1f;
  const int r = r0 + ((r1 - r0) * alpha + 127) / 255;
  const int g = g0 + ((g1 - g0) * alpha + 127) / 255;
  const int b = b0 + ((b1 - b0) * alpha + 127) / 255;
  dst = (uint16_t)((r << 11) | (g << 5) | b);
}

// Coverage of a pixel row by a two-pixel line centred at y: the overlap of the
// row with [y-1, y+1]. A shallow slope then does not become a staircase.
static void plotChartPixel(int x, float y, uint16_t color) {
  const float lo = y - 1.0f;
  const float hi = y + 1.0f;
  for (int row = (int)floorf(lo); row <= (int)floorf(hi); ++row) {
    const float overlap =
        fminf((float)(row + 1), hi) - fmaxf((float)row, lo);
    if (overlap > 0.0f) {
      blendChartPixel(x, row, color, fminf(1.0f, overlap));
    }
  }
}

// One series, in ring order. `first` is the logical chart index of the oldest
// stored sample: a half-filled ring grows from the right edge, exactly as the
// chart widget's SHIFT update mode did.
static void drawChartSeries(int series, uint16_t color) {
  const int pad = chartPad();
  const int contentW = s_chartW - 2 * pad;
  const int first = HIST_POINTS - s_histCount;
  bool havePrev = false;
  float prevX = 0.0f, prevY = 0.0f;
  for (int p = 0; p < s_histCount; ++p) {
    const int slot = (s_histNext - s_histCount + p + HIST_POINTS) %
                     HIST_POINTS;
    if (!s_histOk[slot]) {
      havePrev = false; // gap marker: the stroke breaks here
      continue;
    }
    const int i = first + p;
    const float x =
        (float)(pad + (contentW * i) / (HIST_POINTS - 1));
    const float y = chartYOf(series, s_hist[slot * HIST_SERIES + series]);
    if (!havePrev) {
      havePrev = true;
      prevX = x;
      prevY = y;
      continue;
    }
    const float dx = x - prevX;
    const float dy = y - prevY;
    int steps = (int)ceilf(fmaxf(fabsf(dx), fabsf(dy)));
    if (steps < 1) {
      steps = 1;
    }
    // Step along the segment instead of once per chart column: a steep jump
    // stays connected, a flat one is painted just once.
    for (int s = 1; s <= steps; ++s) {
      const float f = (float)s / (float)steps;
      plotChartPixel((int)lroundf(prevX + dx * f), prevY + dy * f, color);
    }
    prevX = x;
    prevY = y;
  }
}

// Repaint the whole chart image: the card first, so the rounded corners show
// the page background that is current right now, then the grid LVGL's chart
// drew, then the series in its order (the first series ends up on top).
static void renderChartImage() {
  if (!s_chartCanvas || s_chart == nullptr || s_chartPixels == nullptr) {
    return;
  }
  lv_canvas_fill_bg(s_chart, uiBg(), LV_OPA_COVER);
  lv_layer_t layer;
  lv_canvas_init_layer(s_chart, &layer);
  lv_draw_rect_dsc_t card;
  lv_draw_rect_dsc_init(&card);
  card.base.layer = &layer;
  card.bg_color = COL_CARD;
  card.bg_opa = LV_OPA_COVER;
  card.radius = 10;
  card.border_color = COL_BORDER;
  card.border_opa = LV_OPA_COVER;
  card.border_width = 1;
  lv_area_t area = {0, 0, s_chartW - 1, s_chartH - 1};
  lv_draw_rect(&layer, &card, &area);
  lv_canvas_finish_layer(s_chart, &layer);

  // The divider lines run across the whole widget, over the border pixels, as
  // the chart widget drew them: four horizontal and five vertical.
  const uint16_t divider = lv_color_to_u16(COL_BORDER);
  const int pad = chartPad();
  const int contentW = s_chartW - 2 * pad;
  const int contentH = s_chartH - 2 * pad;
  for (int i = 0; i < 4; ++i) {
    const int y = pad + contentH * i / 3;
    for (int x = 0; x < s_chartW; ++x) {
      s_chartPixels[y * s_chartW + x] = divider;
    }
  }
  for (int i = 0; i < 5; ++i) {
    const int x = pad + contentW * i / 4;
    for (int y = 0; y < s_chartH; ++y) {
      s_chartPixels[y * s_chartW + x] = divider;
    }
  }

  // Series colours are shared with the legend and the web page; only card and
  // grid follow the theme. The chart widget drew the last added series first,
  // so the first one is on top - keep that order.
  for (int i = HIST_SERIES - 1; i >= 0; --i) {
    drawChartSeries(i, lv_color_to_u16(lv_color_hex(kHistColor[i])));
  }
  lv_obj_invalidate(s_chart);
}

// Recompute the chart Y range from the stored history ring (kW = W / 1000 on
// the axis is implied by the legend; the range itself stays in W). Runs on
// every new sample and after the SD seed, so the axis grows the moment a new
// peak arrives and shrinks again once that peak leaves the 24 h window. A
// small air margin keeps the extremes off the exact plot edges.
static void updateChartRange() {
  float loW = 0.0f, hiW = 0.0f;
  bool first = true;
  int start = (s_histNext - s_histCount + HIST_POINTS) % HIST_POINTS;
  for (int p = 0; p < s_histCount; p++) {
    const int slot = (start + p) % HIST_POINTS;
    if (!s_histOk[slot]) continue; // gap marker, nothing was measured
    const float *row = &s_hist[slot * HIST_SERIES];
    for (int i = 0; i < HIST_SERIES - 1; i++) { // SOC: own 0..100 axis
      float v = row[i];
      if (first) {
        loW = hiW = v;
        first = false;
      } else if (v < loW) {
        loW = v;
      } else if (v > hiW) {
        hiW = v;
      }
    }
  }
  // Always keep the zero line visible.
  loW = loW < 0.0f ? loW : 0.0f;
  hiW = hiW > 0.0f ? hiW : 0.0f;

  float span = hiW - loW;
  float step = span < 2000.0f  ? 250.0f
               : span < 4000.0f  ? 500.0f
               : span < 10000.0f ? 1000.0f
                                 : 2000.0f;
  // Air margin above/below the data so the max line never touches the exact
  // top edge; 5 % of the span, at least one step.
  float margin = span > 0.0f ? span * 0.05f : step;
  loW = floorf((loW - margin) / step) * step;
  hiW = ceilf((hiW + margin) / step) * step;
  if (hiW - loW < step) hiW = loW + step;

  s_chartLoW = (int32_t)loW;
  s_chartHiW = (int32_t)hiW;
  if (s_chartCanvas) {
    renderChartImage();
  } else {
    lv_chart_set_axis_range(s_chart, LV_CHART_AXIS_PRIMARY_Y, (int32_t)loW,
                            (int32_t)hiW);
  }
  applyScaleMarkers(loW, hiW);
}

// Graph page: all power values of the last 24 hours (legend above, chart
// below). One sample lands every 5 minutes in refreshCb.
static void pageBuildGraph(AppPage *p) {
  lv_obj_t *root = p->root;

  // Legend: small color dot + series name, packed left to right. The names
  // differ a lot in width ("Verbrauch" is 77 px, "PV" only 20), so a fixed 90 px
  // pitch ran "Verbrauch" into the next dot by a pixel. A cursor keeps the
  // entries apart for whatever the names are.
  int lx = 20;
  for (int i = 0; i < HIST_SERIES; i++) {
    lv_obj_t *dot = lv_obj_create(root);
    lv_obj_set_size(dot, ui().chart.legendDot, ui().chart.legendDot);
    lv_obj_set_pos(dot, lx, ui().chart.legendY);
    lv_obj_set_style_bg_color(dot, lv_color_hex(kHistColor[i]), 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_shadow_width(dot, 0, 0);
    lv_obj_t *nm =
        makeLabel(root, tr(kHistId[i]), &lv_font_montserrat_14_uml, uiText());
    lv_obj_set_pos(nm, lx + ui().chart.legendTextDx,
                 ui().chart.legendY + ui().chart.legendTextDy);
    lv_obj_update_layout(nm);
    lx += ui().chart.legendTextDx + lv_obj_get_width(nm) +
           ui().chart.legendGap;
  }

  // Chart. As a canvas, not as a chart widget: the buffer is rasterised once
  // per sample and the page switch then blits it, where the widget would build
  // one draw task per point and series, on every switch. Cards, grid and series
  // are baked into it; the scale labels are separate objects on top, as before.
  // If the PSRAM buffer cannot be allocated, the widget path below still works
  // and is seeded with LV_CHART_POINT_NONE so nothing is drawn until real
  // 5-minute samples arrive (no fake zero history after boot).
  s_chartW = ui().chart.w;
  s_chartH = ui().chart.h;
  const size_t chartBytes = (size_t)s_chartW * s_chartH * sizeof(uint16_t);
  s_chartPixels = (uint16_t *)heap_caps_malloc(
      chartBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (s_chartPixels == nullptr) {
    s_chartPixels = (uint16_t *)heap_caps_malloc(chartBytes, MALLOC_CAP_8BIT);
  }
  s_chartCanvas = s_chartPixels != nullptr;
  if (s_chartCanvas) {
    s_chart = lv_canvas_create(root);
    lv_obj_set_pos(s_chart, ui().chart.x, ui().chart.y);
    lv_obj_set_size(s_chart, s_chartW, s_chartH);
    lv_canvas_set_buffer(s_chart, s_chartPixels, s_chartW, s_chartH,
                         LV_COLOR_FORMAT_RGB565);
    renderChartImage();
    Serial.printf("gui: Diagramm %d x %d als Bild, %u B\n", s_chartW, s_chartH,
                  (unsigned)chartBytes);
  } else {
    Serial.println(
        "gui: kein Speicher fuer das Diagrammbild, zeichne es als Widget");
    s_chart = lv_chart_create(root);
    lv_obj_set_pos(s_chart, ui().chart.x, ui().chart.y);
    // Card at 106..386 on screen (44 px page head + chart.y 62 + h 280), the gap
    // summary at 390 + the profile's gapDy, inside contentH().
    lv_obj_set_size(s_chart, ui().chart.w, ui().chart.h);
    lv_obj_set_style_bg_color(s_chart, COL_CARD, 0);
    lv_obj_set_style_radius(s_chart, 10, 0);
    lv_obj_set_style_border_width(s_chart, 1, 0);
    lv_obj_set_style_border_color(s_chart, COL_BORDER, 0);
    lv_obj_set_style_pad_all(s_chart, 10, 0);
    lv_obj_set_style_line_width(s_chart, 1, LV_PART_MAIN); // divider grid
    lv_obj_set_style_line_color(s_chart, COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_line_width(s_chart, 2, LV_PART_ITEMS); // series stroke
    // No point markers (dots only draw when the indicator size is nonzero).
    lv_obj_set_style_width(s_chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_height(s_chart, 0, LV_PART_INDICATOR);

    lv_chart_set_type(s_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_chart, HIST_POINTS);
    lv_chart_set_update_mode(s_chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_div_line_count(s_chart, 4, 5);
    lv_chart_set_axis_range(s_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 3000);
    // SOC is a percent value: it gets its own axis so 0 % maps to the bottom and
    // 100 % to the top of the chart, independent of the power autoscale.
    lv_chart_set_axis_range(s_chart, LV_CHART_AXIS_SECONDARY_Y, 0, 100);
    for (int i = 0; i < HIST_SERIES; i++) {
      s_chartSer[i] = lv_chart_add_series(
          s_chart, lv_color_hex(kHistColor[i]),
          i == HIST_SERIES - 1 ? LV_CHART_AXIS_SECONDARY_Y
                               : LV_CHART_AXIS_PRIMARY_Y);
      lv_chart_set_all_values(s_chart, s_chartSer[i], LV_CHART_POINT_NONE);
    }
  }

  // --- Scale markers, inside the card ---
  // Min / 0 / max of the power axis, drawn over the left end of the plot area
  // instead of in a gutter beside the card: the chart is 480 px wide and the
  // gutter cost 48 px of plot. Each label carries the card colour as its own
  // background, so a series crossing the left edge runs behind the digits
  // rather than through them. Their positions and values are refreshed by
  // updateChartRange(); they are only meaningful once a range was computed, so
  // the initial text stays empty.
  lv_obj_t *scaleLabels[3] = {nullptr, nullptr, nullptr};
  scaleLabels[0] = s_scaleMax =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  scaleLabels[1] = s_scaleZero =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  scaleLabels[2] = s_scaleMin =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  for (int i = 0; i < 3; i++) {
    lv_obj_set_width(scaleLabels[i], 52);
    lv_obj_set_style_text_align(scaleLabels[i], LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_bg_color(scaleLabels[i], COL_CARD, 0);
    lv_obj_set_style_bg_opa(scaleLabels[i], LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(scaleLabels[i], 2, 0);
    lv_obj_set_style_radius(scaleLabels[i], 3, 0);
  }
  // The zero marker is "0" for its whole life, while the other two carry "3,4 kW" or
  // "-2,1". Its field is therefore as wide as that one digit and the padding around
  // it - and not the 52 px of its neighbours, whose card-coloured background sits over
  // the left end of every series line whether a digit needs it or not.
  {
    lv_point_t sz;
    lv_text_get_size(&sz, "0", &lv_font_montserrat_14_uml, 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    lv_obj_set_width(s_scaleZero, sz.x + 4);
  }

  // --- Gap summary ---
  // The chart itself shows where the recording broke (the stroke is interrupted).
  // This line says how much is missing, because a break in a line chart is easy
  // to read as "the value dipped" if nobody states that no value was measured.
  p->labels[GH_GAPS] =
      makeLabel(root, "", &lv_font_montserrat_14_uml, COL_MUTED);
  lv_obj_set_pos(p->labels[GH_GAPS], 20,
                   ui().chart.y + ui().chart.h + ui().chart.gapDy);
  lv_obj_set_width(p->labels[GH_GAPS], 440);

  p->labelCount = GH_LABEL_COUNT;
}

// ---------------------------------------------------------------------------
// Page switching
// ---------------------------------------------------------------------------
static void showPage(int idx) {
  if (idx < 0) idx += PAGE_COUNT;
  idx %= PAGE_COUNT;
  s_page = idx;
  for (int i = 0; i < PAGE_COUNT; i++) {
    if (s_pages[i].root) {
      if (i == s_page) {
        lv_obj_remove_flag(s_pages[i].root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_pages[i].root);
      } else {
        lv_obj_add_flag(s_pages[i].root, LV_OBJ_FLAG_HIDDEN);
      }
    }
  }
}

static void navPrevCb(lv_event_t *e) {
  (void)e;
  showPage(s_page - 1);
}
static void navHomeCb(lv_event_t *e) {
  (void)e;
  showPage(PAGE_OVERVIEW);
}
static void navNextCb(lv_event_t *e) {
  (void)e;
  showPage(s_page + 1);
}

// ---------------------------------------------------------------------------
// Wi-Fi setup overlay: full-screen QR code (WIFI: scheme) + SSID text. Shown
// while the provisioning AP is running; a 10 s boot test window shows it even
// without an active AP so the layout can be verified on the panel.
// ---------------------------------------------------------------------------
static void buildApOverlay() {
  lv_obj_t *scr = lv_screen_active();
  s_apOverlay = lv_obj_create(scr);
  lv_obj_set_size(s_apOverlay, ui().screenW, ui().screenH);
  lv_obj_set_pos(s_apOverlay, 0, 0);
  lv_obj_set_style_bg_color(s_apOverlay, uiBg(), 0);
  lv_obj_set_style_radius(s_apOverlay, 0, 0);
  lv_obj_set_style_border_width(s_apOverlay, 0, 0);
  lv_obj_set_style_pad_all(s_apOverlay, 0, 0);
  lv_obj_set_layout(s_apOverlay, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(s_apOverlay, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s_apOverlay, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(s_apOverlay, 12, 0);

  lv_obj_t *title = lv_label_create(s_apOverlay);
  lv_label_set_text(title, tr(T_D_AP_TITLE));
  lv_obj_set_style_text_font(title, &lv_font_montserrat_20_uml, 0);
  // The page background, so this title follows the theme - the opposite of the one in
  // the title bar, which sits on a bar that stays dark in both themes. Written down
  // because both lines said the same thing once and only one of them was right.
  lv_obj_set_style_text_color(title, uiText(), 0);

  // LVGL 9 QR widget (MIT, qrcodegen inside LVGL): 220 px canvas, white
  // background with black modules so it scans cleanly off the dark panel.
  s_apQr = lv_qrcode_create(s_apOverlay);
  lv_qrcode_set_size(s_apQr, 220);
  lv_qrcode_set_dark_color(s_apQr, lv_color_hex(0x000000));
  lv_qrcode_set_light_color(s_apQr, FLOW_WHITE);

  s_apSsid = lv_label_create(s_apOverlay);
  lv_obj_set_style_text_font(s_apSsid, &lv_font_montserrat_20_uml, 0);
  lv_obj_set_style_text_color(s_apSsid, uiText(), 0);

  lv_obj_t *hint = lv_label_create(s_apOverlay);
  lv_label_set_text(hint, tr(T_D_AP_HINT));
  lv_obj_set_style_text_font(hint, &lv_font_montserrat_14_uml, 0);
  lv_obj_set_style_text_color(hint, COL_MUTED, 0);
  lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

  lv_obj_add_flag(s_apOverlay, LV_OBJ_FLAG_HIDDEN);
}

// (Re)fill the QR + SSID text. The provisioning AP is open (no password), so
// the QR uses the WIFI: scheme's nopass type that phones scan natively.
static void updateApQr() {
  const char *ssid = provisioningApSsid();
  lv_label_set_text(s_apSsid, ssid);
  char uri[128];
  if (provisioningApOpen()) {
    snprintf(uri, sizeof(uri), "WIFI:T:nopass;S:%s;;", ssid);
  } else {
    // Reserved for a password-protected AP (P:<pass> would be added here).
    snprintf(uri, sizeof(uri), "WIFI:T:WPA;S:%s;;", ssid);
  }
  lv_qrcode_update(s_apQr, uri, (uint32_t)strlen(uri));
}

// ---------------------------------------------------------------------------
// 1 Hz data refresh
// ---------------------------------------------------------------------------
// Marks the touch read; see the wrapper installed in guiSetup(). The I2C read is
// the only blocking call inside lv_timer_handler() that has no phase marker of
// its own, and it runs between refreshCb and the first flush - exactly the place
// where a freeze reported as "gui.end" would otherwise hide.
static void touchReadMarked(lv_indev_t *indev, lv_indev_data_t *data) {
  diagPhase("touch.read");
  touchReadCb(indev, data);
  diagPhase("touch.done");
}

static void refreshCb(lv_timer_t *t) {
  (void)t;
  const DeviceState &s = deviceState();

  // --- 24 h history: seed once from the SD log, then one sample per 5 min ---
  // Sampling must run even when backlight is off (otherwise the panel chart
  // gets gaps); only chart redrawing/UI updates are skipped below.
  if (s_chart) {
    if (!s_histSeeded) {
      if (s_histSeedStartMs == 0) {
        s_histSeedStartMs = millis();
      }
      const bool graceOver = (millis() - s_histSeedStartMs) >= HIST_SEED_WINDOW_MS;
      static SdHistSample seed[HIST_POINTS];
      if (sdMounted()) {
        static bool histAsked = false;
        if (!histAsked) {
          histAsked = true;
          sdRequestHistory(HIST_POINTS, false);
        }
        const int n = sdTakeHistory(seed, HIST_POINTS);
        if (n >= 0) {
          histAsked = false;
          s_histSeeded = true;
          if (n > 0) {
            for (int r = 0; r < n; r++) {
              histPush(seed[r].v, seed[r].ts);
            }
            if (!backlightIsOff()) {
              updateChartRange();
              s_chartStale = false;
            } else {
              s_chartStale = true;
            }
            if (s_gapCount > 0) {
              Serial.printf("hist: %d samples restored from SD log, %d gap(s) "
                            "totalling %lu s of missing data\n",
                            n, s_gapCount, (unsigned long)s_gapSeconds);
            } else {
              Serial.printf("hist: %d samples restored from SD log\n", n);
            }
          }
          s_lastHistMs = millis();
        } else if (n == -1) {
          histAsked = false;
        }
      } else if (graceOver) {
        s_histSeeded = true;
        Serial.println("hist: no SD log, starting fresh");
        s_lastHistMs = 0;
      }
    }
    if (s_histSeeded && s.haveData) {
      uint32_t now = millis();
      if (s_lastHistMs == 0 || now - s_lastHistMs >= HIST_INTERVAL_MS) {
        s_lastHistMs = now;
        float v[HIST_SERIES] = {0.0f};
        ruleChartSample(s, s.lastUpdateMs, v);
        const time_t nowT = time(nullptr);
        histPush(v, nowT > 1000000000 ? (uint32_t)nowT : 0u);
        if (!backlightIsOff()) {
          updateChartRange();
          s_chartStale = false;
        } else {
          s_chartStale = true;
        }
      }
    }
  }

  // First awake tick after samples landed in the dark: they are in the ring
  // (sampling above runs regardless), but the chart picture was not rebuilt
  // for them. One rebuild here instead of waiting for the next 5-min sample.
  if (!backlightIsOff() && s_chartStale && s_chart) {
    updateChartRange();
    s_chartStale = false;
  }

  if (backlightIsOff()) {
    return;
  }
  diagPhase("gui.refresh");

  // The diagram follows what the device can report, and that arrives with the
  // first answer - ten seconds or so after boot. Once, not per tick: the key is
  // compared first, and only a device that reports something different from the
  // one the page was built for moves anything.
  {
    const FlowSplit fs = ruleFlowSplit(s);
    const uint8_t key = flowCapsKey(s.caps);
    if (s.caps.isKnown() && key != s_flowKey) {
      applyFlowLayout(flowLayoutFor(s.caps, ui(), fs.houseToBattery), fs.houseToBattery, &s_pages[PAGE_OVERVIEW]);
      s_flowKey = key;
      flowKeySpeichern(key);
    }
  }

  // Wi-Fi setup overlay: visible while the provisioning AP runs, or during
  // the boot test window (first 10 s) so the QR layout can be verified.
  if (s_apOverlay) {
    bool show = provisioningApActive() ||
                (int32_t)(millis() - s_apTestUntil) < 0;
    bool visible = !lv_obj_has_flag(s_apOverlay, LV_OBJ_FLAG_HIDDEN);
    if (show && !visible) {
      updateApQr();
      lv_obj_remove_flag(s_apOverlay, LV_OBJ_FLAG_HIDDEN);
      lv_obj_move_foreground(s_apOverlay);
    } else if (!show && visible) {
      lv_obj_add_flag(s_apOverlay, LV_OBJ_FLAG_HIDDEN);
    }
  }

  diagPhase("gui.badge");
  // Status badge. Four distinct states, because "still associating" and "the
  // data supplier is unreachable" are different problems and must not share a
  // colour: the connect phase can take up to CONNECT_BUDGET_MS and would
  // otherwise flash a red "no data" for a full minute.
  // Which of the five states applies is decided in DataStatus.h, because the
  // order of the cases is the logic: a device that never answered stays red
  // ("keine Daten") instead of being softened to a yellow "wartet", and the
  // waiting state only appears with a link that is up and data that is merely
  // old. tools/badge_test checks that order; the texts and colours are here.
  const char *badge;
  lv_color_t badgeCol;
  switch (dataStatus(networkConnecting(), s.haveData, s.connected,
                     dataAgeMs(millis(), s.lastUpdateMs), s.asleep)) {
  case DataStatus::Connecting:
    badge = tr(T_D_BADGE_CONNECTING);
    badgeCol = COL_WARN;
    break;
  case DataStatus::NoData:
    badge = tr(T_D_BADGE_NODATA); // link is up, but no RCT frame arrives
    badgeCol = COL_ERR;
    break;
  case DataStatus::Reconnect:
    badge = tr(T_D_BADGE_RECONNECT); // data was there, then the stream stopped
    badgeCol = COL_WARN;
    break;
  case DataStatus::Waiting:
    // Link up, but nothing new for over a minute. The values on the pages are
    // the last ones that arrived - which the switching output says so about
    // itself below.
    badge = tr(T_D_BADGE_WAITING);
    badgeCol = COL_WARN;
    break;
  case DataStatus::Asleep:
    // The device switched itself off: an inverter without battery does this
    // every night, from dusk to dawn. Not green - the values below are hours
    // old - but not red either, because nothing is wrong. The dimmed text
    // colour (COL_MUTED), so the badge reads as quiet rather than as a fault.
    badge = tr(T_D_BADGE_ASLEEP);
    badgeCol = COL_MUTED;
    break;
  default:
    badge = tr(T_D_BADGE_LIVE);
    badgeCol = uiOk();
    break;
  }
  setLabelText(s_statusLabel, badge);
  setTextColor(s_statusLabel, badgeCol);

  AppPage &ov = s_pages[PAGE_OVERVIEW];
  if (ov.labels[OV_GRID_VAL]) {
    // Derived quantities (all W). The sign conventions below were read off the
    // real device, not taken from the portal comments, which have them the
    // other way round. Measured at 21:18 with the real inverter:
    //
    //   PV 0 W | Haus 832 W | Netz +4 W | Batterie +810 W
    //
    // With no production at all the battery cannot be charging, and 810 + 4
    // balances the 832 W the house draws: positive is therefore the battery
    // *discharging* into the house. The day counters agree independently -
    // Einspeisung reads -20,1 kWh, i.e. the feed counter is negative, and
    // Bezug reads 0,0 kWh while the log shows the same night-time import.
    //
    //   grid  = p_ac_grid_sum_lp   + = Bezug (import), - = Einspeisung
    //   pv    = p_dc_lp[0]+[1]+S0  >= 0, production
    //   bat   = p_acc_lp           + = discharging, - = charging
    //   house = p_ac_load sum + S0 total household consumption, >= 0
    //
    // (The inverter's load meter reads demand already minus the S0 generator,
    // so the correction adds the external power back - see the S0 handling in
    // the Verlauf sampler, which follows the same rule.)
    //
    // Every consumer below derives from these two, so the direction appears in
    // exactly one place per view.
    // The three connectors' thresholds are the three in src/device/Rules.h and nothing
    // local: what counts as a flow on a line and what counts as a flow on a sector has
    // to be the same number, or the picture argues with itself.

    // TWO states of "nothing to show", and they are not the same thing.
    //
    //   dash   nothing has been measured at all - the device has not reported yet. It
    //          is a statement about the device, so it stays where it is.
    //   blank  it HAS been measured and the answer is "not happening": 12 W where the
    //          threshold is 20. A dash there claims the device has not reported, which
    //          is false, and it stands under a node whose ring is drawn and whose number
    //          has simply nothing to say.
    //
    // The three pills below have kept these apart for a while (see the comment on the
    // inactive production pill) and the four values did not; now they do.
    //
    // A space and not an empty string: a label with no text has no line, and the line
    // is what the value is placed by.
    const char *dash = "--";
    const char *blank = " ";
    float pTot = s.gridExchangeW;
    float pvTotal = ruleGenerationW(s);
    float pBat = s.batW;
    float house = ruleHouseW(s);
    bool has = s.haveData;
      // What goes where, once. The connectors and the ring both read it, so a
      // connector and the sector beside it cannot disagree about the same power.
      const FlowSplit fs = ruleFlowSplit(s);
      // Which way the meter runs is decided once, in FlowLayout.h, from the meter's
      // sign: a node cannot be a source and a sink at the same time.
      const bool ohneDaten = !has;
      const FlowNetzPfeile netzPfeile = flowNetzPfeile(!ohneDaten && s.gridExchangeW > 0.0f);
      // The four ring sectors, each at the floor of the node it runs into or out of:
      // the two that touch the grid ask the grid (30 W), the two that touch the battery
      // ask the battery (10 W). Measured on 2026-10-11, where the battery's share of the
      // grid line stood at 15 W: the lower right arc was lit, the grid node showed no
      // figure - an arrow for a feed-in of two watts.
      const bool pvAnsNetz = netzPfeile.pvInsNetz && !ohneDaten && fs.pvToGrid >= kFlowGridActiveW;
      const bool pvAnsAkku = !ohneDaten && fs.pvToBattery >= kFlowActiveW;
      const bool akkuAnNetz = netzPfeile.akkuInsNetz && !ohneDaten && fs.battToGrid >= kFlowGridActiveW;
      const bool netzAnAkku = netzPfeile.netzInsAkku && !ohneDaten && fs.gridToBattery >= kFlowGridActiveW;
      // The two directions of the grid spoke, decided HERE rather than inside the block
      // that draws it: the buttons under the diagram need the same answers, and a second
      // decision from the same meters is how the page came to say "Export" with no line
      // (see flowButtons() in FlowLayout.h). The battery's line follows the same reason.
      const bool netzInsHaus = netzPfeile.netzInsHaus && !ohneDaten &&
                               fs.gridToHouse >= kFlowGridActiveW;
      const bool hausInsNetz = netzPfeile.hausInsNetz && !ohneDaten &&
                               fs.houseToGrid >= kFlowGridActiveW;
      const bool akkuInsHaus = !ohneDaten &&
                               (fs.battToHouse >= kFlowActiveW ||
                                fs.houseToBattery >= kFlowActiveW);
      // Which way the battery's line runs. The spoke itself is one line, lit for both
      // directions, and the arrow is swapped by houseToBattery - so the button has to use
      // the same rule. Lumping both directions into "the line carries something" is what
      // made a battery that was CHARGING from the household say "Entladen"
      // (MEASURED on the panel on 2026-10-19, house with generation, battery at -45 W).
      const bool akkuLaedtGezeichnet = pvAnsAkku || netzAnAkku ||
                                       (akkuInsHaus && fs.houseToBattery > 0.0f);
      const bool akkuEntlaedtGezeichnet = akkuInsHaus && !akkuLaedtGezeichnet;

    // --- Grid ---
    // Island mode (grid outage): warning triangle on the connector. The flag
    // arrives with the 10 s device group, so the warning stays hidden until the
    // device has answered once - a hidden warning is the safe default.
    //
    // + = Bezug, see the sign conventions above.
    //
    // Node values (Netz/PV/Batterie) share one rule, per the panel's spec: a
    // flow at or below stand-by reads the same as none - "--" in white - and
    // only a real flow gets the red number. The connector lines keep their own
    // stand-by colour regardless.
      // ONLY THE IMPORT carries this connector. On a feed-in the whole amount is on the
      // ring - the panels' share in the top sector, the battery's in the lower right - and
      // a lit connector here would show the same watts a second time. So: while the
      // panels feed the grid the line to the meter is idle, and the top sector says where
      // the power went.
    const bool insel = s.islandMode && s.islandKnown;
    if (insel) {
      lv_obj_remove_flag(ov.labels[OV_ISLAND], LV_OBJ_FLAG_HIDDEN);
      // The grid is gone: the node carries the severed tower, red. The value
      // label keeps its usual rule - the warning triangle already stands on the
      // connector, and a second one beside it said the same thing twice.
      setLabelText(s_icoGrid, kFlowGridOffIcon);
      setTextColor(s_icoGrid, FLOW_RED);
    } else {
      lv_obj_add_flag(ov.labels[OV_ISLAND], LV_OBJ_FLAG_HIDDEN);
      setLabelText(s_icoGrid, kFlowGridIcon);
      setTextColor(s_icoGrid, FLOW_GRAY);
    }
    if (has) {
      // The spoke takes the direction the meter reports: while the meter says import it
      // is the only thing drawn at the node, and while it says export the household's
      // export is what the spoke carries (houseToGrid), not the import. Both directions
      // are decided above, beside the ring's sectors.
      const bool fliesst = netzInsHaus;
      const bool exportGrid = hausInsNetz;
      // The node's own number, and nothing else: the METER, both directions. The lines
      // beside it carry the model's split of the same measurement, so they can differ
      // from it by what the plant loses on the way - that is the measurement, not a
      // drawing, and the number stays what the device reported.
      //
      // But only while one of the node's lines carries something. A number with no
      // arrow says a flow the diagram does not draw, and the split is what cannot place
      // it: a meter reporting 158 W of feed-in while a battery takes 83 W and the
      // panels have 5 W over - the feed-in cannot charge the battery, so 78 W of it have
      // no source and the page showed "-83 W" at a battery nothing pointed at.
      const bool netzTraegt = fliesst || exportGrid || pvAnsNetz || akkuAnNetz || netzAnAkku;
      if (fabsf(pTot) >= kFlowGridActiveW && netzTraegt) {
        setPower(ov.labels[OV_GRID_VAL], pTot);
        setTextColor(ov.labels[OV_GRID_VAL], FLOW_RED);
      } else {
        setLabelText(ov.labels[OV_GRID_VAL], blank);
        setTextColor(ov.labels[OV_GRID_VAL], FLOW_WHITE);
      }
      setLineColor(s_lineGrid, (fliesst || exportGrid) ? FLOW_RED : FLOW_LINE);
      // The arrow follows the direction the power runs. On an import it points
      // into the house (the stored hub -> node direction); while the household
      // exports it points the other way, out of the hub and into the meter.
      // The same merk discipline as the battery's: the swap exchanges the two
      // stored ends, so it is done once per change of direction and not per tick.
      if (exportGrid && !s_gridPfeilGedreht) {
        const int16_t tx = s_layout.linkGrid.x1, ty = s_layout.linkGrid.y1;
        s_layout.linkGrid.x1 = s_layout.linkGrid.x2;
        s_layout.linkGrid.y1 = s_layout.linkGrid.y2;
        s_layout.linkGrid.x2 = tx;
        s_layout.linkGrid.y2 = ty;
        s_gridPfeilGedreht = true;
        const FlowPfeil fp = flowLinkPfeil(s_layout.linkGrid);
        s_speer[1].p[0].x = fp.armX[0];
        s_speer[1].p[0].y = fp.armY[0];
        s_speer[1].p[1].x = fp.spitzeX;
        s_speer[1].p[1].y = fp.spitzeY;
        s_speer[1].p[2].x = fp.armX[1];
        s_speer[1].p[2].y = fp.armY[1];
        if (s_speer[1].ln != nullptr) {
          lv_line_set_points(s_speer[1].ln, s_speer[1].p, 3);
        }
      } else if (!exportGrid && s_gridPfeilGedreht) {
        s_gridPfeilGedreht = false;
        const FlowPfeil fp = flowLinkPfeil(s_layout.linkGrid);
        s_speer[1].p[0].x = fp.armX[0];
        s_speer[1].p[0].y = fp.armY[0];
        s_speer[1].p[1].x = fp.spitzeX;
        s_speer[1].p[1].y = fp.spitzeY;
        s_speer[1].p[2].x = fp.armX[1];
        s_speer[1].p[2].y = fp.armY[1];
        if (s_speer[1].ln != nullptr) {
          lv_line_set_points(s_speer[1].ln, s_speer[1].p, 3);
        }
      }
      speerPfeilSetzen(1, s_layout.linkGrid.visible, fliesst || exportGrid);
    } else {
      setLabelText(ov.labels[OV_GRID_VAL], dash);
      setTextColor(ov.labels[OV_GRID_VAL], FLOW_WHITE);
      setLineColor(s_lineGrid, FLOW_LINE);
      speerPfeilSetzen(1, s_layout.linkGrid.visible, false);
    }

    // --- PV (panel -> haus) ---
    // The share that pays the house, not the production - and that is the question the
    // CONNECTOR asks. The value is a measurement of its own and must not follow it: on
    // a device whose diagram is the single PV node there is no house for the share to
    // reach, fs.pvToHouse stays at zero, and following the connector's rule left the
    // one number this page exists for empty. Red while something is being produced, the
    // same reading the battery's number gets.
    //
    // And it follows the ring: the panels that go only into the battery or only into
    // the meter light their sectors on their own, and a production with nothing of it
    // reaching the house still has to be named at the node that produces it.
    const bool pvFliesst = has && fs.pvToHouse >= kFlowActiveW;
    const bool pvIstDieGanzeseite = !s_layout.linkPv.visible;
    // What the node is asked, and what the number beside it: is anything being
    // PRODUCED.
    const bool pvProduziert = has && pvTotal >= kFlowActiveW;
    const bool pvArbeitet = pvProduziert || (pvIstDieGanzeseite && pvTotal >= kFlowActiveW);
    const bool pvTraegt = pvFliesst || pvAnsNetz || pvAnsAkku || pvIstDieGanzeseite;
    if (has && pvProduziert && pvTraegt) {
      setPower(ov.labels[OV_PV_VAL], pvTotal);
      setTextColor(ov.labels[OV_PV_VAL],
                   pvArbeitet ? FLOW_RED : FLOW_WHITE);
    } else {
      setLabelText(ov.labels[OV_PV_VAL], has ? blank : dash);
      setTextColor(ov.labels[OV_PV_VAL], FLOW_WHITE);
    }
    if (pvFliesst) {
      setLineColor(s_linePv, FLOW_RED);
    } else {
      setLineColor(s_linePv, FLOW_LINE);
    }
    // Outside the if, because "there is flow" is not the same question as "the
    // arrow is wanted": on a device whose diagram has one node there is no
    // connector, and an arrow on nothing is what the layout had already ruled out.
    speerPfeilSetzen(0, s_layout.linkPv.visible, pvFliesst);

      // --- Battery (haus <- batterie) ---
      //
      // ONLY WHEN THE BATTERY SUPPLIES THE HOUSE. While it is charging this line stays
      // idle: what fills it is the lower left sector, and a lit line from the house would
      // say the house feeds the battery when it is the panels doing it. The node's number
      // still shows the charging - that is a measurement of the battery, not of the line -
      // and it is red, because a battery taking 1.2 kW is doing something.
      if (s.haveBattery) {
        setText(ov.labels[OV_BAT_SOC], "%.0f %%", s.socPct);
        const bool fliesstBatt = akkuInsHaus;
        const bool akkuTraegt = fliesstBatt || pvAnsAkku || netzAnAkku;
        if (fabsf(pBat) >= kFlowActiveW && akkuTraegt) {
          setPower(ov.labels[OV_BAT_VAL], pBat);
          setTextColor(ov.labels[OV_BAT_VAL], FLOW_RED);
        } else {
          setLabelText(ov.labels[OV_BAT_VAL], has ? blank : dash);
          setTextColor(ov.labels[OV_BAT_VAL], FLOW_WHITE);
        }
        const bool fliesst = fliesstBatt;
        setLineColor(s_lineBat, fliesst ? FLOW_RED : FLOW_LINE);
        // The house exports into the battery: the arrow has to point the other way.
        // The link is stored hub -> node (house at the top, battery below), so the
        // swap is a plain exchange of the two ends - and it is redone every tick
        // against the stored direction, because the export starts and stops.
        // Without the merk flag the swap would run on every tick and the arrow
        // would flip back and forth each second while the house exports.
        if (fs.houseToBattery > 0.0f && !s_batPfeilGedreht) {
          const int16_t tx = s_layout.linkBattery.x1, ty = s_layout.linkBattery.y1;
          s_layout.linkBattery.x1 = s_layout.linkBattery.x2;
          s_layout.linkBattery.y1 = s_layout.linkBattery.y2;
          s_layout.linkBattery.x2 = tx;
          s_layout.linkBattery.y2 = ty;
          s_batPfeilGedreht = true;
          // The arrowhead's own points follow the link's ends, so they are written
          // again here rather than only in applyFlowLayout().
          const FlowPfeil fp = flowLinkPfeil(s_layout.linkBattery);
          s_speer[2].p[0].x = fp.armX[0];
          s_speer[2].p[0].y = fp.armY[0];
          s_speer[2].p[1].x = fp.spitzeX;
          s_speer[2].p[1].y = fp.spitzeY;
          s_speer[2].p[2].x = fp.armX[1];
          s_speer[2].p[2].y = fp.armY[1];
          if (s_speer[2].ln != nullptr) {
            lv_line_set_points(s_speer[2].ln, s_speer[2].p, 3);
          }
        } else if (fs.houseToBattery <= 0.0f && s_batPfeilGedreht) {
          s_batPfeilGedreht = false;
          // The layout's own direction is the one applyFlowLayout() last wrote;
          // the hub's and the battery's coordinates are in it unchanged, so the
          // arrow goes back to house -> battery reading from the stored link.
          const FlowPfeil fp = flowLinkPfeil(s_layout.linkBattery);
          s_speer[2].p[0].x = fp.armX[0];
          s_speer[2].p[0].y = fp.armY[0];
          s_speer[2].p[1].x = fp.spitzeX;
          s_speer[2].p[1].y = fp.spitzeY;
          s_speer[2].p[2].x = fp.armX[1];
          s_speer[2].p[2].y = fp.armY[1];
          if (s_speer[2].ln != nullptr) {
            lv_line_set_points(s_speer[2].ln, s_speer[2].p, 3);
          }
        }
        speerPfeilSetzen(2, s_layout.linkBattery.visible, fliesst);
    } else {
      setLabelText(ov.labels[OV_BAT_VAL], dash);
      setTextColor(ov.labels[OV_BAT_VAL], FLOW_WHITE);
      setLineColor(s_lineBat, FLOW_LINE);
      speerPfeilSetzen(2, s_layout.linkBattery.visible, false);
    }

    // --- Haus (total household demand: Power Sensor + S0 generator) ---
    //
    // A measured zero used to be written out as "0.00 kW", which says the meter works.
    // It is the same case as the three above it - measured, nothing happening - and now
    // says the same thing they do, which is nothing. What is left to say "the meter works"
    // is that its node and its three lines are drawn at all.
    const bool hausTraegt = pvFliesst || fs.battToHouse >= kFlowActiveW ||
                            fs.houseToBattery >= kFlowActiveW ||
                            fs.gridToHouse >= kFlowGridActiveW;
    // What the three buttons say, decided once from the booleans the drawing just used.
    // They are the same answers, so the page cannot say "Export" with no line or "Bezug"
    // while the panels cover the house - MEASURED on the panel on 2026-10-19.
    const FlowButtons knoepfe =
        flowButtons(pvTraegt, house <= pvTotal, hausTraegt && house >= kFlowActiveW,
                    netzInsHaus, hausInsNetz, pvFliesst || akkuInsHaus,
                    akkuLaedtGezeichnet, akkuEntlaedtGezeichnet);
    if (has && house >= kFlowActiveW && hausTraegt) {
      setPower(ov.labels[OV_HOUSE_VAL], house);
      setTextColor(ov.labels[OV_HOUSE_VAL], FLOW_RED);
    } else {
      setLabelText(ov.labels[OV_HOUSE_VAL], has ? blank : dash);
      setTextColor(ov.labels[OV_HOUSE_VAL], FLOW_LINE);
    }

    // --- The ring: the three ways that do not pass the house ---
    //
    // Panels into the meter over the top, panels into the battery down the left, and
    // the battery and the meter across the lower right. What goes there is not measured
    // - four numbers are measured and ruleFlowSplit() divides them - and the thresholds
    // are the same ones the three connectors use, so a sector and the connector beside
    // it cannot disagree about whether 30 W is a flow.
    //
      // Three comparisons and nothing more: the figure that used to stand on each sector
      // is gone, so a sector is lit or not, and its arrowhead appears with it.
      if (s_layout.keilOben.visible) {
        keilSetzen(0, pvAnsNetz);
        keilSetzen(1, pvAnsAkku);
        keilSetzen(2, akkuAnNetz || netzAnAkku);
        // Each arrowhead appears with its sector and points the way the power runs
        // along it, which is towards INCREASING angle for the top one - the panels are
        // at 210 and the meter at 330 - and towards DECREASING for the two lower ones,
        // whose ends are at 90. The lower right one is the odd one: the battery and the
        // meter can each pay the other, so its direction is measured, not assumed.
        const bool an[3] = {pvAnsNetz, pvAnsAkku, akkuAnNetz || netzAnAkku};
        const bool auf[3] = {true, false, netzAnAkku};
        for (int k = 0; k < 3; k++) {
          keilPfeilSetzen(k, an[k], auf[k]);
        }
      }


    // --- The three buttons under the diagram ---
    // Colour per state, word per state. Grey is always "nothing to say", so it is
    // also what a button that has no value from the device yet shows - the same
    // dash the values above use.
    //
    // The words come out of `knoepfe`, which is built from the booleans the drawing
    // used above. Nothing here decides anything on its own: a button that read the
    // meters itself is how the page came to say "Export" with no line at all, and
    // "Bezug" while the panels covered the house (MEASURED on 2026-10-19).
    if (has) {
      // Erzeugung: the word appears when the PV node carries something, and it is
      // orange when the house needs more than the panels make - the house value here
      // is the one the diagram is drawn with, so the S0 generator is in it.
      if (!knoepfe.erzeugungSagt) {
        ovSetState(0, ST_GRAU, tr(T_D_TEND_INACTIVE));
      } else if (knoepfe.erzeugungDeckt) {
        ovSetState(0, ST_GRUEN, tr(T_D_ROW_PRODUCTION));
      } else {
        ovSetState(0, ST_ORANGE, tr(T_D_ROW_PRODUCTION));
      }

      // Verbrauch: the same four words as before, decided by the lines. "Export" needs
      // the export spoke, "Bezug" the import spoke, and "unabhaengig" PV or battery
      // filling the house without the grid. Consumption that no line reaches is the
      // fifth state - the four readings do not close - and says "inaktiv" like the
      // blank value beside it.
      switch (knoepfe.haus) {
        case FLOW_HAUS_EXPORT:
          ovSetState(1, lv_color_hex(0xCA0C0F), tr(T_D_TEND_EXPORT));
          break;
        case FLOW_HAUS_NICHTS:
          ovSetState(1, ST_GRAU, tr(T_D_TEND_NOLOAD));
          break;
        case FLOW_HAUS_OHNE_QUELLE:
          ovSetState(1, ST_GRAU, tr(T_D_TEND_INACTIVE));
          break;
        case FLOW_HAUS_NETZ:
          ovSetState(1, ST_ORANGE, tr(T_D_TEND_MAINS));
          break;
        default:
          ovSetState(1, ST_GRUEN, tr(T_D_TEND_SELF));
          break;
      }

      // Batterie: charging (green) or discharging (orange), from the lines - a
      // charging sector and a battery at +15 W that no line carries said "Entladen" with
      // nothing drawn. "Standby" is the case where neither line is drawn.
      if (!s.haveBattery) {
        ovSetState(2, ST_GRAU, tr(T_D_TEND_NOBAT));
      } else if (knoepfe.akkuLaedt) {
        ovSetState(2, ST_GRUEN, tr(T_D_TEND_CHARGE));
      } else if (knoepfe.akkuEntlaedt) {
        ovSetState(2, ST_ORANGE, tr(T_D_TEND_DISCHARGE));
      } else {
        ovSetState(2, ST_GRAU, tr(T_D_TEND_STANDBY));
      }
    } else {
      ovSetState(0, ST_GRAU, dash);
      ovSetState(1, ST_GRAU, dash);
      ovSetState(2, ST_GRAU, dash);
    }
  }

  AppPage &eb = s_pages[PAGE_ENERGY];
  if (eb.labels[EB_VAL_PV]) {
    float v[ENERGY_ROWS];
    energyPeriodValues(s, s_energyPeriod, v);
    float maxV = 0.0f;
    for (int i = 0; i < ENERGY_ROWS; i++) {
      if (v[i] > maxV) {
        maxV = v[i];
      }
    }
    // What this device does not measure stays a dash. The own consumption is a
    // difference of two meters and needs both; feed-in and grid draw hang on the
    // meter at the grid connection, the consumption on the household's own. A
    // device without them gets neither a figure nor a bar - "0,00 kWh
    // Verbrauch" would read like a house that uses nothing at all.
    const bool ownOk = ruleOwnKnown(s);
    const bool known[ENERGY_ROWS] = {
        true,                    // PV: the device's own generation counters
        ownOk, s.caps.gridMeter, s.caps.gridMeter, s.caps.houseMeter};
    for (int i = 0; i < ENERGY_ROWS; i++) {
      // Bars share the scale of the largest value of the period; a small but
      // non-zero value still gets a visible stub.
      int w = 0;
      if (maxV > 0.0f && known[i]) {
        w = (int)(v[i] / maxV * (float)ui().bars.w);
        if (w == 0 && v[i] > 0.0f) {
          w = 3;
        }
      }
      if (s_ebarFill[i] && lv_obj_get_width(s_ebarFill[i]) != w) {
        lv_obj_set_width(s_ebarFill[i], w);
      }
      if (s.haveData && known[i]) {
        setEnergyValue(eb.labels[i], v[i]);
      } else {
        setLabelText(eb.labels[i], "--");
      }
    }
  }

  diagPhase("gui.energy");
  AppPage &en = s_pages[PAGE_HEUTE];
  if (en.labels[EN_GEN_VAL]) {
    // Portal "Heute" day counters (all Wh), through the panel's rules rather
    // than through a third copy of them: what "Erzeugt" and "Verbrauch" mean
    // on this device is the driver's to say (see DeviceSemantics), and the day
    // figures have to agree with the energy page for the same day.
    //
    // Self-consumption = consumption minus grid draw, as on the energy page:
    // what the house took over time and did not take from the grid, directly
    // from the strings or from the battery. Counted while discharging, not while
    // charging: what is charged today is consumption tomorrow, and the two days
    // should not tell different stories about the same kilowatt hour.
    const PeriodValues day = rulePeriod(s, 0);
    float gen = day.genWh;         // Erzeugt
    float feed = day.feedWh;       // Eingespeist, als Betrag
    float consumed = day.houseWh;  // Verbrauch
    float gridIn = day.gridDrawWh; // Bezug (grid draw)
    float selfUse = day.ownWh;     // Eigenverbrauch, nie negativ
    // Autarky = self-consumption / consumption, the same as 1 - grid draw /
    // consumption. No consumption means no ratio, and no consumption meter means
    // none at all.
    const bool ownOk = ruleOwnKnown(s);
    float autarkie = consumed > 0.0f ? selfUse / consumed * 100.0f : NAN;
    if (autarkie < 0.0f) autarkie = 0.0f;
    // Self-consumption ratio = self-consumption / (self-consumption + export):
    // of everything the system gave to the house or the grid, how much stayed in
    // the house. Battery charging belongs to neither and must not worsen the
    // ratio. Clamped to [0, 100] because after a device restart the counters run
    // briefly out of phase (hence the bracket in rulePeriod).
    float evb = NAN;
    if (selfUse + feed > 0.0f) {
      evb = selfUse / (selfUse + feed) * 100.0f;
    }
    if (evb > 100.0f) evb = 100.0f;

    if (s.haveData) {
      // Portal "Übersicht" boxes: Erzeugt / Eigenverbrauch / Eingespeist
      // rounded to one decimal, the Verbrauch/Bezug counters to two.
      //
      // A figure whose counter the device does not have stays a dash, and so
      // does everything derived from it: on a device without a house meter
      // "0,00 kWh Verbrauch" would read like a house that uses nothing.
      setText(en.labels[EN_GEN_VAL], "%.1f kWh", gen / 1000.0f);
      if (ownOk) {
        setText(en.labels[EN_SELF_VAL], "%.1f kWh", selfUse / 1000.0f);
      } else {
        setText(en.labels[EN_SELF_VAL], "--");
      }
      setText(en.labels[EN_FEED_VAL], "%.1f kWh", feed / 1000.0f);
      if (s.caps.houseMeter) {
        setText(en.labels[EN_VERB_VAL], "%.2f kWh", consumed / 1000.0f);
      } else {
        setText(en.labels[EN_VERB_VAL], "--");
      }
      if (s.caps.gridMeter) {
        setText(en.labels[EN_BEZU_VAL], "%.2f kWh", gridIn / 1000.0f);
      } else {
        setText(en.labels[EN_BEZU_VAL], "--");
      }
      if (ownOk && autarkie == autarkie) {
        setText(en.labels[EN_AUT_VAL], "%.0f %%", autarkie);
      } else {
        setText(en.labels[EN_AUT_VAL], "--");
      }
      if (ownOk && evb == evb) {
        setText(en.labels[EN_EVB_VAL], "%.0f %%", evb);
      } else {
        setText(en.labels[EN_EVB_VAL], "--");
      }
    } else {
      // Before the first frame of data every value shows "--".
      for (int i = EN_GEN_VAL; i <= EN_EVB_VAL; i += 2) {
        setLabelText(en.labels[i], "--");
      }
    }
  }

  diagPhase("gui.info");
  AppPage &inf = s_pages[PAGE_INFO];
  if (inf.labels[INF_NAME]) {
    // Rows 1+2: device identity, so the page opens with what it is.
    const char *dash = "--";
    setText(inf.labels[INF_NAME], "%s",
            s.deviceName[0] ? s.deviceName : dash);
    setText(inf.labels[INF_SW], "%s",
            s.firmwareVersion[0] ? s.firmwareVersion : dash);
    setText(inf.labels[INF_HOST], "%s", device_host);
    setText(inf.labels[INF_PORT], "%s", device_port);
    setText(inf.labels[INF_LINK], "%s",
            s.connected ? tr(T_D_LINK_UP) : tr(T_D_LINK_DOWN));
    setText(inf.labels[INF_LAST], tr(T_D_LASTDATA_AGO),
            s.lastUpdateMs ? (millis() - s.lastUpdateMs) / 1000 : 0UL);
    setText(inf.labels[INF_UPTIME], "%lu s", millis() / 1000);
    {
      char l1[24], l2[24], l3[24];
      auto fmtKw = [](char *buf, size_t n, float kw) {
        if (!isfinite(kw)) { snprintf(buf, n, "--"); return; }
        const float f = fabsf(kw);
        if (f >= 100000.0f) snprintf(buf, n, "%.0f kW", kw);
        else if (f >= 100.0f) snprintf(buf, n, "%.1f kW", kw);
        else snprintf(buf, n, "%.3f kW", kw);
      };
      fmtKw(l1, sizeof(l1), s.gridW[0] / 1000.0f);
      fmtKw(l2, sizeof(l2), s.gridW[1] / 1000.0f);
      fmtKw(l3, sizeof(l3), s.gridW[2] / 1000.0f);
      char combined[128];
      snprintf(combined, sizeof(combined), "L1 %s  L2 %s  L3 %s", l1, l2, l3);
      for (char *q = combined; *q; ++q) {
        if (*q == '.') *q = ',';
      }
      lv_label_set_text(inf.labels[INF_L1], combined);
    }
    {
      char a[24], b[24], s0[24];
      auto fmtKw = [](char *buf, size_t n, float kw) {
        if (!isfinite(kw)) { snprintf(buf, n, "--"); return; }
        const float f = fabsf(kw);
        if (f >= 100000.0f) snprintf(buf, n, "%.0f kW", kw);
        else if (f >= 100.0f) snprintf(buf, n, "%.1f kW", kw);
        else snprintf(buf, n, "%.3f kW", kw);
      };
      fmtKw(a, sizeof(a), s.genW[0] / 1000.0f);
      fmtKw(b, sizeof(b), s.genW[1] / 1000.0f);
      fmtKw(s0, sizeof(s0), s.extW / 1000.0f);
      char pvBuf[128];
      snprintf(pvBuf, sizeof(pvBuf), "A %s  B %s  S0 %s", a, b, s0);
      for (char *q = pvBuf; *q; ++q) {
        if (*q == '.') *q = ',';
      }
      lv_label_set_text(inf.labels[INF_PV], pvBuf);
    }
    if (s.haveData) {
      setNum(inf.labels[INF_CORE], "%.1f °C", s.coreTemp);
      setNum(inf.labels[INF_HTEMP], "%.1f °C", s.heatSinkTemp);
      setNum(inf.labels[INF_FREQ], "%.2f Hz", s.gridHz[0]);
    }
  }

  AppPage &dev = s_pages[PAGE_DEVICE];
  if (dev.labels[DEV_SOC]) {
    if (s.haveData) {
      setNum(dev.labels[DEV_SOC], "%.0f %%", s.socPct);
      // Battery-centric sign on the Akku page: charging = "+", discharging =
      // "-", the opposite of the Overview flow diagram (discharge feeds the
      // house and reads "+" there). %+ keeps the sign column stable, so A and
      // V stay put when the battery switches between charging/discharging.
      setNum(dev.labels[DEV_BAT], "%+.3f kW  %.1f A  %.1f V",
             -s.batW / 1000.0f, -s.batA, s.batV);
      setNum(dev.labels[DEV_BTEMP], "%.1f °C", s.batteryTemp);

      // Next calibration: the inverter reports a Unix timestamp; turn it
      // into a date plus a day countdown once SNTP has a valid wall clock.
      // The date is written the way this language writes dates
      // (langDateFmt): 24.03.2026 in the German build, 2026-03-24 in the
      // English one - one format for both would put the month where the year
      // stands in English.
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
            setText(dev.labels[DEV_CALIB], tr(T_D_CALIB_OVERDUE), date);
          } else if (days == 0) {
            setText(dev.labels[DEV_CALIB], tr(T_D_CALIB_TODAY), date);
          } else {
            setText(dev.labels[DEV_CALIB], tr(T_D_CALIB_DAYS), date, days);
          }
        } else {
          setText(dev.labels[DEV_CALIB], "%s", date);
        }
      } else {
        setText(dev.labels[DEV_CALIB], "--");
      }

      setNum(dev.labels[DEV_CYCLES], "%.0f", s.batteryCycles);
      setNum(dev.labels[DEV_SOH], "%.1f %%", s.batterySoh);
      if (!s.haveBattery) {
        setLabelText(dev.labels[DEV_BAT_STATUS], tr(T_D_TEND_NOBAT));
      } else {
        // Two elements, two lines: the state on the first, the raw register in
        // brackets on the second ("Balancierung (entlädt)" over "(0x0400)").
        // Both at the row's size - a smaller second line read as a different
        // kind of text - and the break is written into the string instead of a
        // second label, so the row stays one entry. The raw value shown is the
        // one that decided the state: the newer word when it answered, the
        // older one otherwise.
        char tmp[64];
        batstatus::decode(s.batteryStatus, s.batteryStatus2, s.batW, tmp,
                          sizeof(tmp));
        const uint32_t raw =
            s.batteryStatus2 ? s.batteryStatus2 : s.batteryStatus;
        setText(dev.labels[DEV_BAT_STATUS], "%s\n(0x%04lX)", tmp,
                (unsigned long)raw);
      }
    }
  }

  diagPhase("gui.service");
  AppPage &sv = s_pages[PAGE_SERVICE];
  if (sv.labels[SV_ISLAND]) {
    // Island mode in one line: "Island mode: yes/no/--".
    const char *val = s.islandKnown ? tr(s.islandMode ? T_D_YES : T_D_NO) : "--";
    char line[64];
    snprintf(line, sizeof(line), "%s: %s", tr(T_D_SV_HEAD_ISLAND), val);
    setLabelText(sv.labels[SV_ISLAND], line);

    if (!s.haveData) {
      setLabelText(sv.labels[SV_FLT_LIST], "--");
    } else {
      char tmp[512];
      int nFlt = serviceFaultText(s.faultBits, tmp, sizeof(tmp));
      setLabelText(sv.labels[SV_FLT_LIST], nFlt > 0 ? tmp : tr(T_D_NO_FAULTS));
      setTextColor(sv.labels[SV_FLT_LIST], nFlt > 0 ? uiText() : uiOk());
    }
  }

  // SD card log status (1 Hz refresh; the writer module keeps it fresh).
  if (sv.labels[SV_SD]) {
    setLabelText(sv.labels[SV_SD], sdStatusText());
  }

  // Screenshot countdown. Runs here rather than in the button's own callback
  // because the user is expected to leave the Service page before the shot is
  // taken; a 1 s tick is exactly the resolution the countdown needs, so this
  // costs no extra timer.
  if (s_shotDueMs != 0) {
    const int32_t leftMs = (int32_t)(s_shotDueMs - millis());
    if (sv.labels[SV_SHOT]) {
      setText(sv.labels[SV_SHOT], tr(T_D_SHOT_COUNT),
              leftMs > 0 ? (int)(leftMs / 1000) + 1 : 0);
    }
  }

  // Screenshot handoff: the card worker needs over a second for 691 kB (and up
  // to 16 s on a card that fell back to the 400 kHz clock), so the buffer stays
  // allocated until it says it is finished. Only then is it released - freeing it
  // earlier would hand the worker memory that PSRAM has already handed to
  // something else.
  if (s_shotBuf != nullptr && sdTakeShotDone()) {
    heap_caps_free(s_shotBuf);
    s_shotBuf = nullptr;
    if (sv.labels[SV_SHOT]) {
      // "fehlgeschlagen" only when the worker says the file did not make it onto
      // the card whole: an incomplete BMP is deleted rather than kept, so there is
      // nothing to point at, and the log line next to it says how far it got.
      setLabelText(sv.labels[SV_SHOT], sdShotOk() ? tr(T_D_SHOT_SAVED)
                                                 : tr(T_D_SHOT_FAILED));
    }
  }

  // Switched output: the function it follows, and what it is doing right now.
  // Both are read on the same 1 s tick as everything else on this page. The
  // relay's own timings (20 s on-delay, 60 s minimum hold) are much longer, so
  // this refresh exists to show the measured value next to the threshold it is
  // compared against - not to switch anything.
  if (sv.labels[SV_RELAY]) {
    char mode[48];
    relayModeText(mode, sizeof(mode));
    setText(sv.labels[SV_RELAY], "%s", mode);
    serviceRelayLayout();
    serviceRelayState();
  }

  // Web interface: the panel's own address (top left, under the battery status)
  // and the code next to it on the right. Both exist only in normal operation,
  // and both are read on every 1 s tick so the code also shows up directly after
  // a tap without waiting for a page change.
  if (sv.labels[SV_WEB]) {
    if (webRunning()) {
      char ip[20];
      strlcpy(ip, WiFi.localIP().toString().c_str(), sizeof(ip));
      setText(sv.labels[SV_WEB], tr(T_D_IP), ip);
      setText(sv.labels[SV_CODE], tr(T_D_CODE), webCode(nullptr));
    } else if (s_webWasUp) {
      // The server is gone (provisioning started, or the link dropped): clear
      // the code, which is no longer valid for anything.
      setText(sv.labels[SV_WEB], "%s", tr(T_D_NO_NET));
      setText(sv.labels[SV_CODE], "%s", tr(T_D_CODE_EMPTY));
    }
  }
  s_webWasUp = webRunning();

  diagPhase("gui.hist");
  // --- 24 h history: gap summary ---
  if (s_chart) {
    AppPage &gp = s_pages[PAGE_GRAPH];
    if (s_gapCount == 0) {
      setText(gp.labels[GH_GAPS], "");
    } else {
      char g[64];
      if (s_gapCount == 1) {
        snprintf(g, sizeof(g), tr(T_D_GAP_ONE),
                 (unsigned long)((s_gapSeconds + 30) / 60));
      } else {
        snprintf(g, sizeof(g), tr(T_D_GAP_MANY), s_gapCount,
                 (unsigned long)((s_gapSeconds + 30) / 60));
      }
      setText(gp.labels[GH_GAPS], "%s", g);
    }
  }

  // --- 24 h history: seed once from the SD log, then one sample per 5 min ---
  if (s_chart) {
    if (!s_histSeeded) {
      if (s_histSeedStartMs == 0) {
        s_histSeedStartMs = millis();
      }
      const bool graceOver = (millis() - s_histSeedStartMs) >= HIST_SEED_WINDOW_MS;
      static SdHistSample seed[HIST_POINTS];
      if (sdMounted()) {
        // Card in. Ask the worker to scan the log, but only once the log file
        // can actually be named: a mount that succeeds before SNTP (usually
        // within ~2 s) would look for the pre-SNTP uptime file while the
        // writer is about to switch to RCT-YYYYMM.csv. After the grace window
        // we stop caring and take whatever is on the card.
        //
        // The scan is asynchronous: it reads whole CSV files and would freeze
        // this task (and with it the whole GUI) for over a second.
        static bool histAsked = false;
        if (!histAsked) {
          histAsked = true;
          // Request regardless of clock: the worker can read an existing
          // UPT-*.csv or RCT-*.csv; waiting for time often caused "empty until
          // reboot" after a fresh install (SD not present until after boot).
          sdRequestHistory(HIST_POINTS, false);
        }
        const int n = sdTakeHistory(seed, HIST_POINTS);
        if (n >= 0) {
          histAsked = false;
          s_histSeeded = true; // (re)mounts later are ignored on purpose
          if (n > 0) {
            for (int r = 0; r < n; r++) {
              histPush(seed[r].v, seed[r].ts);
            }
            updateChartRange();
            if (s_gapCount > 0) {
              Serial.printf("hist: %d samples restored from SD log, %d gap(s) "
                            "totalling %lu s of missing data\n",
                            n, s_gapCount, (unsigned long)s_gapSeconds);
            } else {
              Serial.printf("hist: %d samples restored from SD log\n", n);
            }
          }
          s_lastHistMs = millis(); // first live sample at the next interval
        } else if (n == -1) {
          // Deferred by worker: ask again on the next tick.
          histAsked = false;
        }
      } else if (graceOver) {
        s_histSeeded = true; // no card in the grace window: start fresh
        Serial.println("hist: no SD log, starting fresh");
        s_lastHistMs = 0; // first live sample immediately
      }
    }
    if (s_histSeeded && s.haveData) {
      uint32_t now = millis();
      if (s_lastHistMs == 0 || now - s_lastHistMs >= HIST_INTERVAL_MS) {
        s_lastHistMs = now;
        float v[HIST_SERIES] = {0.0f};
        // Grid, house, both generators, external yield, battery, state of charge
        // - the six history series in diagram order. The arithmetic lives in
        // Rules.h; the CSV history recomputes the same rule from the differences
        // instead of the counters.
        ruleChartSample(s, s.lastUpdateMs, v);                                     // SOC %
        // Wall clock if it is up, else 0. A 0 timestamp disables gap detection
        // for this sample rather than inventing a time: before SNTP there is
        // nothing to compare against, and millis() restarts every boot anyway.
        const time_t nowT = time(nullptr);
        histPush(v, nowT > 1000000000 ? (uint32_t)nowT : 0u);
        updateChartRange();
      }
    }
  }
  // End of the last section. If a freeze is ever reported from a phase before
  // this one, refreshCb returned and the hang is in what runs after it - that
  // distinction is worth one string, because the two have completely different
  // causes.
  diagPhase("gui.end");
}

// Store one sample in the ring and feed the chart. Ring cursor and the
// chart's per-series cursor advance in lockstep, so replaying restored rows
// through this same call keeps both views identical to a live recording.
// The sample interval is a design constant, but what actually arrives is not:
// the panel can be off, the SD card can be out, the device can stay silent for
// minutes. Those are the gaps this detects, and they are drawn rather than
// hidden - a line interpolated across three missing samples invents data that
// was never measured, which is exactly the failure a history view must not
// have. A gap marker is an empty chart point (LV_CHART_POINT_NONE), so the
// stroke breaks and the reader sees where the recording stopped.
static void histPush(const float v[HIST_SERIES], uint32_t ts) {
  // Gap markers are the unmeasured slots between the previous sample and this
  // one. The threshold absorbs a sample landing a few seconds late, and the
  // missing count is the elapsed time expressed in sample intervals, rounded.
  if (s_lastHistTs != 0 && ts != 0 && ts > s_lastHistTs) {
    const uint32_t dt = ts - s_lastHistTs;
    const uint32_t kIntervalSec = HIST_INTERVAL_MS / 1000;
    if (dt > kIntervalSec + kIntervalSec / 2) {
      int missing = (int)((dt + kIntervalSec / 2) / kIntervalSec) - 1;
      if (missing > 0) {
        // Bound the markers: a card out for a week would otherwise spend the
        // whole ring on markers and evict every real sample in it.
        if (missing > HIST_POINTS) missing = HIST_POINTS;
        for (int m = 0; m < missing; m++) {
          if (s_chart && !s_chartCanvas) {
            for (int i = 0; i < HIST_SERIES; i++) {
              lv_chart_set_next_value(s_chart, s_chartSer[i],
                                      LV_CHART_POINT_NONE);
            }
          }
          s_hist[s_histNext * HIST_SERIES] = 0.0f; // placeholder, unread
          s_histOk[s_histNext] = 0;
          s_histTs[s_histNext] = 0;
          s_histNext = (s_histNext + 1) % HIST_POINTS;
          if (s_histCount < HIST_POINTS) s_histCount++;
        }
        s_gapCount++;
        s_gapSeconds += (uint32_t)missing * kIntervalSec;
      }
    }
  }

  float *dst = &s_hist[s_histNext * HIST_SERIES];
  for (int i = 0; i < HIST_SERIES; i++) {
    dst[i] = v[i];
    if (s_chart && !s_chartCanvas) {
      lv_chart_set_next_value(s_chart, s_chartSer[i], (int32_t)v[i]);
    }
  }
  // The canvas is not a widget any more: its picture is rebuilt by the
  // updateChartRange() call that always follows this, which also has to run
  // because the new sample can move the axis.
  s_histOk[s_histNext] = 1;
  s_histTs[s_histNext] = ts;
  s_histNext = (s_histNext + 1) % HIST_POINTS;
  if (s_histCount < HIST_POINTS) s_histCount++;
  if (ts != 0) s_lastHistTs = ts;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void guiSetup() {
  // Before the first colour is used: the theme is a property of the stored
  // settings, and the panel should come up in the theme it was left in rather
  // than flash the other one on the way.
  themeLaden();
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_bg_color(scr, uiBg(), 0);

  // Status bar.
  lv_obj_t *bar = lv_obj_create(scr);
  lv_obj_set_size(bar, ui().screenW, ui().statusH);
  lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(bar, COL_BAR, 0);
  lv_obj_set_style_border_width(bar, 0, 0);
  // Full-bleed bar: no rounded corners, the rounded edges would only look like
  // an unfinished panel against the screen border.
  lv_obj_set_style_radius(bar, 0, 0);
  lv_obj_set_style_pad_left(bar, 0, 0);
  lv_obj_set_style_pad_right(bar, 0, 0);
  lv_obj_set_style_pad_top(bar, 0, 0);
  lv_obj_set_style_pad_bottom(bar, 0, 0);
  lv_obj_t *title = lv_label_create(bar);
  lv_label_set_text(title, "RCT Power Panel");
  lv_obj_set_style_text_font(title, &lv_font_montserrat_16_uml, 0);
  // White, and not uiText(), for the reason the navigation buttons give: the bar is
  // COL_BAR in both themes, so the text on it must not follow the theme. With uiText()
  // the title came up dark on a bar that stays dark, and nothing said so - a theme
  // switch keeps the colour it booted with, because the walk leaves labels inside the
  // bar alone. It only became visible when the theme survived a restart and the panel
  // actually booted into the light one.
  lv_obj_set_style_text_color(title, FLOW_WHITE, 0);
  lv_obj_align(title, LV_ALIGN_LEFT_MID, 12, 0);
  s_statusLabel = lv_label_create(bar);
  lv_label_set_text(s_statusLabel, "boot");
  lv_obj_set_style_text_font(s_statusLabel, &lv_font_montserrat_16_uml, 0);
  lv_obj_align(s_statusLabel, LV_ALIGN_RIGHT_MID, -12, 0);

  // Splash label shown while provisioning happens (blocking).
  s_splashLabel = lv_label_create(scr);
  lv_label_set_text(s_splashLabel, "Starting ...");
  lv_obj_set_style_text_font(s_splashLabel, &lv_font_montserrat_20_uml, 0);
  lv_obj_set_style_text_color(s_splashLabel, uiText(), 0);
  lv_obj_center(s_splashLabel);
}

void guiSetSplashText(const char *text) {
  if (s_splashLabel) {
    lv_label_set_text(s_splashLabel, text);
    displayLooper();
  }
}

void guiStartApp() {
  // Remove splash.
  if (s_splashLabel) {
    lv_obj_delete(s_splashLabel);
    s_splashLabel = nullptr;
  }

  // Content area (pages live here).
  lv_obj_t *content = lv_obj_create(lv_screen_active());
  lv_obj_set_size(content, ui().screenW, ui().contentH());
  lv_obj_align(content, LV_ALIGN_TOP_MID, 0, ui().statusH);
  lv_obj_set_style_bg_color(content, uiBg(), 0);
  lv_obj_set_style_border_width(content, 0, 0);
  lv_obj_set_style_pad_left(content, 0, 0);
  lv_obj_set_style_pad_right(content, 0, 0);
  lv_obj_set_style_pad_top(content, 0, 0);
  lv_obj_set_style_pad_bottom(content, 0, 0);

  // Pages. One heading per page, drawn centrally at HEAD_Y (see below).
  static const LangId titleIds[PAGE_COUNT] = {
      T_D_HEAD_OVERVIEW, T_D_HEAD_ENERGY,  T_D_HEAD_HEUTE, T_D_HEAD_GRAPH,
      T_D_HEAD_INFO,     T_D_HEAD_BATTERY, T_D_HEAD_SERVICE};
  void (*builders[PAGE_COUNT])(AppPage *) = {
      pageBuildOverview, pageBuildEnergy, pageBuildHeute, pageBuildGraph,
      pageBuildInfo, pageBuildDevice, pageBuildService};
  for (int i = 0; i < PAGE_COUNT; i++) {
    s_pages[i].title = tr(titleIds[i]);
    s_pages[i].labelCount = 0;
    s_pages[i].root = lv_obj_create(content);
    lv_obj_set_size(s_pages[i].root, ui().screenW, ui().contentH());
    lv_obj_set_style_bg_color(s_pages[i].root, uiBg(), 0);
    lv_obj_set_style_border_width(s_pages[i].root, 0, 0);
    lv_obj_set_style_pad_all(s_pages[i].root, 0, 0);
    s_pages[i].build = builders[i];
    for (int k = 0; k < MAX_PAGE_LABELS; k++) {
      s_pages[i].labels[k] = nullptr;
    }
    // Page heading: every page gets the same one at the top left, in the same
    // white as the "RCT Power Panel" text in the title bar, but one weight
    // heavier - the page's own name is the only text on the page that is not a
    // measurement, and at 16 px Medium it read as part of the numbers. Created
    // here rather than per page so the seven pages cannot drift apart again.
    lv_obj_t *head = makeLabel(s_pages[i].root, s_pages[i].title,
                              &lv_font_montserrat_16_uml_bold, uiText());
    lv_obj_set_pos(head, 20, HEAD_Y);
    builders[i](&s_pages[i]);
  }

  // Navigation bar: left | home | right.
  lv_obj_t *nav = lv_obj_create(lv_screen_active());
  lv_obj_set_size(nav, ui().screenW, ui().navH);
  lv_obj_align(nav, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(nav, COL_BAR, 0);
  lv_obj_set_style_border_width(nav, 0, 0);
  lv_obj_set_style_radius(nav, 0, 0); // full-bleed like the status bar
  lv_obj_set_style_pad_left(nav, 6, 0);
  lv_obj_set_style_pad_right(nav, 6, 0);
  lv_obj_set_style_pad_top(nav, 6, 0);
  lv_obj_set_style_pad_bottom(nav, 6, 0);
  lv_obj_set_style_pad_column(nav, 6, 0);
  lv_obj_set_layout(nav, LV_LAYOUT_FLEX);
  lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                        LV_FLEX_ALIGN_CENTER);

  lv_obj_t *bLeft = makeButton(nav, LV_SYMBOL_LEFT, navPrevCb, nullptr);
  lv_obj_t *bHome = makeButton(nav, LV_SYMBOL_HOME, navHomeCb, nullptr);
  lv_obj_t *bRight = makeButton(nav, LV_SYMBOL_RIGHT, navNextCb, nullptr);
  lv_obj_set_flex_grow(bLeft, 1);
  lv_obj_set_flex_grow(bHome, 1);
  lv_obj_set_flex_grow(bRight, 1);
  lv_obj_set_size(bLeft, 140, ui().navH - 12);
  lv_obj_set_size(bHome, 140, ui().navH - 12);
  lv_obj_set_size(bRight, 140, ui().navH - 12);

  // Touch input device (GT911 -> LVGL pointer). Wire must be set up before
  // the read callback starts polling; failure only disables touch - and the
  // backlight, which would then have no way back from "off" (Backlight.h).
  backlightSetWakeable(touchInit());
  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touchReadMarked);

  showPage(PAGE_OVERVIEW);

  // Wi-Fi setup overlay: build hidden; the first refresh tick shows it for
  // the 10 s boot test window (and whenever the provisioning AP is up).
  buildApOverlay();
  s_apTestUntil = millis() + 10000;

  s_refreshTimer = lv_timer_create(refreshCb, 1000, nullptr);
  lv_timer_ready(s_refreshTimer);
}
