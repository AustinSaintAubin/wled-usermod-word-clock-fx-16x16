// SPDX-License-Identifier: MIT
// usermod_word_clock_fx — MIT © Austin St. Aubin
#include "wled.h"
#ifdef ESP8266
  #include <ESP8266HTTPClient.h>
#else
  #include <HTTPClient.h>
#endif

/*
 * Word Clock FX - RGBW matrix word clock as a WLED Effect (English, selectable layouts).
 *
 * Version : 1.10.4
 * Updated : 2026-12-17
 * Author  : Austin St. Aubin <austinsaintaubin@gmail.com>
 * Note    : Developed with AI assistance; validated by building against WLED.
 *
 * Unlike usermod_v2_word_clock (which is a German clock drawn as an OVERLAY in
 * handleOverlayDraw), this usermod registers the word clock as a first-class WLED
 * *Effect* ("Word Clock FX"). That means it can be transitioned/crossfaded,
 * colored, palette-mapped and stored per-preset like any other effect.
 *
 * The effect is 2D: configure the matrix in WLED's LED preferences (set the
 * serpentine/rotation there to match the physical wiring). This code works purely
 * in logical X/Y and never touches raw LED indices. Word layouts are /wcfx-*.json
 * files on the WLED filesystem (add your own via the /edit page); the stock faces
 * (source of truth: the repo's layouts/ folder, embedded at build by tools/gen_layouts.py)
 * are seeded at boot if missing (delete one to restore stock):
 *   - wcfx-16x16-mk3.json (default) — the MK3 face prints BOTH connectors; the
 *     Connector setting picks UNTIL or TO phrasing
 *   - wcfx-16x16-mk1.json exact-minute, the original MK1/MK2 panels
 *   - wcfx-11x10.json "WordClock 2022" (printables.com/model/311949), 5-minute + AM/PM
 * The settings dropdown lists every layout file by its "name" field, with a docs link
 * from its "link" field. The layout draws from the segment's top-left; position it with
 * the segment's 2D bounds. Corner LEDs can count, clockwise, the minutes a 5-minute face
 * can't show.
 *
 * It also has an integrated Open-Meteo weather client (free, no API key) that:
 *   - feeds the outdoor temperature to the WARM/COOL/HOT/COLD words, and
 *   - applies a user-chosen preset when the weather state changes (e.g. a "rain" preset).
 * Temperature can also be pushed via the JSON API ({"WordClockFx":{"temp":N}}).
 */

#define WCFX_VERSION "1.10.4"   // usermod_word_clock_fx

// ---- Layouts --------------------------------------------------------------------
// A layout = grid dimensions + grammar style + a role-tagged word table. A word is a
// horizontal run of letters (top-left cell x,y + length) tagged with the role it plays
// in the sentence. The same role may appear more than once (multi-segment words: every
// entry with the role lights). Roles a layout lacks are silently skipped by the grammar
// engine — that's what lets one engine drive layouts with or without period-of-day,
// AM/PM or temperature words.

typedef uint32_t WcfxRow;   // one mask row, one bit per column
#define WCFX_MAX_W 32
#define WCFX_MAX_H 32
// Ceiling on a layout's word table. Bounds the heap allocation parseLayoutDoc() makes
// from a user-supplied file; the stock faces use 25-57 entries.
#define WCFX_LAYOUT_MAX_WORDS 96
// Arena for parsing one layout file. Sized by the largest stock face, not by feel: the
// 16x16 MK3 files need well over 4k, so a 4096 doc silently fails to load them.
#define WCFX_LAYOUT_DOC_BYTES 8192

enum WcfxRole : uint8_t {
  WR_IT, WR_IS, WR_A, WR_QUARTER, WR_HALF, WR_PAST, WR_TO,
  WR_OCLOCK, WR_MINUTES, WR_AM, WR_PM,
  WR_IN, WR_THE, WR_AT, WR_MORNING, WR_AFTERNOON, WR_EVENING, WR_NIGHT,
  WR_AND, WR_COLD, WR_COOL, WR_WARM, WR_HOT,   // WR_AND = the '&' tile before a temp word
  WR_M1,                    // minute numbers: WR_M1 + (n-1) for n = 1..20
  WR_M20 = WR_M1 + 19,
  WR_M25,                   // optional dedicated TWENTYFIVE tile (else TWENTY + FIVE)
  WR_H1,                    // hours: WR_H1 + (h-1) for h = 1..12
  WR_H12 = WR_H1 + 11,
  WR_MIDNIGHT,              // optional MIDNIGHT tile: replaces "TWELVE" at/around 00:00
  WR_UNTIL,                 // the UNTIL connector; a face may carry it, TO, or both
  WR_COUNT
};

struct WcfxLayoutWord { uint8_t role, x, y, len; };

enum WcfxGrammar : uint8_t {
  WCFX_GRAM_EXACT = 0,  // "IT IS TWENTY ONE MINUTES PAST SEVEN" (exact minute)
  WCFX_GRAM_FIVE  = 1,  // "IT IS TWENTY FIVE PAST SEVEN" (floored to 5-minute steps)
};

struct WcfxLayout {
  uint8_t width, height, grammar, wordCount;
  const WcfxLayoutWord *words;   // PROGMEM for the built-in tables, heap for custom
};

// ---- Stock layouts: layouts/*.json embedded at build, seeded to the FS at boot ---
// The JSON files in the repo's layouts/ folder are the single source of truth.
// layouts/gen_layouts.py (run automatically by PlatformIO via library.json's extraScript)
// embeds every layouts/*.json into layouts/_wcfx_layouts.generated.h as the WCFX_EMBEDDED[]
// array {path,json}; each is written to the filesystem if missing (delete a stock
// file to restore it on reboot). The embedded 16x16 doubles as the guaranteed
// fallback when the selected file is missing or invalid.
#include "layouts/_wcfx_layouts.generated.h"

// The embedded fallback layout: the 16x16 face if present, else the first entry.
static PGM_P wcfxFallbackJson() {
  for (unsigned i = 0; i < sizeof(WCFX_EMBEDDED)/sizeof(WCFX_EMBEDDED[0]); i++)
    if (strcmp(WCFX_EMBEDDED[i].path, WCFX_DEFAULT_LAYOUT_PATH) == 0) return WCFX_EMBEDDED[i].json;
  return WCFX_EMBEDDED[0].json;
}

// Ultimate fallback if even the flash JSON can't parse (OOM): renders background only.
static const WcfxLayout WCFX_LAYOUT_EMPTY = { 16, 16, WCFX_GRAM_EXACT, 0, nullptr };

// Fetch one word from a layout's word table (heap-resident — every layout is parsed
// from JSON into RAM).
static inline WcfxLayoutWord wcfxWordAt(const WcfxLayout &L, uint8_t i) {
  return L.words[i];
}

// Period-of-day display: bit flags, so BOTH is WORDS|AMPM.
enum WcfxPeriodMode : uint8_t {
  WCFX_PERIOD_OFF = 0, WCFX_PERIOD_WORDS = 1, WCFX_PERIOD_AMPM = 2, WCFX_PERIOD_BOTH = 3
};
// "... MINUTES UNTIL EIGHT" vs "... MINUTES TO EIGHT".
enum WcfxConnector : uint8_t { WCFX_CONN_UNTIL = 0, WCFX_CONN_TO = 1 };

// Config/state mirrors maintained by the usermod, read by the (free) effect function.
static uint8_t wcfx_periodMode = WCFX_PERIOD_WORDS;
static uint8_t wcfx_connector  = WCFX_CONN_UNTIL;
static bool    wcfx_showTemp   = false;   // light a temperature word (if the layout has them)
static uint8_t wcfx_tempBand   = 0;       // 0 none, 1 COLD, 2 COOL, 3 WARM, 4 HOT
static const WcfxLayout *wcfx_layout    = &WCFX_LAYOUT_EMPTY;  // active layout
static uint8_t           wcfx_layoutGen = 0;  // bumped on layout change -> effect rebuilds
// Lit-word colour sampled at the four face corners (TL,TR,BL,BR — cbLed[] order), mirrored
// out of the effect each frame so the corner minute dots can match the face. This runs the
// other way (effect -> usermod): handleOverlayDraw has no SEGMENT context, so it can't sample
// the palette itself. White until the effect first renders, so a dot can't come out black.
static uint32_t wcfx_fxCorner[4] = { 0xFFFFFFUL, 0xFFFFFFUL, 0xFFFFFFUL, 0xFFFFFFUL };

// OR one word's cells into the row bitmask (bit x of row y == cell lit).
static inline void wcSet(WcfxRow *mask, const WcfxLayout &L, const WcfxLayoutWord &w) {
  if (w.len == 0 || w.y >= L.height || w.y >= WCFX_MAX_H) return;
  for (uint8_t i = 0; i < w.len && (w.x + i) < L.width && (w.x + i) < WCFX_MAX_W; i++) {
    mask[w.y] |= (WcfxRow)1u << (w.x + i);
  }
}

// Light every table entry carrying this role (repeated roles = multi-segment words).
// Returns whether the layout has the role at all; missing roles are silent no-ops.
static bool wcfxLightRole(WcfxRow *mask, const WcfxLayout &L, uint8_t role) {
  bool hit = false;
  for (uint8_t i = 0; i < L.wordCount; i++) {
    const WcfxLayoutWord w = wcfxWordAt(L, i);
    if (w.role == role) { wcSet(mask, L, w); hit = true; }
  }
  return hit;
}

static inline void wcfxLightHour(WcfxRow *mask, const WcfxLayout &L, int h12) {
  if (h12 >= 1 && h12 <= 12) wcfxLightRole(mask, L, WR_H1 + (h12 - 1));
}

// Light the hour word, substituting MIDNIGHT for TWELVE — but only for the bare
// "IT IS MIDNIGHT" at exactly 00:00. Phrases with minutes must NOT use it: the 16x16
// MIDNIGHT tile sits above MINUTES/PAST/UNTIL on the face, so "... MINUTES UNTIL
// MIDNIGHT" renders out of reading order (bench-reported); those windows say TWELVE.
// Returns true only if MIDNIGHT was lit (so the caller can drop O'CLOCK and the
// period words — "IT IS MIDNIGHT" stands alone).
// Layouts without the tile fall back to the numeric hour (TWELVE), unchanged.
static inline bool wcfxLightHourOrMidnight(WcfxRow *mask, const WcfxLayout &L, int h12, bool isMidnight) {
  if (isMidnight && wcfxLightRole(mask, L, WR_MIDNIGHT)) return true;
  wcfxLightHour(mask, L, h12);
  return false;
}

// Exact-minute grammar: light the spoken minute value (1..30), "<N> MINUTES".
static void wcfxLightMinutesExact(WcfxRow *mask, const WcfxLayout &L, int val) {
  if (val == 15) { wcfxLightRole(mask, L, WR_A); wcfxLightRole(mask, L, WR_QUARTER); return; } // "A QUARTER", no MINUTES word
  if (val == 30) { wcfxLightRole(mask, L, WR_HALF); return; }                                  // no MINUTES word
  if (val <= 20) {
    wcfxLightRole(mask, L, WR_M1 + (val - 1));
  } else { // 21..29 -> TWENTY + ones
    wcfxLightRole(mask, L, WR_M20);
    wcfxLightRole(mask, L, WR_M1 + (val - 21));
  }
  wcfxLightRole(mask, L, WR_MINUTES);
}

// Five-minute grammar: light a value in {5,10,15,20,25,30}.
static void wcfxLightMinutesFive(WcfxRow *mask, const WcfxLayout &L, int val) {
  switch (val) {
    case  5: wcfxLightRole(mask, L, WR_M1 + 4); break;
    case 10: wcfxLightRole(mask, L, WR_M1 + 9); break;
    case 15: wcfxLightRole(mask, L, WR_A); wcfxLightRole(mask, L, WR_QUARTER); break;
    case 20: wcfxLightRole(mask, L, WR_M20); break;
    case 25: if (!wcfxLightRole(mask, L, WR_M25)) {      // dedicated TWENTYFIVE tile, else
               wcfxLightRole(mask, L, WR_M20);           // ... TWENTY + FIVE
               wcfxLightRole(mask, L, WR_M1 + 4);
             } break;
    case 30: wcfxLightRole(mask, L, WR_HALF); break;
  }
}

// Light the chosen connector (UNTIL or TO). A face printing only one of them uses that
// one whatever the setting, so single-connector faces (MK1: UNTIL, 11x10: TO) never go
// blank in the "to the hour" half.
static void wcfxLightConnector(WcfxRow *mask, const WcfxLayout &L) {
  const uint8_t want  = (wcfx_connector == WCFX_CONN_TO) ? WR_TO : WR_UNTIL;
  const uint8_t other = (want == WR_TO) ? WR_UNTIL : WR_TO;
  if (!wcfxLightRole(mask, L, want)) wcfxLightRole(mask, L, other);
}

// IN THE MORNING (00..11, after midnight is morning) / IN THE AFTERNOON (12..16) /
// IN THE EVENING (17..20) / AT NIGHT (21..23). The noun goes first: its connectors only
// light if the face actually has it, so a face can't show a stray "IN THE".
// Returns whether the noun was lit (false = this face has no period word here).
static bool wcfxLightPeriodWords(WcfxRow *mask, const WcfxLayout &L, int h24) {
  const uint8_t noun = (h24 < 12) ? WR_MORNING : (h24 < 17) ? WR_AFTERNOON
                     : (h24 < 21) ? WR_EVENING : WR_NIGHT;
  if (!wcfxLightRole(mask, L, noun)) return false;
  if (noun == WR_NIGHT) { wcfxLightRole(mask, L, WR_AT); }
  else                  { wcfxLightRole(mask, L, WR_IN); wcfxLightRole(mask, L, WR_THE); }
  return true;
}

static inline bool wcfxLightAmPm(WcfxRow *mask, const WcfxLayout &L, int h24) {
  return wcfxLightRole(mask, L, (h24 < 12) ? WR_AM : WR_PM);
}

// Build the full active-letter bitmap from 24h hour and minute.
static void wcfxBuildMask(WcfxRow *mask, const WcfxLayout &L, int h24, int m) {
  for (int y = 0; y < WCFX_MAX_H; y++) mask[y] = 0;

  wcfxLightRole(mask, L, WR_IT);
  wcfxLightRole(mask, L, WR_IS);

  // Five-minute layouts floor to the last 5-minute step (10:04 still reads TEN O'CLOCK);
  // the corner-LED minute dots can show the remainder.
  const bool five = (L.grammar == WCFX_GRAM_FIVE);
  const int  mm   = five ? (m / 5) * 5 : m;

  int h12;
  bool litMidnight = false;
  if (mm == 0) {
    h12 = h24 % 12; if (h12 == 0) h12 = 12;
    litMidnight = wcfxLightHourOrMidnight(mask, L, h12, h24 == 0);
    if (!litMidnight) wcfxLightRole(mask, L, WR_OCLOCK);   // "IT IS MIDNIGHT", no O'CLOCK
  } else if (mm <= 30) {             // ... PAST <this hour>
    h12 = h24 % 12; if (h12 == 0) h12 = 12;
    if (five) wcfxLightMinutesFive(mask, L, mm);
    else      wcfxLightMinutesExact(mask, L, mm);
    wcfxLightRole(mask, L, WR_PAST);
    wcfxLightHour(mask, L, h12);     // ... PAST TWELVE at 00:01..00:30 (never MIDNIGHT: bad tile order)
  } else {                           // ... TO/UNTIL <next hour>
    int hn = (h24 + 1) % 24;
    h12 = hn % 12; if (h12 == 0) h12 = 12;
    if (five) wcfxLightMinutesFive(mask, L, 60 - mm);
    else      wcfxLightMinutesExact(mask, L, 60 - mm);
    wcfxLightConnector(mask, L);
    wcfxLightHour(mask, L, h12);     // ... UNTIL TWELVE at 23:31..23:59 (never MIDNIGHT: bad tile order)
  }

  // Period of day from the real 24h hour; "IT IS MIDNIGHT" stands alone. A single-kind
  // mode falls back to the other kind on faces without it (Words on the 11x10, which has
  // only AM/PM tiles), so the default setting shows *something* on every stock face.
  const uint8_t pmode = wcfx_periodMode;
  if (pmode != WCFX_PERIOD_OFF && !litMidnight) {
    bool w = false, a = false;
    if (pmode & WCFX_PERIOD_WORDS) w = wcfxLightPeriodWords(mask, L, h24);
    if (pmode & WCFX_PERIOD_AMPM)  a = wcfxLightAmPm(mask, L, h24);
    if (pmode == WCFX_PERIOD_WORDS && !w) wcfxLightAmPm(mask, L, h24);
    if (pmode == WCFX_PERIOD_AMPM  && !a) wcfxLightPeriodWords(mask, L, h24);
  }

  if (wcfx_showTemp && wcfx_tempBand >= 1 && wcfx_tempBand <= 4) {
    wcfxLightRole(mask, L, WR_AND);                          // '&' lights whenever a temperature word shows
    wcfxLightRole(mask, L, WR_COLD + (wcfx_tempBand - 1));   // COLD/COOL/WARM/HOT
  }
}

// Per-segment render state (kept in SEGENV.data so the effect is safe on 2+ segments).
struct WCFXRt {
  WcfxRow  cur[WCFX_MAX_H];
  WcfxRow  prev[WCFX_MAX_H];
  uint32_t transStart;
  uint8_t  lastBand;
  uint8_t  lastGen;
};

// ---- The effect ---------------------------------------------------------------
void mode_word_clock_fx(void) {
  // Requires a 2D matrix; fall back to solid color otherwise.
  if (!strip.isMatrix || !SEGMENT.is2D()) { SEGMENT.fill(SEGCOLOR(0)); return; }
  if (!SEGENV.allocateData(sizeof(WCFXRt))) { SEGMENT.fill(SEGCOLOR(0)); return; }
  WCFXRt &rt = *reinterpret_cast<WCFXRt *>(SEGENV.data); // zero-initialised on allocation

  const WcfxLayout &L = *wcfx_layout;
  const int cols = SEG_W;
  const int rows = SEG_H;

  const int h24 = hour(localTime);
  const int m   = minute(localTime);

  // Recompute the letter map only when the minute changes. On a change we keep the
  // previous map and crossfade to the new one over the segment's transition time, so
  // minute-to-minute changes fade in/out like a normal effect transition.
  const uint16_t stamp = (uint16_t)(h24 * 60 + m);
  if (SEGENV.call == 0 || SEGENV.aux0 != stamp || rt.lastBand != wcfx_tempBand || rt.lastGen != wcfx_layoutGen) {
    for (int y = 0; y < WCFX_MAX_H; y++) rt.prev[y] = (SEGENV.call == 0) ? 0 : rt.cur[y];
    wcfxBuildMask(rt.cur, L, h24, m);
    rt.transStart = strip.now;
    SEGENV.aux0 = stamp;
    rt.lastBand = wcfx_tempBand;
    rt.lastGen  = wcfx_layoutGen;
  }

  // Crossfade progress 0..255 driven by the segment/global transition setting.
  const uint16_t dur = strip.getTransition();
  uint8_t prog = 255;
  if (dur > 0) {
    const unsigned long el = strip.now - rt.transStart;
    prog = (el >= dur) ? 255 : (uint8_t)((el * 255) / dur);
  }

  const bool usePalette = SEGMENT.palette;
  const uint8_t bg = SEGMENT.intensity;            // "Background" dim level (0 = off)
  const int span = (cols * rows) > 0 ? (cols * rows) : 1;

  // Mirror the lit-word colour at the four face corners out for the usermod's minute dots,
  // using the same palette index formula as the pixel loop below so a dot matches the face
  // beside it. Without a palette all four collapse to the one segment colour.
  {
    const int cx = (cols > 0) ? cols - 1 : 0, cy = (rows > 0) ? rows - 1 : 0;
    const int idx[4] = { 0, cx, cy * cols, cy * cols + cx };   // TL, TR, BL, BR
    for (int i = 0; i < 4; i++)
      wcfx_fxCorner[i] = usePalette
        ? SEGMENT.color_from_palette((uint16_t)(idx[i] * 255 / span), true, false, 0)
        : SEGCOLOR(0);
  }

  // The layout draws from the segment's top-left; frame it with the segment's 2D bounds.
  for (int y = 0; y < rows; y++) {
    const WcfxRow curRow  = (y < WCFX_MAX_H) ? rt.cur[y]  : 0;
    const WcfxRow prevRow = (y < WCFX_MAX_H) ? rt.prev[y] : 0;
    for (int x = 0; x < cols; x++) {
      const bool nowOn = (x < WCFX_MAX_W) && (curRow  & ((WcfxRow)1u << x));
      const bool wasOn = (x < WCFX_MAX_W) && (prevRow & ((WcfxRow)1u << x));
      uint32_t base = usePalette
        ? SEGMENT.color_from_palette((uint16_t)((x + y * cols) * 255 / span), true, false, 0)
        : SEGCOLOR(0);
      const uint32_t bgCol = bg ? color_fade(base, bg >> 2, true) : 0; // background ~1/4 brightness
      const uint32_t from = wasOn ? base : bgCol;
      const uint32_t to   = nowOn ? base : bgCol;
      SEGMENT.setPixelColorXY(x, y, (from == to) ? to : color_blend(from, to, prog));
    }
  }
}

// Effect metadata: name @ <speed(hidden)>,<intensity="Background"> ; color1 ; palette ; 2D ; default ix=0
static const char _data_FX_mode_word_clock_fx[] PROGMEM = "Word Clock FX@,Background;!;!;2;ix=0";

// Weather states (index into preset table / state names). 0 = unknown.
// ICE = freezing rain/drizzle; HAIL = thunderstorm w/ hail; HEAT/WIND derived from
// temperature / wind gusts (Oklahoma: heat waves, hail, ice storms, high wind).
enum WxState : uint8_t {
  WX_UNKNOWN=0, WX_CLEAR, WX_CLOUDS, WX_FOG, WX_DRIZZLE, WX_RAIN, WX_SNOW, WX_THUNDER,
  WX_ICE, WX_HAIL, WX_HEAT, WX_WIND, WX_SEVERE, WX_COUNT
};

// The weather states, in WX_CLEAR..WX_SEVERE order (parallel to preset[WX_CLEAR + i]):
// config key + display name, one row per state. This is the ONLY place the list lives.
// It drives addToConfig, readFromConfig, stateName(), and — emitted as JS by
// appendConfigData — both the settings preset table and its dropdown population. Those
// last two used to be hand-written JS literals, so adding a state meant four edits that
// could silently disagree; now it's one row here.
// The corners in clockwise order, as indices into cbBtn[]/cbLed[] — which are stored
// TL,TR,BL,BR (reading order), so the ring is NOT 0,1,2,3. Used for the dots' default
// sweep and to rotate it to whichever corner dotStart names.
static const uint8_t WCFX_CORNER_CW[4] = { 0, 1, 3, 2 };   // TL -> TR -> BR -> BL

struct WcfxWxState { const char *key; const char *name; };
static const WcfxWxState WCFX_WX[WX_COUNT - WX_CLEAR] = {
  { "presetClear",   "clear"   }, { "presetClouds", "clouds" }, { "presetFog",   "fog"   },
  { "presetDrizzle", "drizzle" }, { "presetRain",   "rain"   }, { "presetSnow",  "snow"  },
  { "presetThunder", "thunder" }, { "presetIce",    "ice"    }, { "presetHail",  "hail"  },
  { "presetHeat",    "heat"    }, { "presetWind",   "wind"   }, { "presetSevere","severe"}
};

// The Open-Meteo request, host + path + query, with %.4f slots for latitude/longitude.
// Written once and used twice: fetchOpenMeteo() prefixes "http://" (this framework build
// has TLS disabled) and the Info page's "view source" link prefixes "https://" (that one
// is opened by the user's browser). Keeping the fields in one place is the point — when
// the two were spelled out separately, adding a `current=` parameter to the request left
// the link claiming the device had asked for something it hadn't.
#define WCFX_OM_QUERY \
  "api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f" \
  "&current=temperature_2m,relative_humidity_2m,weather_code,wind_gusts_10m"

// Why a weather fetch has never succeeded. Surfaced on the Info page (and so in the
// settings status card) — a bare "never" made a wrong Place, a dead DNS and a rejected
// response all look identical.
enum WxErr : uint8_t {
  WXE_NONE = 0, WXE_NOLOC, WXE_GEO, WXE_CONNECT, WXE_HTTP, WXE_JSON, WXE_FIELDS
};

// ---- Usermod: registers the effect, resolves temperature, drives weather/presets --
class WordClockFxUsermod : public Usermod {
  private:
    bool enabled    = true;
    uint8_t periodMode = WCFX_PERIOD_WORDS;   // WcfxPeriodMode
    uint8_t connector  = WCFX_CONN_UNTIL;     // WcfxConnector
    bool everConnected = false;   // first WiFi connect after boot has happened

    // Layout selection: a /wcfx-*.json filename in the FS root (stock faces are seeded).
    // Fixed buffer, not String — see the cross-task note on layoutName below; this one is
    // written by readFromConfig (async_tcp) and read by applyLayout() on the loop task.
    char            layoutFile[64] = WCFX_DEFAULT_LAYOUT_FILE; // from the "default": true layout
    // Double-buffered layout storage. parseLayoutDoc() builds the new face into the
    // inactive slot, then repoints wcfx_layout at it; the previously-active slot's word
    // table is freed only on the NEXT swap, so the publish is a single pointer store and
    // never a torn struct.
    //
    // What makes the deferred free safe is WHERE the swap runs, not how fast swaps
    // arrive. Every caller of applyLayout() now goes through the layoutReloadReq flag
    // below and lands in loop(); UsermodManager::loop() runs on the same task as
    // strip.service() and *before* it, so no render frame can be in flight at that
    // moment. (The earlier design applied layouts straight from the async_tcp task and
    // argued swaps were "seconds apart, user-driven" — the JSON API doesn't enforce
    // that. Two {"reloadLayout":true} POSTs in quick succession produced two swaps
    // inside one frame's lifetime, and the second one freed the table that frame was
    // still walking. It also published wcfx_layout across cores with no barrier.)
    WcfxLayout      layoutSlot[2] = { { 0,0,0,0,nullptr }, { 0,0,0,0,nullptr } };
    WcfxLayoutWord *slotWords[2]  = { nullptr, nullptr };  // heap table backing each slot
    uint8_t         activeSlot    = 0;
    // Deferred work, set from async_tcp (settings save / JSON API), drained in loop().
    // Flags rather than a queue: a burst of requests collapses into one apply.
    bool            layoutReloadReq = false;
    bool            layoutReseedReq = false;
    // Cross-task strings: written by the layout loader on the loop task, read by
    // addToJsonInfo() — which WLED calls from async_tcp (/json/info) *and* from the loop
    // task (the WebSocket/serial push). Fixed buffers rather than String: a String
    // reallocating mid-read hands the reader a freed c_str(). These addresses never move,
    // every write is a bounded snprintf, and the buffers start zeroed, so the worst a
    // racing reader can see is a half-updated value that self-corrects on its next poll.
    // NOTE: ArduinoJson copies a char* but *links* a const char* (adaptString ->
    // store_by_copy vs store_by_address). They are added to the doc from non-const
    // methods, so they decay to char* and are copied. Keep it that way — making one of
    // those methods const would silently turn the copy into a dangling pointer.
    char            layoutName[41]   = {0};   // "name" from the layout file (40 chars + NUL)
    char            layoutLink[96]   = {0};   // "link" (docs URL) from the layout file
    char            layoutStatus[112]= {0};   // parse result (shown on the Info page)
    uint8_t         seedFails = 0;            // stock files that couldn't be written/renamed
    // 255 is addEffect()'s "add failed" return *and* a value Segment::mode can never
    // legally hold (setMode clamps it to < getModeCount()). Keeping it as the
    // unregistered marker is fine, but effectActive() must reject it explicitly rather
    // than lean on that clamp — a WLED-side change to mode's range would otherwise make
    // every segment look like it was running this effect.
    static constexpr uint8_t WCFX_FX_NONE = 255;
    uint8_t         wcfxEffectId = WCFX_FX_NONE;  // from strip.addEffect (gates minute dots)

    // Temperature words. All thresholds/values are in °C (band selection compares °C);
    // tempFahrenheit only changes the Info-page display unit.
    bool  showTemp      = false;
    bool  tempFahrenheit= false;
    float thrColdCool   = 10.0f;  // °C: below this -> COLD
    float thrCoolWarm   = 18.0f;  // °C: below this -> COOL
    float thrWarmHot    = 27.0f;  // °C: below this -> WARM, at/above -> HOT
    float manualTemp    = 20.0f;  // °C: fallback when no live value is available

    // Live temperature (from Open-Meteo or the JSON API); falls back to manualTemp once stale.
    static constexpr unsigned long LIVE_TTL = 30UL * 60UL * 1000UL; // 30 min
    unsigned long lastEval  = 0;
    float         curTemp   = 0.0f;       // last resolved value, °C (Info converts for display)
    float         liveTemp  = 0.0f;       // °C
    bool          liveValid = false;
    unsigned long liveTime  = 0;

    // Weather client (Open-Meteo, plain HTTP). This framework has TLS disabled, so HTTPS
    // sources (e.g. NWS) can't run on-device; push observed data via the JSON API instead.
    bool     fetchWeather    = false;
    bool     useWledLocation = true;
    bool     weatherPresets  = false;
    uint16_t fetchMinutes    = 15;
    // Fixed buffers for the same cross-task reason as layoutName above: written by
    // readFromConfig on async_tcp, read on the loop task by geocode()/useLat()/useLon()
    // and by locationInfo() (which addToJsonInfo reaches from either task).
    char     place[48] = {0};                     // city or ZIP (used when not useWledLocation and set)
    float    latOverride     = 0.0f;
    float    lonOverride     = 0.0f;
    float    heatAbove       = 35.0f;             // °C: temp >= this -> HEAT (clear/cloudy)
    float    windAbove       = 60.0f;             // wind gust (km/h) >= this -> WIND (clear/cloudy)
    float    windGust        = 0.0f;
    bool     haveWind        = false;
    uint8_t  preset[WX_COUNT] = {};               // preset id per state (0 = none)
    uint8_t  wxState         = WX_UNKNOWN;
    uint8_t  lastApplied     = WX_UNKNOWN;
    uint8_t  wxErr           = WXE_NONE;          // why the last/never-successful fetch failed
    int16_t  wxHttpCode      = 0;                 // HTTP status behind WXE_HTTP/WXE_CONNECT
    uint8_t  failStreak      = 0;                 // consecutive failures -> longer retry gap
    bool     firstFetchDone  = false;
    bool     forceFetch      = false;             // "Update now" request
    bool     fetchSoon       = false;             // scheduled shortly after a (re)connect
    unsigned long fetchSoonAt= 0;
    uint8_t  pendingTest     = 0;                 // force-apply this state's preset (test)
    bool     lastTryFailed   = false;             // last fetch failed -> retry sooner
    unsigned long lastFetch  = 0;                 // last attempt
    unsigned long lastOkMs   = 0;                 // last successful weather parse
    bool     everOk          = false;
    static constexpr unsigned long RETRY_MS = 60UL * 1000UL; // retry 1 min after a failure
    float    humidity        = 0.0f;              // % relative humidity
    bool     haveHumidity    = false;
    // Geocoding cache for place -> coordinates.
    float    geoLat = 0.0f, geoLon = 0.0f;
    bool     geoDone = false;
    bool     geoFailed = false;                   // place could not be resolved
    char     geoFor[48] = {0};                    // place string the geo* were resolved for
    unsigned long geoNextTry = 0;                 // earliest retry after a geocode failure
    static constexpr unsigned long GEO_RETRY_MS = 60UL * 60UL * 1000UL; // re-geocode a failed place at most hourly

    // Corner buttons: light a mapped LED while its (native WLED) button is held. Press
    // feedback carries its own colour/level so a press reads distinctly from the dots below.
    bool     cornerLeds = false;
    String   pressColorHex = "FFFFFF";            // RRGGBB or RRGGBBWW
    uint8_t  pressBright = 255;                   // 0-255, WLED convention (255 = as authored)
    uint32_t pressColor = 0xFFFFFFUL;             // parseHexColor(pressColorHex) faded by pressBright
    // Minute dots: corner LEDs count minute % 5 — the minutes a 5-minute layout can't say.
    // Only meaningful on 5-minute grammars (an exact-minute face already shows the minute),
    // so the display is gated to those layouts; default on since that's where it helps.
    bool     minuteDots = true;
    String   cornerColorHex = "FFFFFF";           // dot colour, RRGGBB or RRGGBBWW
    uint8_t  dotBright = 255;
    uint32_t cornerColor = 0xFFFFFFUL;            // parseHexColor(cornerColorHex) faded by dotBright
    // Opt-in: take the running effect's lit-word colour (wcfx_fxCorner) instead of the fixed
    // hex, so the dots follow the face when its colour/palette changes. cornerColorHex stays
    // the fallback for when this is off. Press feedback never does this — a press should read
    // distinctly from the face. Default off so upgrading doesn't change anyone's dots.
    bool     dotUseFx = false;
    // Corner order: Top-Left, Top-Right, Bottom-Left, Bottom-Right (matches readme wiring).
    int8_t   cbBtn[4] = { 1, 2, 3, 4 };           // WLED button index per corner (-1 = off)
    int16_t  cbLed[4] = { 257, 259, 256, 258 };   // LED pixel index per corner (-1 = off)
    // Dots sweep clockwise around the face, not in cbLed[] order. dotSeq is the clockwise
    // ring (as indices into cbBtn[]/cbLed[]) rotated to begin at dotStart, precomputed in
    // readFromConfig so the draw path stays a plain array walk. Default = from Top-Left.
    uint8_t  dotStart  = 0;                       // corner the dots count from (0=TL..3=BR)
    uint8_t  dotSeq[4] = { WCFX_CORNER_CW[0], WCFX_CORNER_CW[1],
                           WCFX_CORNER_CW[2], WCFX_CORNER_CW[3] };
    int      testLed  = -1;                        // settings "Test": light this pixel briefly
    unsigned long testLedUntil = 0;

    static const char _name[];
    static const char _enabled[];
    static const char _periodMode[];
    static const char _connector[];
    static const char _layout[];
    static const char _minuteDots[];
    static const char _showTemp[];
    static const char _fahrenheit[];
    static const char _thrColdCool[];
    static const char _thrCoolWarm[];
    static const char _thrWarmHot[];
    static const char _manualTemp[];
    static const char _fetch[];
    static const char _useWled[];
    static const char _interval[];
    static const char _place[];
    static const char _lat[];
    static const char _lon[];
    static const char _presets[];
    static const char _heatAbove[];
    static const char _windAbove[];
    // Per-state preset keys are in WCFX_WX[] (file scope), not individual statics.

    uint8_t bandFor(float t) const {
      if (!showTemp) return 0;
      if (t < thrColdCool) return 1; // COLD
      if (t < thrCoolWarm) return 2; // COOL
      if (t < thrWarmHot)  return 3; // WARM
      return 4;                      // HOT
    }

    // Reject anything that can't be an outdoor temperature, in °C. NaN and ±inf fail both
    // comparisons, which is the point: a JSON float overflow (e.g. 1e39) reaches here as
    // inf, and inf loses every comparison in bandFor(), pinning the band to HOT for the
    // full 30-minute LIVE_TTL. A non-numeric JSON value coerces to 0.0 and would read as
    // a perfectly plausible 0 °C, so the lower bound matters too.
    static bool saneTempC(float c) { return c > -100.0f && c < 100.0f; }

    // All temperatures are kept in °C internally (thresholds, manualTemp, liveTemp, curTemp);
    // the fahrenheit flag only affects the Info-page display.
    void setTempCelsius(float c) {
      liveTemp = c;
      liveValid = true; liveTime = millis();
    }

    bool wledLocSet() const { return latitude != 0.0f || longitude != 0.0f; }

    // Location precedence: WLED Time-settings coords (if enabled AND actually set) ->
    // geocoded Place -> manual lat/lon. The "is it set" check means a Place still works
    // even with "use WLED location" ticked when WLED's coords are 0,0.
    float useLat() const {
      if (useWledLocation && wledLocSet()) return latitude;
      if (place[0])                        return geoDone ? geoLat : 0.0f;
      return latOverride;
    }
    float useLon() const {
      if (useWledLocation && wledLocSet()) return longitude;
      if (place[0])                        return geoDone ? geoLon : 0.0f;
      return lonOverride;
    }

    static String urlEncode(const String &s) {
      String o; char b[4];
      for (unsigned i = 0; i < s.length(); i++) {
        char c = s[i];
        if (isalnum((unsigned char)c)) o += c;
        else { sprintf(b, "%%%02X", (unsigned char)c); o += b; }
      }
      return o;
    }

    // Resolve place (city or ZIP) -> lat/lon via the Open-Meteo geocoding API.
    // Open-Meteo only matches the bare name, so drop any ", State/Country" qualifier.
    void geocode() {
      strlcpy(geoFor, place, sizeof(geoFor));
      geoDone = false; geoFailed = false;
      String name = place;
      int comma = name.indexOf(',');
      if (comma >= 0) name = name.substring(0, comma);
      name.trim();
      if (!name.length()) { geoFailed = true; wxErr = WXE_GEO; return; }
      WiFiClient client;
      HTTPClient http;
      String url = F("http://geocoding-api.open-meteo.com/v1/search?count=1&name=");
      url += urlEncode(name);
      if (!http.begin(client, url)) { geoFailed = true; wxErr = WXE_CONNECT; return; }
      httpTimeouts(http);                    // cap how long this blocks loop()
      const int code = http.GET();
      if (code == HTTP_CODE_OK) {
        String payload = http.getString();
        StaticJsonDocument<96> filter;
        filter["results"][0]["latitude"]  = true;
        filter["results"][0]["longitude"] = true;
        StaticJsonDocument<256> doc;
        if (!deserializeJson(doc, payload, DeserializationOption::Filter(filter))) {
          JsonVariant la = doc["results"][0]["latitude"];
          JsonVariant lo = doc["results"][0]["longitude"];
          if (!la.isNull() && !lo.isNull()) {
            geoLat = la.as<float>(); geoLon = lo.as<float>();
            geoDone = true;
          }
        }
      }
      http.end();
      if (!geoDone) {
        geoFailed = true; geoNextTry = millis() + GEO_RETRY_MS;
        // Distinguish "the place isn't in their database" from "we never reached it":
        // a 200 that yielded no coordinates is a bad Place, anything else is transport.
        wxErr = (code == HTTP_CODE_OK) ? WXE_GEO : WXE_CONNECT;
        wxHttpCode = (int16_t)code;
      }
    }

    static const char* stateName(uint8_t s) {
      if (s < WX_CLEAR || s >= WX_COUNT) return "--";   // WX_UNKNOWN and anything bogus
      return WCFX_WX[s - WX_CLEAR].name;
    }

    // Short reason for a weather fetch that has never succeeded (Info page).
    static const char* errName(uint8_t e) {
      switch (e) {
        case WXE_NOLOC:   return "no location set";
        case WXE_GEO:     return "place not found";
        case WXE_CONNECT: return "cannot reach server";
        case WXE_HTTP:    return "server error";
        case WXE_JSON:    return "bad response";
        case WXE_FIELDS:  return "missing fields";
        default:          return "no attempt yet";
      }
    }

    // Both HTTP callers run on the render task, so an unresponsive host freezes the LEDs.
    // setTimeout() only bounds each *read*; HTTPClient keeps a separate connect timeout
    // that defaults to 5 s. DNS is the remaining floor — hostByName can block ~14-16 s
    // and is not settable from here — which is why fetch() also backs off after failures.
    static void httpTimeouts(HTTPClient &http) {
      http.setTimeout(2000);
    #ifndef ESP8266
      http.setConnectTimeout(1500);   // ESP8266's HTTPClient has no equivalent
    #endif
    }

    // Map a WMO weather interpretation code to a weather state.
    // Map a WMO weather code -> state. Note WX_SEVERE is intentionally NOT produced here:
    // Open-Meteo has no tornado/warning code, so SEVERE is driven externally (JSON API /
    // Home Assistant alert push, e.g. {"WordClockFx":{"wxtest":12}}).
    static uint8_t codeToState(int c) {
      if (c <= 1)                       return WX_CLEAR;     // 0 clear, 1 mainly clear
      if (c == 2 || c == 3)             return WX_CLOUDS;
      if (c == 45 || c == 48)           return WX_FOG;
      if (c == 56 || c == 57 || c == 66 || c == 67) return WX_ICE; // freezing drizzle/rain
      if (c >= 51 && c <= 55)           return WX_DRIZZLE;
      if ((c >= 61 && c <= 65) || (c >= 80 && c <= 82)) return WX_RAIN;
      if ((c >= 71 && c <= 77) || c == 85 || c == 86)   return WX_SNOW;
      if (c == 96 || c == 99)           return WX_HAIL;     // thunderstorm with hail
      if (c >= 95)                      return WX_THUNDER;   // 95
      return WX_UNKNOWN;
    }

    // Final state: condition code, with HEAT/WIND derived on otherwise calm skies.
    uint8_t computeState(int code, float tempC, float gust) const {
      uint8_t s = codeToState(code);
      if (s == WX_CLEAR || s == WX_CLOUDS) {     // only override on calm-sky conditions
        if (tempC >= heatAbove)      s = WX_HEAT;   // heatAbove in °C
        else if (gust >= windAbove)  s = WX_WIND;   // windAbove in km/h
      }
      return s;
    }

    // "RRGGBB" or "RRGGBBWW" hex (a leading '#' is tolerated) -> packed RGBW. A malformed
    // value falls back to white rather than parsing to 0 (black), which would make the
    // corner LEDs / minute dots look dead with no indication why.
    static uint32_t parseHexColor(const String &s) {
      const char *p = s.c_str();
      if (*p == '#') p++;                  // value pasted from a colour picker
      const size_t len = strlen(p);
      char *end = nullptr;
      const uint32_t v = (uint32_t)strtoul(p, &end, 16);
      if ((len != 6 && len != 8) || end != p + len)
        return RGBW32(255, 255, 255, 0);   // not clean 6/8-digit hex -> white
      if (len == 8) return RGBW32((v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
      return RGBW32((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF, 0);
    }

    // Map a role token from a layout file to a WcfxRole; -1 if unknown.
    // Fixed names are in WcfxRole enum order; mN/hN are numeric.
    static int roleFromToken(const char *t) {
      static const char* const names[] = {
        "it","is","a","quarter","half","past","to","oclock","minutes","am","pm",
        "in","the","at","morning","afternoon","evening","night",
        "and","cold","cool","warm","hot"
      };
      for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); i++)
        if (!strcmp(t, names[i])) return (int)i;
      if (!strcmp(t, "until"))    return WR_UNTIL;
      if (!strcmp(t, "amp"))      return WR_AND;   // legacy token for the '&' tile
      if (!strcmp(t, "midnight")) return WR_MIDNIGHT;
      if ((t[0] == 'm' || t[0] == 'h') && t[1] >= '0' && t[1] <= '9') {
        const int n = atoi(t + 1);
        if (t[0] == 'm') {
          if (n >= 1 && n <= 20) return WR_M1 + (n - 1);
          if (n == 25)           return WR_M25;
        } else if (n >= 1 && n <= 12) return WR_H1 + (n - 1);
      }
      return -1;
    }

    // Set the layout status line (Info page). printf-style into the fixed buffer, so it
    // is always bounded and NUL-terminated; callers pass a PSTR so the text stays in
    // flash. Replaces the String concatenation this used to do — see layoutStatus.
    void setStatus(PGM_P fmt, ...) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf_P(layoutStatus, sizeof(layoutStatus), fmt, ap);
      va_end(ap);
    }

    // Copy src into a fixed buffer, dropping the characters that could break the Info
    // page's innerHTML render — a crafted layout file must not be able to inject markup
    // or script — plus any control characters. Truncation is safe: a clipped value still
    // sits inside its quotes. This is the char* twin of wcfxJsSan() below, which does the
    // same job for the settings-page JS; keep the two character sets in step.
    static void wcfxCopySan(char *dst, size_t n, const char *src) {
      if (!n) return;
      size_t o = 0;
      for (size_t i = 0; src && src[i] && o < n - 1; i++) {
        const char c = src[i];
        if (c == '"' || c == '<' || c == '>' || (uint8_t)c < 0x20) continue;
        dst[o++] = c;
      }
      dst[o] = '\0';
    }

    // Sanitize a string for embedding in the settings-page JS: one weird layout file
    // must not be able to break the whole page (unbalanced quote = all fields render raw).
    static String wcfxJsSan(const String &s, uint8_t maxLen = 128) {
      String o; o.reserve(s.length());
      for (unsigned i = 0; i < s.length() && i < maxLen; i++) {
        const char c = s[i];
        o += (c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>' || (uint8_t)c < 0x20) ? '_' : c;
      }
      return o;
    }
    // One JS array entry: ["file","name","link"], (trailing comma is legal in JS).
    static String wcfxJsEntry(const String &fn, const String &nm, const String &lk) {
      String out = F("[\"");
      out += wcfxJsSan(fn);     out += F("\",\"");
      out += wcfxJsSan(nm, 40); out += F("\",\"");
      out += wcfxJsSan(lk);     out += F("\"],");
      return out;
    }

    // Shared back half of the layout loaders: validate the parsed JSON and swap it in.
    // On success the heap word table replaces the previous one (wcfx_layout is repointed
    // to a safe layout BEFORE the old table is freed — never dangling). On failure the
    // currently active layout is left untouched and layoutStatus carries the error.
    bool parseLayoutDoc(JsonDocument &doc, const char *src) {
      const int w = doc["width"]  | (doc["w"] | 0);   // short keys accepted for compat
      const int h = doc["height"] | (doc["h"] | 0);
      const char *gs = doc["grammar"] | "five";
      uint8_t grammar;
      if      (strcmp(gs, "five")  == 0) grammar = WCFX_GRAM_FIVE;
      else if (strcmp(gs, "exact") == 0) grammar = WCFX_GRAM_EXACT;
      else { setStatus(PSTR("error: grammar must be 'five' or 'exact'")); return false; }
      if (w < 1 || w > WCFX_MAX_W || h < 1 || h > WCFX_MAX_H) {
        setStatus(PSTR("error: width/height out of range (1..%d)"), WCFX_MAX_W);
        return false;
      }
      JsonArray words = doc["words"];
      if (words.isNull() || words.size() < 1 || words.size() > WCFX_LAYOUT_MAX_WORDS) {
        setStatus(PSTR("error: 'words' must be an array of 1..%d entries"), WCFX_LAYOUT_MAX_WORDS);
        return false;
      }

      WcfxLayoutWord *tbl = new (std::nothrow) WcfxLayoutWord[words.size()];
      if (!tbl) { setStatus(PSTR("error: out of memory")); return false; }
      uint8_t n = 0;
      for (JsonVariant v : words) {
        JsonArray e = v.as<JsonArray>();
        const char *tok = e[0] | (const char*)nullptr;
        const int role = tok ? roleFromToken(tok) : -1;
        const int x = e[1] | -1, y = e[2] | -1, len = e[3] | -1;
        if (role < 0 || x < 0 || y < 0 || len < 1 || x + len > w || y >= h) {
          setStatus(PSTR("error: word %u ('%s') invalid"), (unsigned)n, tok ? tok : "?");
          delete[] tbl;
          return false;
        }
        tbl[n++] = { (uint8_t)role, (uint8_t)x, (uint8_t)y, (uint8_t)len };
      }
      // Display name (falls back to the source label) + docs URL. Both render into the
      // Info page via innerHTML, so wcfxCopySan strips the HTML-significant characters;
      // layoutName's buffer size is itself the length cap that keeps it from overflowing
      // the Info panel. The settings-page side is sanitized separately by wcfxJsSan.
      wcfxCopySan(layoutName, sizeof(layoutName), doc["name"] | src);
      wcfxCopySan(layoutLink, sizeof(layoutLink), doc["link"] | "");

      // Publish the new face into the inactive slot, then repoint. The word table that
      // backs the slot we're about to overwrite belonged to the buffer-before-last, and
      // this runs on the render task outside strip.service() (see the layoutSlot[]
      // declaration), so no effect frame references either one — freeing it here is the
      // deferred free. The active slot / wcfx_layout stay valid until the single-pointer
      // publish below, so a half-built face is never observable.
      const uint8_t next = activeSlot ^ 1;
      delete[] slotWords[next];
      slotWords[next]  = tbl;
      layoutSlot[next] = { (uint8_t)w, (uint8_t)h, grammar, n, tbl };
      wcfx_layout = &layoutSlot[next];
      activeSlot  = next;
      setStatus(PSTR("ok: %u words, %dx%d %s"), (unsigned)n, w, h, gs);
      return true;
    }

    // Only the fields the firmware needs enter the parse pool — extra/documentation
    // fields like "letters" (used by the settings-page grid preview, fetched client-side)
    // are filtered out so they never cost device RAM.
    static void fillLayoutFilter(JsonDocument &f) {
      f["name"] = true; f["link"] = true; f["grammar"] = true; f["words"] = true;
      f["width"] = true; f["height"] = true; f["w"] = true; f["h"] = true;
    }

    // Load a layout from a filesystem file (uploaded via WLED's /edit page).
    // The doc is our own arena, never WLED's pinned doc (see WCFX_LAYOUT_DOC_BYTES).
    bool loadLayoutFile(const char *path) {
      File f = WLED_FS.open(path, "r");
      if (!f) { setStatus(PSTR("error: %s not found"), path); return false; }
      StaticJsonDocument<192> filter; fillLayoutFilter(filter);
      DynamicJsonDocument doc(WCFX_LAYOUT_DOC_BYTES);
      const DeserializationError err = deserializeJson(doc, f, DeserializationOption::Filter(filter));
      f.close();
      if (err) { setStatus(PSTR("error: %s"), err.c_str()); return false; }
      return parseLayoutDoc(doc, path);
    }

    // Load one of the embedded stock layouts straight from flash.
    bool loadLayoutFlash(PGM_P json, const char *label) {
      StaticJsonDocument<192> filter; fillLayoutFilter(filter);
      DynamicJsonDocument doc(WCFX_LAYOUT_DOC_BYTES);
      const DeserializationError err = deserializeJson(doc, FPSTR(json), DeserializationOption::Filter(filter));
      if (err) { setStatus(PSTR("error: %s"), err.c_str()); return false; }
      return parseLayoutDoc(doc, label);
    }

    // Seed the stock layout files if missing (user edits are preserved; delete a
    // stock file — or send {"WordClockFx":{"reseedLayouts":true}} — to restore stock).
    // A PARTIAL write is worse than none: exists() would then return true forever, so the
    // truncated file is never re-seeded and every boot silently falls back to the embedded
    // face. Verify the byte count and delete a short write so the next boot retries.
    bool seedLayoutFile(const char *path, PGM_P json, bool force = false) {
      if (!force && WLED_FS.exists(path)) return true;
      File f = WLED_FS.open(path, "w");
      if (!f) { seedFails++; return false; }
      const size_t want = strlen_P(json);
      const size_t got  = f.print(FPSTR(json));
      f.close();
      if (got != want) { WLED_FS.remove(path); seedFails++; return false; }
      return true;
    }
    // Force-rewrite every stock file from the embedded copies (updates propagate;
    // in-place edits to STOCK files are replaced — user-named layouts are untouched).
    // Move a no-longer-stock layout file aside. If a .bak from an earlier retire is
    // already there, this copy is a re-seed of stock (nothing of the user's to keep).
    void retireLayoutFile(const __FlashStringHelper *path, const __FlashStringHelper *bak) {
      if (!WLED_FS.exists(path)) return;
      if (WLED_FS.exists(bak)) { if (!WLED_FS.remove(path)) seedFails++; return; }
      if (!WLED_FS.rename(path, bak)) seedFails++;
    }
    void reseedLayoutFiles() {
      seedFails = 0;
      for (unsigned i = 0; i < sizeof(WCFX_EMBEDDED)/sizeof(WCFX_EMBEDDED[0]); i++)
        seedLayoutFile(WCFX_EMBEDDED[i].path, WCFX_EMBEDDED[i].json, true);
    }
    void seedLayoutFiles() {
      seedFails = 0;
      // Pre-v1.6.0 file migrations (before seeding, so one firmware-managed copy remains):
      // the old default /wcfx-16x16.json IS the MK1 face — carry user edits to its new name.
      // A failed rename leaves the user's edits under the OLD name while a stock copy gets
      // seeded under the new one — their edits look lost but aren't, so say so.
      if (WLED_FS.exists(F("/wcfx-16x16.json")) && !WLED_FS.exists(F("/wcfx-16x16-mk1.json")))
        if (!WLED_FS.rename(F("/wcfx-16x16.json"), F("/wcfx-16x16-mk1.json"))) seedFails++;
      // v1.3.0 kept the custom layout in /wordclock.json; move it into the wcfx- scheme.
      if (WLED_FS.exists(F("/wordclock.json")) && !WLED_FS.exists(F("/wcfx-custom.json")))
        if (!WLED_FS.rename(F("/wordclock.json"), F("/wcfx-custom.json"))) seedFails++;
      // v1.10.1 merged the MK3 -until/-to pair into /wcfx-16x16-mk3.json (the Connector
      // setting now picks the phrasing). Park the old copies as .bak: off the Layout
      // dropdown (it lists *.json only) but any /edit changes survive.
      retireLayoutFile(F("/wcfx-16x16-mk3-until.json"), F("/wcfx-16x16-mk3-until.json.bak"));
      retireLayoutFile(F("/wcfx-16x16-mk3-to.json"),    F("/wcfx-16x16-mk3-to.json.bak"));
      for (unsigned i = 0; i < sizeof(WCFX_EMBEDDED)/sizeof(WCFX_EMBEDDED[0]); i++)
        seedLayoutFile(WCFX_EMBEDDED[i].path, WCFX_EMBEDDED[i].json);
    }

    // Load the selected layout file, falling back to the embedded default face when
    // it's missing/invalid. Only ever called from loop() (via layoutReloadReq) and from
    // setup() — see the layoutSlot[] declaration for why that matters.
    void applyLayout() {
      char path[sizeof(layoutFile) + 1];
      snprintf(path, sizeof(path), "%s%s", layoutFile[0] == '/' ? "" : "/", layoutFile);
      if (!loadLayoutFile(path)) {
        // Keep the real error for the Info page: the fallback load overwrites layoutStatus.
        char err[sizeof(layoutStatus)];
        strlcpy(err, layoutStatus, sizeof(err));
        if (!loadLayoutFlash(wcfxFallbackJson(), "built-in fallback")) wcfx_layout = &WCFX_LAYOUT_EMPTY;
        setStatus(PSTR("%s (using built-in fallback)"), err);
      }
      wcfx_layoutGen++;                    // effect rebuilds (crossfades) on next frame
    }

    // True when any active segment is running the Word Clock FX effect.
    bool effectActive() const {
      if (wcfxEffectId == WCFX_FX_NONE) return false;   // never registered / add failed
      for (unsigned i = 0; i < strip.getSegmentsNum(); i++) {
        const Segment &s = strip.getSegment(i);
        if (s.isActive() && s.mode == wcfxEffectId) return true;
      }
      return false;
    }

    void applyStatePreset() {
      if (!weatherPresets || wxState == WX_UNKNOWN || wxState == lastApplied) return;
      const uint8_t p = preset[wxState];
      lastApplied = wxState;                 // remember even if 0, so we only act on changes
      if (p > 0) applyPreset(p, CALL_MODE_DIRECT_CHANGE);
    }

    bool fetch() {
      const bool needPlace = !(useWledLocation && wledLocSet()) && place[0];
      // (Re)geocode only when the place changed, when it was never attempted, or when a
      // prior failure's hourly backoff has elapsed. Without the backoff a typo'd Place
      // would re-hit the geocoding API every RETRY_MS (60s) forever, since a failure
      // leaves geoDone=false and the weather retry loop calls fetch() every minute.
      if (needPlace) {
        const bool placeChanged = (strcmp(geoFor, place) != 0);
        if (placeChanged || (!geoDone && (!geoFailed || (long)(millis() - geoNextTry) >= 0))) {
          geocode();
          // At most ONE blocking HTTP call per loop() iteration. Each of these owns the
          // render task for as long as DNS + connect + read take, so running them
          // back-to-back doubles the freeze. Hand the weather fetch to the fetchSoon
          // scheduler instead; loop() already gives that path priority.
          fetchSoon = true; fetchSoonAt = millis() + 500;
          return geoDone;
        }
      }
      const float la = useLat(), lo = useLon();
      if (la == 0.0f && lo == 0.0f) { wxErr = WXE_NOLOC; return false; } // not set/unresolved
      bool ok = fetchOpenMeteo(la, lo);
      if (ok) { lastOkMs = millis(); everOk = true; wxErr = WXE_NONE; }
      return ok;
    }

    bool fetchOpenMeteo(float la, float lo) {
      WiFiClient client;                     // plain HTTP (Open-Meteo serves the API on :80)
      HTTPClient http;
      char url[224];
      // Same path+query as the Info page's "view source" link, from one definition, so a
      // change to the requested fields can't leave that link describing a different call.
      // Only the scheme differs, deliberately: this build has TLS disabled, the browser
      // following that link does not.
      snprintf_P(url, sizeof(url), PSTR("http://" WCFX_OM_QUERY), la, lo);
      if (!http.begin(client, url)) { wxErr = WXE_CONNECT; return false; }
      httpTimeouts(http);                    // cap how long this blocks loop()
      bool ok = false;
      const int code = http.GET();
      if (code != HTTP_CODE_OK) {
        wxErr = (code > 0) ? WXE_HTTP : WXE_CONNECT;   // negative = HTTPC_ERROR_*
        wxHttpCode = (int16_t)code;
      } else {
        String payload = http.getString();
        StaticJsonDocument<192> filter;
        filter["current"]["temperature_2m"]      = true;
        filter["current"]["relative_humidity_2m"]= true;
        filter["current"]["weather_code"]        = true;
        filter["current"]["wind_gusts_10m"]      = true;
        StaticJsonDocument<320> doc;
        if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) {
          wxErr = WXE_JSON;
        } else {
          JsonObject cur = doc["current"];
          haveHumidity = false; haveWind = false; // clear; only set true if THIS response carries them
          float tC = NAN;
          JsonVariant t = cur["temperature_2m"];
          // Same sanity gate as the JSON API: a float overflow in the response would
          // otherwise pin the band to HOT for the whole 30-minute LIVE_TTL.
          if (!t.isNull() && saneTempC(t.as<float>())) { tC = t.as<float>(); setTempCelsius(tC); ok = true; }
          JsonVariant h = cur["relative_humidity_2m"];
          if (!h.isNull()) { humidity = h.as<float>(); haveHumidity = true; }
          JsonVariant g = cur["wind_gusts_10m"];
          if (!g.isNull()) { windGust = g.as<float>(); haveWind = true; }
          JsonVariant w = cur["weather_code"];
          if (!w.isNull()) {
            const float tForBands = isnan(tC) ? curTemp : tC; // °C
            wxState = computeState(w.as<int>(), tForBands, haveWind ? windGust : 0.0f);
            applyStatePreset();
            ok = true;
          }
          if (!ok) wxErr = WXE_FIELDS;   // parsed, but carried nothing we can use
        }
      }
      http.end();
      return ok;
    }


  public:
    void setup() override {
      if (enabled) {
        wcfxEffectId = strip.addEffect(255, &mode_word_clock_fx, _data_FX_mode_word_clock_fx);
      }
      wcfx_periodMode = periodMode;
      wcfx_connector  = connector;
      wcfx_showTemp   = showTemp;
      // readFromConfig already ran (pre-seed it falls back to the embedded 16x16);
      // seed the stock files, then load the selected one for real. Clearing the request
      // afterwards drops the one boot's readFromConfig queued — this load supersedes it,
      // and skipping it saves a redundant 8 KB parse on every boot.
      seedLayoutFiles();
      applyLayout();
      layoutReloadReq = false;
    #ifdef WCFX_DEFAULT_TRANSITION_MS
      // Override the boot transition (runs after cfg load), set via build flag in the
      // platformio override, e.g. -D WCFX_DEFAULT_TRANSITION_MS=1800 for 1.8 s.
      transitionDelay = transitionDelayDefault = WCFX_DEFAULT_TRANSITION_MS;
      strip.setTransition(transitionDelay);
    #endif
    }

    // Called whenever WiFi (re)connects (like NTP): fetch weather shortly after. On the
    // FIRST connect after boot, also reset lastApplied so the current weather's preset is
    // applied once; later reconnects refresh data but won't override a manual selection.
    void connected() override {
      if (!enabled) return;
      fetchSoon   = true;
      fetchSoonAt = millis() + 3000; // let the network stack/NTP settle first
      if (!everConnected) { lastApplied = WX_UNKNOWN; everConnected = true; }
    }

    void loop() override {
      // Deferred layout work runs here, ahead of the enabled check, so a face selected
      // while the mod is disabled is still current when it's switched back on. This is
      // the only place a layout swap happens: UsermodManager::loop() shares a task with
      // strip.service() and runs before it, so the swap, the deferred free of the
      // retired word table and the wcfx_layoutGen bump all land outside any render
      // frame. See the layoutSlot[] declaration for why that matters.
      if (layoutReseedReq) { layoutReseedReq = false; reseedLayoutFiles(); }
      if (layoutReloadReq) { layoutReloadReq = false; applyLayout(); }

      if (!enabled) return;
      const unsigned long now = millis();

      // Resolve temperature -> band at most once per second.
      if (now - lastEval >= 1000) {
        lastEval = now;
        const bool fresh = liveValid && (now - liveTime) < LIVE_TTL;
        curTemp = fresh ? liveTemp : manualTemp;
        if (liveValid && !fresh) wxState = WX_UNKNOWN; // stale: don't present old condition as current
        wcfx_tempBand = bandFor(curTemp);
      }

      // Force-apply a weather state's preset for testing (bypasses the change check).
      if (pendingTest) {
        const uint8_t s = pendingTest; pendingTest = 0;
        wxState = s; lastApplied = s; everOk = true;
        if (preset[s] > 0) applyPreset(preset[s], CALL_MODE_DIRECT_CHANGE);
      }

      if (!WLED_CONNECTED) return;

      // "Update now" request (from the settings button / JSON API).
      if (forceFetch) { forceFetch = false; tryFetch(now); return; }

      if (!fetchWeather) return;

      if (fetchSoon) {                              // shortly after a (re)connect
        if ((long)(now - fetchSoonAt) >= 0) { fetchSoon = false; tryFetch(now); }
      } else if (!firstFetchDone) {                 // fallback if connected() never fired
        if ((long)(now - 30000) >= 0) tryFetch(now);
      } else {                                      // periodic; retry sooner after a failure
        if ((long)(now - lastFetch - retryDue()) >= 0) tryFetch(now);
      }
    }

    // One fetch attempt plus the bookkeeping every caller needs. Was written out four
    // times; the copies had already started to differ (one forgot firstFetchDone).
    void tryFetch(unsigned long now) {
      lastTryFailed  = !fetch();
      lastFetch      = now;
      firstFetchDone = true;
      if (lastTryFailed) { if (failStreak < 4) failStreak++; }
      else                 failStreak = 0;
    }

    // How long to wait before the next attempt. After a failure this backs off
    // 1 -> 2 -> 4 -> 8 -> 16 minutes: a dead DNS server costs ~14 s of frozen LEDs per
    // attempt, so retrying every minute leaves the clock visibly stuttering roughly a
    // quarter of the time, while the backed-off worst case is nearer 1.5 %.
    unsigned long retryDue() const {
      if (lastTryFailed) return RETRY_MS << failStreak;
      return (unsigned long)fetchMinutes * 60000UL;
    }

    // Light the mapped corner LED while its native WLED button is held. Runs after all
    // effects, just before show(), so it overrides the corner segment's normal output.
    void handleOverlayDraw() override {
      const uint16_t total = strip.getLengthTotal();
      // Minute dots: corners count minute % 5 (the remainder a 5-minute layout can't
      // say), sweeping clockwise from the dotStart corner (dotSeq) so they read like a
      // clock hand rather than zig-zagging. The corner table's LED indices remap which
      // physical pixel each corner is — they don't change the sequence. Drawn before the
      // button feedback so a held button still overrides its corner. Gated to 5-minute
      // grammars — an exact-minute face already spells out the minute.
      if (minuteDots && enabled && wcfx_layout->grammar == WCFX_GRAM_FIVE && effectActive()) {
        const int dots = minute(localTime) % 5;
        for (int i = 0; i < dots && i < 4; i++) {
          const uint8_t c = dotSeq[i];
          if (cbLed[c] < 0 || cbLed[c] >= (int)total) continue;
          // dotUseFx: the effect's colour at this corner of the face, faded here since
          // dotBright is only pre-baked into cornerColor (the fixed-colour path).
          strip.setPixelColor((uint16_t)cbLed[c],
                              dotUseFx ? color_fade(wcfx_fxCorner[c], dotBright, true) : cornerColor);
        }
      }
      if (cornerLeds) {
        for (int i = 0; i < 4; i++) {
          if (cbBtn[i] < 0 || cbLed[i] < 0 || cbLed[i] >= (int)total) continue;
          if (cbBtn[i] < WLED_MAX_BUTTONS && isButtonPressed((uint8_t)cbBtn[i]))
            strip.setPixelColor((uint16_t)cbLed[i], pressColor);
        }
      }
      // settings "Test" button: light a pixel for a few seconds (works even if disabled).
      // Always full white — it checks wiring/indices, so a dimmed or dark configured
      // colour must not make a correctly-mapped LED look dead.
      if (testLed >= 0 && testLed < (int)total && millis() < testLedUntil)
        strip.setPixelColor((uint16_t)testLed, RGBW32(255, 255, 255, 0));
    }

    // JSON API: {"WordClockFx":{"temp":22.5}} pushes a temperature in °C;
    //           {"WordClockFx":{"update":true}} fetches weather now.
    void readFromJsonState(JsonObject &root) override {
      JsonObject top = root[FPSTR(_name)];
      if (top.isNull()) return;
      float t;
      if (getJsonValue(top[F("temp")], t) && saneTempC(t)) setTempCelsius(t);
      if (top[F("update")].as<bool>()) forceFetch = true;
      int n;
      if (getJsonValue(top[F("wxtest")], n) && n >= 1 && n < WX_COUNT) pendingTest = (uint8_t)n;
      if (getJsonValue(top[F("ledtest")], n) && n >= 0) { testLed = n; testLedUntil = millis() + 3000; }
      // Both are deferred to loop(): applying a layout frees the word table a render
      // frame may be walking, and reseeding writes every stock file to LittleFS — neither
      // belongs on the async_tcp task with an HTTP response still pending.
      if (top[F("reloadLayout")].as<bool>()) layoutReloadReq = true;   // re-read the file, no reboot
      if (top[F("reseedLayouts")].as<bool>()) layoutReseedReq = layoutReloadReq = true;  // restore stock
    }

    void addToJsonInfo(JsonObject &root) override {
      JsonObject user = root[F("u")];
      if (user.isNull()) user = root.createNestedObject(F("u"));
      JsonArray aV = user.createNestedArray(F("Word Clock FX"));
      aV.add(F("v" WCFX_VERSION));
      // A failed effect registration otherwise has no symptom at all: the effect just
      // never appears in the FX list and the minute dots never draw. Say it out loud.
      if (enabled && wcfxEffectId == WCFX_FX_NONE) aV.add(F(" — effect slot unavailable"));

      // Layout row: name as a clickable docs link (Info values render via innerHTML,
      // same mechanism as the weather source link); parse errors show as plain text.
      // These are char buffers, added from a non-const method so ArduinoJson copies
      // rather than links them — see the layoutName declaration.
      JsonArray aLay = user.createNestedArray(F("Word Clock layout"));
      if (strncmp_P(layoutStatus, PSTR("error"), 5) == 0) {
        aLay.add(layoutStatus);
      } else {
        String v = layoutName[0] ? layoutName : layoutStatus;
        if (layoutLink[0])
          v = String(F("<a href=\"")) + layoutLink + F("\" target=\"_blank\">") + v + F("</a>");
        aLay.add(v);
      }
      // Only appears when something actually went wrong; a healthy device shows no row.
      if (seedFails)
        user.createNestedArray(F("Word Clock storage"))
            .add(F("layout file(s) could not be written — check free filesystem space"));

      const bool wx = fetchWeather || everOk;   // also show once a manual fetch has succeeded
      if (!showTemp && !wx) return;
      char buf[40];   // widest use is "never (<reason>)"

      const float shownTemp = tempFahrenheit ? (curTemp * 9.0f / 5.0f + 32.0f) : curTemp;
      snprintf(buf, sizeof(buf), "%.1f", shownTemp);
      JsonArray aT = user.createNestedArray(F("Word Clock temperature"));
      aT.add(buf); aT.add(tempFahrenheit ? F(" °F") : F(" °C"));

      if (wx) {
        if (haveHumidity) {
          snprintf(buf, sizeof(buf), "%.0f", humidity);
          JsonArray aH = user.createNestedArray(F("Word Clock humidity"));
          aH.add(buf); aH.add(F(" %"));
        }
        // Surface the live wind gust so "Wind gust above" can be tuned against a real
        // reading (it drives the WIND weather state but was otherwise invisible).
        if (haveWind) {
          snprintf(buf, sizeof(buf), "%.0f", windGust);
          JsonArray aW = user.createNestedArray(F("Word Clock wind gust"));
          aW.add(buf); aW.add(F(" km/h"));
        }
        const bool fresh = liveValid && (millis() - liveTime) < LIVE_TTL;
        JsonArray aC = user.createNestedArray(F("Word Clock condition"));
        aC.add((everOk && !fresh) ? "stale" : stateName(wxState));

        char loc[72];
        locationInfo(loc, sizeof(loc));
        JsonArray aL = user.createNestedArray(F("Word Clock location"));
        aL.add(loc);

        // Exact Open-Meteo query used (handy for debugging). Render as a short clickable link
        // ("open-meteo.com") so the long URL doesn't overflow the Info panel; the full URL is the
        // href. The settings status panel parses the href back out for its "view source" link.
        const float la = useLat(), lo = useLon();
        if (la != 0.0f || lo != 0.0f) {
          char link[256];
          // https here, http in fetchOpenMeteo() — see WCFX_OM_QUERY. This one is opened
          // by the user's browser, which has TLS; the device build does not.
          snprintf_P(link, sizeof(link),
            PSTR("<a href=\"https://" WCFX_OM_QUERY "\" target=\"_blank\">open-meteo.com</a>"),
            la, lo);
          user.createNestedArray(F("Word Clock source")).add(link);
        }

        JsonArray aU = user.createNestedArray(F("Word Clock updated"));
        // "never" alone left every failure looking identical; name the reason so a bad
        // location reads differently from a DNS/HTTP problem or a rejected response.
        if (!everOk) { snprintf_P(buf, sizeof(buf), PSTR("never (%s)"), errName(wxErr)); aU.add(buf); }
        else {
          const unsigned long s = (millis() - lastOkMs) / 1000UL;
          if (s < 90)        { snprintf(buf, sizeof(buf), "%lus ago", s); aU.add(buf); }
          else               { snprintf(buf, sizeof(buf), "%lum ago", s / 60UL); aU.add(buf); }
        }
      }
    }

    void locationInfo(char *buf, size_t n) {
      if (useWledLocation && wledLocSet()) {
        snprintf(buf, n, "%.4f, %.4f (WLED)", latitude, longitude);
      } else if (place[0]) {
        if (geoDone)        snprintf(buf, n, "%s (%.4f, %.4f)", place, geoLat, geoLon);
        else if (geoFailed) snprintf(buf, n, "'%s' not found", place);
        else                snprintf(buf, n, "geocoding...");
      } else if (latOverride != 0.0f || lonOverride != 0.0f) {
        snprintf(buf, n, "%.4f, %.4f", latOverride, lonOverride);
      } else {
        snprintf(buf, n, "location unset");
      }
    }

    void addToConfig(JsonObject &root) override {
      JsonObject top = root.createNestedObject(FPSTR(_name));
      // Order here = settings render order: Display, Corner buttons, Weather, Location,
      // Weather->Presets, Temperature words.
      top[FPSTR(_enabled)]     = enabled;
      // Layout first: Period of day and Connector depend on what the chosen face prints.
      // char[] decays to char*, which ArduinoJson COPIES (a const char* would be linked
      // by reference instead). Serializes as a JSON string exactly as the String did, so
      // the settings form still renders it as a text field.
      top[FPSTR(_layout)]      = layoutFile;
      top[FPSTR(_periodMode)]  = periodMode;
      top[FPSTR(_connector)]   = connector;
      top[F("cornerLeds")]     = cornerLeds;
      top[F("pressColor")]     = pressColorHex;
      top[F("pressBright")]    = pressBright;
      top[FPSTR(_minuteDots)]  = minuteDots;
      top[F("cornerColor")]    = cornerColorHex;
      top[F("dotBright")]      = dotBright;
      top[F("dotUseFx")]       = dotUseFx;
      top[F("dotStart")]       = dotStart;
      char ck[8];
      for (uint8_t i = 0; i < 4; i++) {
        snprintf(ck, sizeof(ck), "cbBtn%u", (unsigned)i); top[ck] = cbBtn[i];
        snprintf(ck, sizeof(ck), "cbLed%u", (unsigned)i); top[ck] = cbLed[i];
      }
      top[FPSTR(_fetch)]       = fetchWeather;
      top[FPSTR(_interval)]    = fetchMinutes;
      top[FPSTR(_useWled)]     = useWledLocation;
      top[FPSTR(_place)]       = place;
      top[FPSTR(_lat)]         = latOverride;
      top[FPSTR(_lon)]         = lonOverride;
      top[FPSTR(_presets)]     = weatherPresets;
      top[FPSTR(_heatAbove)]   = heatAbove;
      top[FPSTR(_windAbove)]   = windAbove;
      for (uint8_t i = 0; i < WX_COUNT - WX_CLEAR; i++)
        top[WCFX_WX[i].key] = preset[WX_CLEAR + i];
      top[FPSTR(_showTemp)]    = showTemp;
      top[FPSTR(_fahrenheit)]  = tempFahrenheit;
      top[FPSTR(_thrColdCool)] = thrColdCool;
      top[FPSTR(_thrCoolWarm)] = thrCoolWarm;
      top[FPSTR(_thrWarmHot)]  = thrWarmHot;
      top[FPSTR(_manualTemp)]  = manualTemp;
    }

    bool readFromConfig(JsonObject &root) override {
      JsonObject top = root[FPSTR(_name)];
      bool configComplete = !top.isNull();
      configComplete &= getJsonValue(top[FPSTR(_enabled)],     enabled);
      // Pre-v1.10.1 had one showPeriodOfDay bool that lit period words AND AM/PM together;
      // map it to Words (which still shows AM/PM on faces without words) or Off. A missing
      // key leaves configComplete false, so WLED rewrites the config in the new shape.
      if (!getJsonValue(top[FPSTR(_periodMode)], periodMode)) {
        configComplete = false;
        if (!top[F("showPeriodOfDay")].isNull())
          periodMode = top[F("showPeriodOfDay")].as<bool>() ? WCFX_PERIOD_WORDS : WCFX_PERIOD_OFF;
      }
      if (periodMode > WCFX_PERIOD_BOTH) periodMode = WCFX_PERIOD_WORDS;
      const bool haveConnector = getJsonValue(top[FPSTR(_connector)], connector);
      configComplete &= haveConnector;
      if (connector > WCFX_CONN_TO) connector = WCFX_CONN_UNTIL;
      // Layout = filename. v1.3.0 stored an int 0/1/2 — migrate (ArduinoJson stringifies
      // stored ints, so the old 1 reads back as "1"); persisted on the next settings save.
      String ls;
      configComplete &= getJsonValue(top[FPSTR(_layout)],      ls, WCFX_DEFAULT_LAYOUT_FILE);
      if      (ls == F("0")) ls = F(WCFX_DEFAULT_LAYOUT_FILE);
      else if (ls == F("1")) ls = F("wcfx-11x10.json");
      else if (ls == F("2")) ls = F("wcfx-custom.json");           // was /wordclock.json (renamed at boot)
      else if (ls == F("wcfx-16x16.json")) ls = F(WCFX_DEFAULT_LAYOUT_FILE);  // pre-MK3 default
      // Pre-v1.10.1 MK3 pair: the file picked the connector. Carry that choice over once
      // (only when no connector was saved yet), then point at the merged face.
      else if (ls == F("wcfx-16x16-mk3-until.json")) ls = F("wcfx-16x16-mk3.json");
      else if (ls == F("wcfx-16x16-mk3-to.json")) {
        ls = F("wcfx-16x16-mk3.json");
        if (!haveConnector) connector = WCFX_CONN_TO;
      }
      // Re-read the face only when the selection actually changed. The parse is an 8 KB
      // DynamicJsonDocument taken while WLED holds its JSON-buffer lock; doing it on every
      // save meant an unrelated checkbox could, on a double allocation failure, drop the
      // face to WCFX_LAYOUT_EMPTY (dark until reboot). setup() covers boot; the settings
      // page's Reload button / {"reloadLayout":true} covers re-reading an edited file.
      if (ls.length() && ls != layoutFile) {
        strlcpy(layoutFile, ls.c_str(), sizeof(layoutFile));
        layoutReloadReq = true;
      }
      configComplete &= getJsonValue(top[FPSTR(_showTemp)],    showTemp);
      configComplete &= getJsonValue(top[FPSTR(_fahrenheit)],  tempFahrenheit);
      configComplete &= getJsonValue(top[FPSTR(_thrColdCool)], thrColdCool);
      configComplete &= getJsonValue(top[FPSTR(_thrCoolWarm)], thrCoolWarm);
      configComplete &= getJsonValue(top[FPSTR(_thrWarmHot)],  thrWarmHot);
      configComplete &= getJsonValue(top[FPSTR(_manualTemp)],  manualTemp);
      configComplete &= getJsonValue(top[FPSTR(_fetch)],       fetchWeather);
      configComplete &= getJsonValue(top[FPSTR(_useWled)],     useWledLocation);
      configComplete &= getJsonValue(top[FPSTR(_interval)],    fetchMinutes);
      // Seeded from the current value so a config that omits the key leaves it alone,
      // matching getJsonValue's behaviour for the fields around it.
      {
        String ps = place;
        configComplete &= getJsonValue(top[FPSTR(_place)],     ps);
        strlcpy(place, ps.c_str(), sizeof(place));
      }
      configComplete &= getJsonValue(top[FPSTR(_lat)],         latOverride);
      configComplete &= getJsonValue(top[FPSTR(_lon)],         lonOverride);
      if (strcmp(geoFor, place) != 0) geoDone = false; // place changed -> re-geocode next fetch
      configComplete &= getJsonValue(top[FPSTR(_presets)],     weatherPresets);
      configComplete &= getJsonValue(top[FPSTR(_heatAbove)],   heatAbove);
      configComplete &= getJsonValue(top[FPSTR(_windAbove)],   windAbove);
      for (uint8_t i = 0; i < WX_COUNT - WX_CLEAR; i++)
        configComplete &= getJsonValue(top[WCFX_WX[i].key], preset[WX_CLEAR + i]);
      configComplete &= getJsonValue(top[F("cornerLeds")],     cornerLeds);
      configComplete &= getJsonValue(top[F("cornerColor")],    cornerColorHex);
      configComplete &= getJsonValue(top[FPSTR(_minuteDots)],  minuteDots, true);
      // Brightnesses default to 255 (= as authored) so a config written before they existed
      // isn't read back as 0 and blacked out.
      configComplete &= getJsonValue(top[F("pressBright")],    pressBright, 255);
      configComplete &= getJsonValue(top[F("dotBright")],      dotBright,   255);
      configComplete &= getJsonValue(top[F("dotUseFx")],       dotUseFx,    false);
      configComplete &= getJsonValue(top[F("dotStart")],       dotStart,    0);
      // v1.7.0 split the one corner colour in two. Configs written before that carry only
      // "cornerColor" — inherit it so upgrading doesn't flip the press feedback to white.
      if (top[F("pressColor")].isNull()) pressColorHex = cornerColorHex;
      else configComplete &= getJsonValue(top[F("pressColor")], pressColorHex);
      char ck[8];
      for (uint8_t i = 0; i < 4; i++) {
        snprintf(ck, sizeof(ck), "cbBtn%u", (unsigned)i); configComplete &= getJsonValue(top[ck], cbBtn[i]);
        snprintf(ck, sizeof(ck), "cbLed%u", (unsigned)i); configComplete &= getJsonValue(top[ck], cbLed[i]);
      }
      cornerColor = color_fade(parseHexColor(cornerColorHex), dotBright);
      pressColor  = color_fade(parseHexColor(pressColorHex),  pressBright);
      // Rotate the clockwise corner ring so the dots begin at dotStart.
      if (dotStart > 3) dotStart = 0;
      {
        uint8_t off = 0;
        for (uint8_t k = 0; k < 4; k++) if (WCFX_CORNER_CW[k] == dotStart) { off = k; break; }
        for (uint8_t k = 0; k < 4; k++) dotSeq[k] = WCFX_CORNER_CW[(off + k) & 3];
      }
      // Clamp both ends. The upper bound is a full day: at the uint16_t maximum,
      // fetchMinutes * 60000UL is 3.9e9 ms — inside 32 bits, but close enough to the
      // millis() wrap that any later widening of the multiplier would overflow silently.
      if (fetchMinutes < 1)    fetchMinutes = 1;
      if (fetchMinutes > 1440) fetchMinutes = 1440;
      // Keep the temperature bands monotonic (cold <= cool <= warm) so a bad config
      // can't leave a band unreachable. Raise each cut to the one below it.
      if (thrCoolWarm < thrColdCool) thrCoolWarm = thrColdCool;
      if (thrWarmHot  < thrCoolWarm) thrWarmHot  = thrCoolWarm;
      wcfx_periodMode = periodMode;
      wcfx_connector  = connector;
      wcfx_showTemp   = showTemp;
      return configComplete;
    }

    void appendConfigData() {
      // ---- styling ------------------------------------------------------------
      oappend(F("(function(){var s=document.createElement('style');s.innerHTML="
                "'.wcfxh{margin:18px 14px 6px;padding-bottom:2px;font-weight:600;color:#4aa3ff;border-bottom:1px solid #2c2c2c;letter-spacing:.3px}'"
                "+'#wcfxstat,.wcfxcard{background:#101010;border:1px solid #2c2c2c;border-radius:8px;padding:8px 10px;margin:4px 14px;display:block;line-height:1.6}'"
                "+'#um button{cursor:pointer;border-radius:6px;padding:2px 9px}'"
                "+'.wcfxtbl{border-collapse:collapse;margin:4px 14px}'"
                "+'.wcfxtbl th,.wcfxtbl td{padding:3px 12px 3px 0;text-align:left;vertical-align:middle}'"
                "+'.wcfxtbl th{color:#4aa3ff;font-weight:600;border-bottom:1px solid #2c2c2c}'"
                "+'.wcfxtbl select,.wcfxtbl input:not([type=checkbox]){margin:0;vertical-align:middle;height:26px;box-sizing:border-box}'"
                "+'.wcfxtbl input:not([type=checkbox]){width:74px}'"
                // WLED gives text fields an inline width:250px — too wide for a hex colour cell
                "+'.wcfxtbl input[name$=Color]{width:92px!important}'"
                "+'.wcfxtbl input[type=checkbox]{margin:0;vertical-align:middle}'"
                "+'.wcfxtbl button{margin:0;vertical-align:middle}'"
                "+'.wcfxi{font-size:11px;opacity:.6;font-style:normal;margin-left:4px}'"
                "+'.wcfxlnk{margin-left:8px;font-size:13px;color:#4aa3ff;text-decoration:none}'"
                "+'.wcfxlnk:hover{text-decoration:underline}'"
                "+'.wcfxsub{display:block;font-size:11px;line-height:1.4;opacity:.6;margin:4px 14px 2px}'"
                // Block-level so the next field's label can't flow up beside the grid, but
                // fit-content keeps it shrink-wrapped and centred like the old inline-block.
                // (Not display:table — that drops the whitespace-only '\n' row breaks.)
                "+'#wcfxgrid{font-family:monospace;letter-spacing:.8em;line-height:1.45;display:block;width:fit-content;margin:6px auto 12px;white-space:pre}'"
                "+'#wcfxgrid .d{opacity:.3}'"
                ";document.head.appendChild(s);})();"));

      // ---- helpers: section header, relabel, and move fields into a table ------
      oappend(F("wcfxsec=function(fld,t){var a=d.getElementsByName('WordClockFx:'+fld);if(!a.length)return;"
                "var f=a[0],r=f.previousSibling;var h=document.createElement('div');h.className='wcfxh';h.textContent=t;"
                "f.parentNode.insertBefore(h,(r&&r.nodeType===3)?r:f);};"));
      oappend(F("wcfxlbl=function(fld,t){var a=d.getElementsByName('WordClockFx:'+fld);if(!a.length)return;"
                "var r=a[0].previousSibling;if(r&&r.nodeType===3)r.textContent=' '+t+' ';};"));
      // wcfxtbl(headers, rows): rows = [label, [fieldNames...], extra(tr,cells)|null]. Moves the
      // existing inputs into a table; cleans up stray label text/<br>; inserts at first field.
      oappend(F("wcfxtbl=function(hdr,rows){var ok=0;for(var r=0;r<rows.length;r++)if(d.getElementsByName('WordClockFx:'+rows[r][1][0]).length){ok=1;break;}if(!ok)return;"
                "var t=document.createElement('table');t.className='wcfxtbl';var h=document.createElement('tr');"
                "for(var i=0;i<hdr.length;i++){var th=document.createElement('th');th.textContent=hdr[i];h.appendChild(th);}t.appendChild(h);"
                "var anchor=null,kill=[];function mv(td,nm){var e=d.getElementsByName('WordClockFx:'+nm);if(!e.length)return;"
                "var lbl=e[0].previousSibling,af=e[e.length-1].nextSibling;if(!anchor)anchor=(lbl&&lbl.nodeType===3)?lbl:e[0];"
                "var a=[];for(var k=0;k<e.length;k++)a.push(e[k]);for(k=0;k<a.length;k++)td.appendChild(a[k]);"
                "if(lbl&&lbl.nodeType===3)kill.push(lbl);if(af&&af.nodeName==='BR')kill.push(af);}"
                "for(var ri=0;ri<rows.length;ri++){var row=rows[ri];var tr=document.createElement('tr');"
                "var c0=document.createElement('td');c0.textContent=row[0];tr.appendChild(c0);var cells=[];"
                "for(var fi=0;fi<row[1].length;fi++){var td=document.createElement('td');mv(td,row[1][fi]);tr.appendChild(td);cells.push(td);}"
                "if(row[2])row[2](tr,cells);t.appendChild(tr);}"
                "if(anchor&&anchor.parentNode)anchor.parentNode.insertBefore(t,anchor);"
                "for(ri=0;ri<kill.length;ri++)if(kill[ri].parentNode)kill[ri].parentNode.removeChild(kill[ri]);};"));
      // wcfxpost(body): POST a {"WordClockFx":{...}} fragment to the JSON API.
      // wcfxst(html): write into the status card, if it's on the page yet.
      // wcfxbtn(label,onclick): a <button> in a fresh <td>.
      // Each of these was previously spelled out at every call site (the fetch three
      // times, the status-card lookup four); the repetition was most of what made this
      // function long, and every copy was another chance to unbalance a quote.
      oappend(F("wcfxpost=function(b){return fetch('/json/state',{method:'POST',"
                "headers:{'Content-Type':'application/json'},body:'{\"WordClockFx\":'+b+'}'});};"));
      oappend(F("wcfxst=function(h){var e=document.getElementById('wcfxstat');if(e)e.innerHTML=h;};"));
      oappend(F("wcfxbtn=function(t,f){var td=document.createElement('td');var b=document.createElement('button');"
                "b.type='button';b.textContent=t;b.onclick=f;td.appendChild(b);return td;};"));
      // test-cell builders for the tables
      oappend(F("wcfxwxTest=function(s){return function(tr){tr.appendChild(wcfxbtn('Test',function(){"
                "wcfxpost('{\"wxtest\":'+s+'}');}));};};"));
      oappend(F("wcfxledTest=function(tr,cells){var cell=cells[1];tr.appendChild(wcfxbtn('Test',function(){"
                "var ip=cell.querySelector(\"input:not([type='hidden'])\");var v=ip?ip.value:'';if(v==='')return;"
                "wcfxpost('{\"ledtest\":'+v+'}');}));};"));
      // Version badge in the usermod's <h3> heading (WCFX_VERSION via literal concat,
      // so it can never drift). Anchor: first field -> enclosing div.sec -> its h3.
      oappend(F("(function(){var a=d.getElementsByName('WordClockFx:enabled');if(!a.length)return;"
                "var s=a[a.length-1];while(s&&!(s.tagName=='DIV'&&s.className=='sec'))s=s.parentNode;"
                "var h=s?s.querySelector('h3'):null;if(!h)return;"
                "var v=document.createElement('span');v.textContent='v" WCFX_VERSION "';"
                "v.style.cssText='font-size:12px;font-weight:400;opacity:.6;margin-left:8px';"
                "h.appendChild(v);})();"));
      oappend(F("wcfxsec('enabled','Display');wcfxsec('showTemperature','Temperature Words');"
                "wcfxsec('fetchWeather','Weather');wcfxsec('useWledLocation','Location');"
                "wcfxsec('weatherPresets','Weather \\u2192 Presets');"));
      // Labels for the non-tabled fields (tabled fields are labelled by their table rows).
      oappend(F("wcfxlbl('enabled','Enabled');wcfxlbl('periodMode','Period of day');"
                "wcfxlbl('connector','Connector');wcfxlbl('layout','Layout');"
                "wcfxlbl('fetchWeather','Fetch weather');wcfxlbl('fetchMinutes','Every (min)');"
                "wcfxlbl('weatherPresets','Enable presets');wcfxlbl('heatAbove','Heat above (\\u00B0C)');"
                "wcfxlbl('windAbove','Wind gust above (km/h)');"
                "wcfxlbl('dotStart','Dots start at');"));
      oappend(F("wcfxsec('cornerLeds','Corner Buttons & LEDs');"));
      // Layout dropdown: scan the FS root for wcfx-*.json, label each option by the
      // file's "name" field; a docs link (the layout's name, from its "link" field)
      // renders right after the dropdown.
      // Only the [file,name,link] entries are runtime-built (sanitized via wcfxJsEntry);
      // head/tail are fixed literals so the quote-balance risk stays contained.
      oappend(F("(function(){var L=["));
      {
        File dir = WLED_FS.open("/", "r");
        bool selSeen = false; uint8_t cnt = 0;
        for (File f = dir.openNextFile(); f && cnt < 24; f = dir.openNextFile()) {
          String fn = f.name();
          if (fn.startsWith("/")) fn = fn.substring(1);
          if (!fn.startsWith(F("wcfx-")) || !fn.endsWith(F(".json"))) continue;
          StaticJsonDocument<64>  filter; filter["name"] = true; filter["link"] = true;
          StaticJsonDocument<384> doc;    // local docs: no WLED JSON-buffer lock needed
          const DeserializationError e = deserializeJson(doc, f, DeserializationOption::Filter(filter));
          // A file that won't parse can't be a working face. Labelling it beats listing
          // it under its bare filename, which reads exactly like a healthy entry.
          const String nm = e ? (fn + F(" (bad JSON)")) : String(doc["name"] | fn.c_str());
          const String lk = e ? String() : String(doc["link"] | "");
          if (fn == layoutFile) selSeen = true;
          cnt++;
          oappend(wcfxJsEntry(fn, nm, lk).c_str());
        }
        dir.close();
        // Keep a vanished selection visible so saving doesn't silently snap to the
        // first option and rewrite the config.
        if (!selSeen && layoutFile[0])
          oappend(wcfxJsEntry(layoutFile, String(layoutFile) + F(" (missing)"), "").c_str());
      }
      oappend(F("];L.sort(function(a,b){return a[1]<b[1]?-1:a[1]>b[1]?1:0;});"
                "var dd=addDropdown('WordClockFx','layout');if(!dd)return;var m={};"
                "for(var i=0;i<L.length;i++){addOption(dd,L[i][1],L[i][0]);m[L[i][0]]=[L[i][1],L[i][2]];}"
                // docs link: normal-size, link-colored, shows the layout's name + arrow
                "var a=document.createElement('a');a.id='wcfxlink';a.target='_blank';"
                "a.className='wcfxlnk';"
                "dd.parentNode.insertBefore(a,dd.nextSibling);"
                // Below the row (after its <br>): a one-line hint, then the letter-grid
                // preview — fetch the selected file, dim filler letters (cells no word
                // covers); hidden when the file has no "letters" array.
                "var h=document.createElement('span');h.className='wcfxsub';"
                "h.textContent='Upload wcfx-*.json via /edit \\u00B7 delete a stock face to restore it \\u00B7 "
                "position via 2D bounds';"
                "var g=document.createElement('pre');g.id='wcfxgrid';g.className='wcfxcard';"
                "g.style.display='none';var nb=dd.nextSibling;"
                "while(nb&&nb.nodeName!=='BR')nb=nb.nextSibling;"
                "dd.parentNode.insertBefore(h,nb?nb.nextSibling:null);"
                "dd.parentNode.insertBefore(g,h.nextSibling);"
                "var u=function(){var e=m[dd.value]||['',''];"
                "a.style.display=e[1]?'':'none';a.href=e[1];a.textContent=e[0]+' \\u2197';"
                "fetch('/'+dd.value).then(function(r){return r.json();}).then(function(j){"
                "if(!j.letters||!j.words){g.style.display='none';return;}"
                "var c={};for(var i=0;i<j.words.length;i++){var w=j.words[i];"
                "for(var k=0;k<w[3];k++)c[w[2]*64+w[1]+k]=1;}"
                "g.innerHTML='';g.style.display='';"
                "for(var y=0;y<j.letters.length;y++){var rw=''+j.letters[y];"
                "for(var x=0;x<rw.length;x++){var s=document.createElement('span');"
                "s.textContent=rw.charAt(x);if(!c[y*64+x])s.className='d';g.appendChild(s);}"
                "g.appendChild(document.createTextNode('\\n'));}"
                "}).catch(function(){g.style.display='none';});};"
                "dd.addEventListener('change',u);u();})();"));
      // ---- tables -------------------------------------------------------------
      oappend(F("wcfxtbl(['Setting','Value'],[['Show temperature words',['showTemperature']],"
                "['Use \\u00B0F (display only)',['fahrenheit']],['Cold below (\\u00B0C)',['coldBelow']],"
                "['Cool below (\\u00B0C)',['coolBelow']],['Warm below (\\u00B0C)',['warmBelow']],"
                "['Manual temp (\\u00B0C)',['manualTemp']]]);"));
      oappend(F("wcfxtbl(['Setting','Value'],[['Use WLED location',['useWledLocation']],"
                "['Place (city/ZIP)',['place']],['Latitude',['latitude']],['Longitude',['longitude']]]);"));
      // The weather states come from WCFX_WX (the one C++ table), not a JS literal: the
      // key list and the labels used to be written out here AND again for the dropdown
      // population below, so a new state meant four edits that could disagree. Emitted as
      // ["key","name"] pairs, title-cased in JS for display.
      oappend(F("wcfxWX=["));
      for (uint8_t i = 0; i < WX_COUNT - WX_CLEAR; i++) {
        oappend(F("[\""));
        oappend(WCFX_WX[i].key);
        oappend(F("\",\""));
        oappend(WCFX_WX[i].name);
        oappend(F("\"],"));
      }
      oappend(F("];"));
      oappend(F("wcfxCap=function(s){return s.charAt(0).toUpperCase()+s.slice(1);};"));
      oappend(F("(function(){var rows=[];for(var i=0;i<wcfxWX.length;i++)"
                "rows.push([wcfxCap(wcfxWX[i][1]),[wcfxWX[i][0]],wcfxwxTest(i+1)]);"
                "wcfxtbl(['Weather','Preset','Test'],rows);})();"));
      // Corner section: one row per feature (press feedback / minute dots), each with its
      // own colour + brightness, then the per-corner button/LED mapping. The empty field name
      // gives the press row an empty cell under 'Use FX color' (mv() no-ops on no match), so
      // the table stays rectangular — that option is dots-only.
      oappend(F("wcfxtbl(['Feature','On','Color (hex)','Bright (0-255)','Use FX color'],["
                "['Light LED on press',['cornerLeds','pressColor','pressBright','']],"
                "['Minute dots',['minuteDots','cornerColor','dotBright','dotUseFx']]]);"));
      // The dots' fixed colour is inert while 'Use FX color' is on — dim it to say so. Never
      // disable the input: WLED's settings form skips disabled fields, which would drop
      // cornerColor from the saved config. Each field can have a hidden companion input of the
      // same name, so filter by type rather than trusting [0].
      oappend(F("(function(){var b=null,c=null,a=d.getElementsByName('WordClockFx:dotUseFx');"
                "for(var i=0;i<a.length;i++)if(a[i].type==='checkbox')b=a[i];"
                "a=d.getElementsByName('WordClockFx:cornerColor');"
                "for(i=0;i<a.length;i++)if(a[i].type!=='hidden')c=a[i];"
                "if(!b||!c)return;var u=function(){c.style.opacity=b.checked?'.4':'';};"
                "b.addEventListener('change',u);u();})();"));
      // One corner-name list for both the 'Dots start at' dropdown and the mapping table
      // (they're indexed the same way: cbBtn/cbLed are stored in this reading order).
      oappend(F("wcfxCR=['Top-Left','Top-Right','Bottom-Left','Bottom-Right'];"));
      oappend(F("(function(){var dd=addDropdown('WordClockFx','dotStart');if(!dd)return;"
                "for(var i=0;i<4;i++)addOption(dd,wcfxCR[i],i);})();"));
      // Option values are the WcfxPeriodMode / WcfxConnector enum values.
      oappend(F("(function(){var dd=addDropdown('WordClockFx','periodMode');if(!dd)return;"
                "var o=['Off','Words','AM/PM','Both'];for(var i=0;i<4;i++)addOption(dd,o[i],i);})();"
                "(function(){var dd=addDropdown('WordClockFx','connector');if(!dd)return;"
                "addOption(dd,'Until',0);addOption(dd,'To',1);})();"));
      oappend(F("(function(){var rows=[];for(var i=0;i<wcfxCR.length;i++)"
                "rows.push([wcfxCR[i],['cbBtn'+i,'cbLed'+i],wcfxledTest]);"
                "wcfxtbl(['Corner','Button','LED','Test'],rows);})();"));
      // ---- field help (after tables so it lands inside the value cells) --------
      // One [field, html] table instead of eight near-identical addInfo calls, each of
      // which repeated the <i class='wcfxi'> wrapper.
      oappend(F("(function(){var H=["
                "['enabled','reboot to apply'],"
                "['periodMode','Words = IN THE MORNING\\u2026; falls back if the face lacks it'],"
                "['connector','\\u2026 UNTIL EIGHT or \\u2026 TO EIGHT'],"
                "['useWledLocation','else use Place / lat-lon'],"
                "['place','city or ZIP'],"
                "['longitude','<a href=\\'https://www.latlong.net\\' target=\\'_blank\\'>find lat/lon</a>'],"
                "['dotStart','dots fill clockwise from this corner; 5-minute layouts only'],"
                "['dotUseFx','match the clock face']];"
                "for(var i=0;i<H.length;i++)addInfo('WordClockFx:'+H[i][0],1,"
                "\"<i class='wcfxi'>\"+H[i][1]+\"</i>\");})();"));
      // The Layout row carries a Reload button. Saving the settings re-reads the layout file
      // only when the selection changes, so this is the way to pick up an edit made through
      // /edit. addInfo() inserts right after the dropdown, so it lands before the docs link.
      oappend(F("wcfxreload=function(){var b=document.getElementById('wcfxrl');if(b)b.textContent='...';"
                "wcfxpost('{\"reloadLayout\":true}').then(function(){"
                "if(b)b.textContent='Reloaded';setTimeout(function(){if(b)b.textContent='Reload';},1500);"
                "}).catch(function(){if(b)b.textContent='Failed';});};"));
      oappend(F("addInfo('WordClockFx:layout', 1, \"&nbsp;<button type='button' id='wcfxrl' "
                "onclick='wcfxreload()'>Reload</button>\");"));

      // ---- live status panel + "Update now" -----------------------------------
      oappend(F("addInfo('WordClockFx:fetchWeather', 1, \"<div id='wcfxstat'>loading current weather...</div>"
                "<div class='wcfxi' style='margin:2px 14px 3px'>Weather data by "
                "<a href='https://open-meteo.com' target='_blank'>open-meteo.com</a><span id='wcfxsrc'></span></div>\");"));
      // The card+attribution are injected between the 'Fetch weather' checkbox and its trailing
      // <br> (WLED renders each field as 'label <input> ... <br>'). Drop that now-empty <br> so the
      // 'Every (min)' row sits snug under the attribution instead of after a blank line.
      oappend(F("(function(){var c=document.getElementById('wcfxstat');if(!c)return;"
                "for(var n=c.nextSibling;n;n=n.nextSibling){if(n.nodeName==='BR'){n.parentNode.removeChild(n);break;}}})();"));
      oappend(F("wcfxrefresh=function(){fetch('/json/info').then(function(r){return r.json();}).then(function(j){"
                "var u=(j&&j.u)||{};function g(k){var a=u[k];return a?(Array.isArray(a)?a.join(''):a):'-';}"
                "var src=g('Word Clock source');"
                "wcfxst('&#127777;&#65039; '+g('Word Clock temperature')+' &nbsp; &#128167; '+g('Word Clock humidity')+"
                "' &nbsp; &#128168; '+g('Word Clock wind gust')+"
                "' &nbsp; '+g('Word Clock condition')+'<br>&#128205; '+g('Word Clock location')+"
                "' &nbsp; &#128260; '+g('Word Clock updated'));"
                "var sp=document.getElementById('wcfxsrc');if(sp){var hm=(src!=='-')?src.match(/href=\"([^\"]+)\"/):null;"
                "sp.innerHTML=hm?(' &middot; <a href=\"'+hm[1]+'\" target=\"_blank\">view source</a>'):'';}"
                "}).catch(function(){wcfxst('(status unavailable)');});};"));
      oappend(F("wcfxupd=function(){wcfxst('Updating...');wcfxpost('{\"update\":true}')"
                ".then(function(){setTimeout(wcfxrefresh,3000);setTimeout(wcfxrefresh,7000);})"
                ".catch(function(){wcfxst('request failed');});};"));
      oappend(F("addInfo('WordClockFx:fetchMinutes', 1, \"&nbsp;<button type='button' onclick='wcfxupd()'>Update now</button>\");"));
      oappend(F("setTimeout(wcfxrefresh,300);"));

      // ---- per-state preset dropdowns (populated from /presets.json) -----------
      // Keys come from wcfxWX (emitted above from the C++ table), not a second literal list.
      oappend(F("(function(){function f(j){"
                "for(var i=0;i<wcfxWX.length;i++){var dd=addDropdown('WordClockFx',wcfxWX[i][0]);"
                "if(!dd)continue;addOption(dd,'None',0);"
                "for(var p of Object.entries(j)){if(p[0]==='0')continue;var n=(p[1]&&p[1].n)?p[1].n:('Preset '+p[0]);addOption(dd,p[0]+': '+n,p[0]);}}}"
                "fetch('/presets.json').then(function(r){return r.json();}).then(f).catch(function(){});})();"));

    }

    // No getId() override: this usermod needs no unique id (it isn't detected by other
    // usermods and exchanges no um_data), so it keeps USERMOD_ID_UNSPECIFIED and avoids
    // touching wled00/const.h. See the note at the USERMOD_ID list in const.h.
};

const char WordClockFxUsermod::_name[]        PROGMEM = "WordClockFx";
const char WordClockFxUsermod::_enabled[]     PROGMEM = "enabled";
const char WordClockFxUsermod::_periodMode[]  PROGMEM = "periodMode";
const char WordClockFxUsermod::_connector[]   PROGMEM = "connector";
const char WordClockFxUsermod::_layout[]      PROGMEM = "layout";
const char WordClockFxUsermod::_minuteDots[]  PROGMEM = "minuteDots";
const char WordClockFxUsermod::_showTemp[]    PROGMEM = "showTemperature";
const char WordClockFxUsermod::_fahrenheit[]  PROGMEM = "fahrenheit";
const char WordClockFxUsermod::_thrColdCool[] PROGMEM = "coldBelow";
const char WordClockFxUsermod::_thrCoolWarm[] PROGMEM = "coolBelow";
const char WordClockFxUsermod::_thrWarmHot[]  PROGMEM = "warmBelow";
const char WordClockFxUsermod::_manualTemp[]  PROGMEM = "manualTemp";
const char WordClockFxUsermod::_fetch[]       PROGMEM = "fetchWeather";
const char WordClockFxUsermod::_useWled[]     PROGMEM = "useWledLocation";
const char WordClockFxUsermod::_interval[]    PROGMEM = "fetchMinutes";
const char WordClockFxUsermod::_place[]       PROGMEM = "place";
const char WordClockFxUsermod::_lat[]         PROGMEM = "latitude";
const char WordClockFxUsermod::_lon[]         PROGMEM = "longitude";
const char WordClockFxUsermod::_presets[]     PROGMEM = "weatherPresets";
const char WordClockFxUsermod::_heatAbove[]   PROGMEM = "heatAbove";
const char WordClockFxUsermod::_windAbove[]   PROGMEM = "windAbove";
// Per-state preset keys live in WCFX_WX[] (file scope, near the WxState enum).

static WordClockFxUsermod usermod_word_clock_fx;
REGISTER_USERMOD(usermod_word_clock_fx);
