# Agent working notes — Word Clock FX (WLED usermod)

Operational knowledge for AI agents / contributors working in this repo. End-user docs
(features, grammar, pinout, install) live in [readme.md](readme.md) — don't duplicate them here.

## What this is

An **out-of-tree WLED community usermod**: a first-class WLED Effect ("Word Clock FX") for
RGBW matrix word clocks. Layouts are `/wcfx-*.json` files on the WLED FS (stock faces
seeded at boot: 16×16 MK3 (default; prints both UNTIL and TO, the `connector` setting
picks one — role `until` is its own `WR_UNTIL`, no longer an alias of `to`) plus 16×16 MK1
and the 11×10 "WordClock 2022"; users add their own via `/edit`),
selected by a settings dropdown built from a FS scan. Plus period-of-day words / AM-PM
(`periodMode` setting: Off/Words/AM-PM/Both bit flags, single-kind modes fall back to the
other kind on faces without it) and
temperature words, an optional Open-Meteo weather client (weather → preset switching),
corner-button → LED feedback and corner-LED minute dots. **All code lives in one file:
`usermod_word_clock_fx.cpp`** (~1650 lines). MIT licensed.

It is *not* part of the WLED tree — WLED maintainers asked for it out-of-tree
(wled/WLED#5708, closed). It's listed in the WLED community-usermods index (wled/WLED-Docs#336).
Demo: https://youtu.be/wZmo6SdLq88. Sibling mod using the same pattern:
`AustinSaintAubin/wled-usermod-sensors-i2c`.

## Key identifiers — DO NOT rename

Renaming any of these breaks users' saved configs or the WLED loader:

| Identifier | Value |
|---|---|
| C++ class | `WordClockFxUsermod` |
| Config/JSON key | `WordClockFx` |
| Effect name | `Word Clock FX` |
| Code prefixes | `WCFX_` / `wcfx` (macros, globals, JS helpers, CSS classes) |
| `library.json` name | `wled-usermod-word-clock-fx-16x16` — must keep the `wled-` prefix **and** match the repo name (WLED's `load_usermods.py` auto-recognition) |

`library.json` must keep `"build": { "libArchive": false }` or `REGISTER_USERMOD()` won't link.

## How it's consumed / how to build

There is **no standalone build** — the mod compiles inside a WLED checkout. WLED pulls it via a
git URL in `custom_usermods`:

```ini
custom_usermods = https://github.com/AustinSaintAubin/wled-usermod-word-clock-fx-16x16.git#main
```

Building requires a **local WLED checkout**, assumed below at `../WLED` (a sibling of this
repo) — adjust paths if yours lives elsewhere. The WLED checkout's `platformio_override.ini`
(gitignored, so it may not exist yet) holds the build env: if missing, create it from
[examples/platformio_override.sample.ini](examples/platformio_override.sample.ini) (copy to the
WLED repo root as `platformio_override.ini`), which defines envs `esp32dev_wordclock_16x16` and
`esp32dev_wordclock_16x16_ota`.

### Build & verify loop (do this for every code change)

`pio` is the PlatformIO CLI (a VSCode PlatformIO install puts it at `~/.platformio/penv/bin/pio`).
The `-d` flag points it at the WLED checkout so the commands work from any directory.

1. In `../WLED/platformio_override.ini`, point `custom_usermods` at your **local checkout**
   instead of the git URL: comment out the
   `https://github.com/AustinSaintAubin/wled-usermod-word-clock-fx-16x16.git#main` line and
   enable (or add) this one in the same multiline block — `symlink://` requires an **absolute**
   path:
   `symlink:///absolute/path/to/wled-usermod-word-clock-fx-16x16`
2. Build: `pio run -d ../WLED -e esp32dev_wordclock_16x16`
   - Success = `[SUCCESS]`, ~83% flash, and the mod named in
     `INFO: Code from usermod libraries found in binary: … wled-usermod-word-clock-fx-16x16`.
3. **Restore the git-URL line** (and re-comment the symlink) in the override before finishing.
4. A clean compile does **not** prove the settings UI works (see "Settings-UI quirks" below) —
   if you touched `appendConfigData()`, the user must load the usermod settings page in a
   browser to confirm.

If the existing `platformio_override.ini` is unrecognizable, don't guess — rebuild a minimal one
from the sample above, or ask the user.

### Tests

Three checks, none needing hardware or a WLED checkout. CI (`.github/workflows/validate.yml`)
runs all three on push/PR; run them locally before any release.

| Command | What it proves |
|---|---|
| `python3 tools/gen_layouts.py` | every `layouts/*.json` is structurally valid; regenerates the embedded header |
| `python3 tools/wcfx_validate_run.py` | C1–C4 over all 1,440 minutes for every face with a `letters` grid (both grammars) |
| `python3 tools/test_grammar.py` | the **real** `wcfxBuildMask()`, compiled for the host, agrees with the Python model in `wcfx_validate.py` across 1,440 min × 4 period modes × 2 connectors × 2 temperature bands |
| `python3 tools/check_settings_js.py` | the JS `appendConfigData()` emits actually **parses** (reconstructs the payload from the `oappend` literals, runs it through `node --check`) |

`test_grammar.py` slices the grammar section out of the cpp between the `// ---- Layouts ---`
and `// Per-segment render state` markers plus `roleFromToken()` — **if you move or rename
those, the test says so rather than silently passing.** It prefers a local `g++` and falls back
to `podman run docker.io/library/gcc:14` (this workstation has no g++, so podman is the normal
path). Without either it SKIPs loudly.

That parity test is the reason `wcfx_validate.py` can be trusted: it re-implements the grammar,
so before this existed a C++ grammar change left the validator checking the *old* sentence and
still printing PASS.

Gotchas:
- Every build runs `tools/gen_layouts.py` (library.json `extraScript`): embeds + structurally
  validates `layouts/*.json`. The deep 1,440-minute face validator is **manual by default** —
  `python3 tools/wcfx_validate_run.py` after ANY layout edit — or opt-in per build via
  `custom_wcfx_validate = true` in the override (or `WCFX_VALIDATE=1` in the env).
- PlatformIO **caches** the git-fetched mod. After pushing to `main`, force a re-pull with
  `rm -rf ../WLED/.pio/libdeps/*/wled-usermod-word-clock-fx-16x16` before rebuilding.
- Flashing the device: `pio run -d ../WLED -e esp32dev_wordclock_16x16_ota -t upload`
  (OTA; the target host comes from `upload_port` in the override) — **only when the user asks**;
  it changes their hardware.
- If the device's Info panel shows an old version, it's running old firmware / a cached libdep —
  not necessarily a code bug.

## Architecture map (`usermod_word_clock_fx.cpp`)

In file order:
- **Layouts + `wcfxBuildMask()`** — a layout (`WcfxLayout`) = dims + grammar id + a role-tagged
  word table (`WcfxLayoutWord {role,x,y,len}`, roles in `WcfxRole`: WR_IT…WR_HOT, WR_M1..M20/M25,
  WR_H1..H12, WR_MIDNIGHT — the optional MIDNIGHT tile shown for TWELVE at/around 00:00). **`layouts/*.json` is the single source of truth for stock faces**:
  `tools/gen_layouts.py` (wired as `library.json` → `"build":{"extraScript":...}`, run
  automatically by PlatformIO before compiling; also runs standalone) validates each file
  (JSON + structural: word `[role,x,y,len]` bounds, and `letters` grid matching width/height)
  and embeds every file into `layouts/_wcfx_layouts.generated.h` (gitignored — **never edit
  it**, edit the JSON files) as the `WCFX_EMBEDDED[]` {path,json} array. A malformed layout
  fails the build with a clear error. Each entry is seeded to the FS root at boot if missing
  (delete a file to restore stock, or `reseedLayouts` via JSON API to force-refresh all —
  seed-if-missing means content changes do NOT propagate to devices on their own); a file
  dropped into `layouts/` is embedded + seeded automatically on the next build. Exactly one
  layout carries `"default": true` — the generator turns it into `WCFX_DEFAULT_LAYOUT_FILE`/
  `_PATH` defines (firmware default face, fallback, and config-migration target; no face
  filenames are hardcoded in the cpp, apart from the legacy-name migrations in
  `readFromConfig()` / `seedLayoutFiles()`).
  Two grammar engines (exact-minute / floored 5-minute) drive any layout via
  `wcfxLightRole()`; roles a layout lacks are silent no-ops. Mask is
  `WcfxRow(uint32_t)[WCFX_MAX_H]` (max 32×32). Works in logical X/Y only (serpentine handled by
  WLED 2D cfg); the layout draws from the segment's top-left (position via segment 2D bounds).
  The active layout is the global `wcfx_layout`; bump `wcfx_layoutGen` after changing it.
- **`mode_word_clock_fx()`** — the effect; per-segment state `WCFXRt` in `SEGENV.data`
  (`allocateData`), crossfades via `strip.getTransition()`, rebuilds on minute/band/layout-gen
  change.
- **Layout loading** — every layout is parsed from JSON into a heap table:
  `loadLayoutFile()`/`loadLayoutFlash()` → `parseLayoutDoc()` (own
  `DynamicJsonDocument(WCFX_LAYOUT_DOC_BYTES)` — **8k, the 16×16 file overflows 4k**; never
  WLED's pinned doc). Fallback chain: selected file → embedded fallback (`wcfxFallbackJson()`:
  the default mk3 entry, else the first) → `WCFX_LAYOUT_EMPTY`; on validation failure the
  active layout is left untouched.
  **All layout swaps are deferred to `loop()`** via the `layoutReloadReq`/`layoutReseedReq`
  flags — `readFromConfig` and `readFromJsonState` only *request* one. That is what makes the
  `layoutSlot[2]`/`slotWords[2]` deferred free safe: `UsermodManager::loop()` shares a task with
  `strip.service()` and runs before it, so a swap can never land mid-frame. (Pre-v1.10.1 these
  applied straight from async_tcp and relied on swaps being "seconds apart"; two rapid
  `reloadLayout` POSTs freed a word table the render was still walking.) **Never call
  `applyLayout()` from a web/JSON handler — set the flag.**
  A settings save now reloads **only when the selected filename changed**; the settings page's
  Reload button (and `reloadLayout`) is how you re-read an edited file.
  Schema: `"name"` (dropdown label), `"link"` (docs URL), `"width"`/`"height"` (short `w`/`h`
  accepted), `"grammar"`, `"words"` (`[role,x,y,len]`; `and` = the `&` tile, legacy alias
  `amp`), optional `"letters"` (row strings — rendered as the settings-page grid preview
  client-side, **filtered out of the device parse** via `fillLayoutFilter`). Config key
  `layout` is a **filename string** (v1.3.0 ints 0/1/2 migrate in `readFromConfig`;
  `/wordclock.json` renamed to `/wcfx-custom.json` at boot). Status string surfaces on the Info
  page. The settings dropdown is built in `appendConfigData` from a root-FS scan of
  `wcfx-*.json` — the runtime-emitted `["file","name","link"]` entries go through `wcfxJsSan()`
  (one bad layout file must never break the settings-page JS); a file that won't parse is
  labelled `(bad JSON)` rather than listed under its bare filename.
- **Cross-task strings are fixed `char` buffers, not `String`** — `layoutFile`, `layoutName`,
  `layoutLink`, `layoutStatus`, `place`, `geoFor`. They're written on one task and read on
  another (`addToJsonInfo` runs from *both* async_tcp and loop), and a `String` realloc
  mid-read hands the reader a freed `c_str()`. Write them via `setStatus()` / `wcfxCopySan()` /
  `strlcpy`, never `=`. **ArduinoJson copies a `char*` but links a `const char*`** — they're
  added to the doc from non-const methods, so keep those methods non-const.
- **`WxState` enum + `WCFX_WX[]` + `codeToState()`** — WMO code → weather state. **`WCFX_WX[]`
  is the single source for the 12 states** (config key + display name): it drives
  `addToConfig`, `readFromConfig`, `stateName()`, and — emitted as the `wcfxWX` JS array by
  `appendConfigData` — both the settings preset table and its dropdown population. Adding a
  state is one row. `WX_SEVERE` is **intentionally never produced by `codeToState()`**
  (Open-Meteo has no tornado code); it's pushed externally via JSON API / Home Assistant. Keep
  the comment that says so.
- **Open-Meteo client** — `fetch()` / `fetchOpenMeteo()` / `geocode()`. **Plain HTTP only**:
  TLS is disabled in the WLED framework build (`CONFIG_MBEDTLS_TLS_DISABLED=y`); do not attempt
  HTTPS/WiFiClientSecure/esp_http_client. The path+query lives once in **`WCFX_OM_QUERY`**,
  used by the request (`http://`) and by the Info page's "view source" link (`https://`, opened
  by the user's browser) — the differing scheme is deliberate, so don't "fix" it.
  Both calls run on the render task, so `httpTimeouts()` sets the read *and* connect timeouts
  (`setTimeout` alone only bounds reads; the connect default is 5 s). DNS is the remaining
  floor — `hostByName` can block ~14–16 s and isn't settable — so `fetch()` does **at most one
  blocking call per `loop()` iteration** (a geocode hands off to `fetchSoon`) and `retryDue()`
  backs off 1→16 min after repeated failures. `wxErr`/`errName()` surface *why* a fetch has
  never succeeded; `haveHumidity`/`haveWind` reset per response.
- **`handleOverlayDraw()`** — corner-LED minute dots (`minute % 5`, gated on the effect being
  active) drawn first, then corner-button → LED feedback using native WLED buttons
  (`isButtonPressed`), overriding pixels 256–259 while held. Dots walk `dotSeq[]` — the
  clockwise corner ring rotated to start at `dotStart` — **not** `cbLed[]` order, which is
  stored TL,TR,BL,BR. Dots and press feedback have separate colours/brightnesses
  (`cornerColor`/`dotBright` vs `pressColor`/`pressBright`); the LED "Test" is always full
  white so a dimmed colour can't make a correctly-wired pixel look dead. With `dotUseFx` the
  dots instead read `wcfx_fxCorner[4]` — the effect's lit-word colour sampled at the four face
  corners (TL,TR,BL,BR), mirrored **out** of `mode_word_clock_fx()` each frame. That direction
  is forced: the overlay runs after all segments are serviced, so there's no valid `SEGMENT`
  (no `color_from_palette`) and `SEGCOLOR()` there reads whichever segment was serviced last.
  Press feedback deliberately never follows the effect.
- **`addToConfig` / `readFromConfig`** — settings; temperature bands are clamped monotonic
  (cold ≤ cool ≤ warm) on load. Brightness is baked into the cached `uint32_t` colours via
  `color_fade()` at read time, so the draw path does no per-frame scaling — anything that
  changes a `*ColorHex` or `*Bright` must redo both. One exception: the `dotUseFx` path has no
  cached colour to bake into, so it applies `dotBright` per dot at draw time. Configs predating
  the colour split (< v1.7.0) seed `pressColor` from `cornerColor`.
- **`appendConfigData()`** — builds the whole settings UI by injecting JS/CSS via `oappend(F(…))`.
  Shared JS helpers live at the top: `wcfxpost(body)` (JSON-API POST), `wcfxst(html)` (write the
  status card), `wcfxbtn(label,fn)` (a button in a `<td>`), plus `wcfxsec`/`wcfxlbl`/`wcfxtbl`.
  **Use them** — the repeated `fetch(...)`/`getElementById('wcfxstat')` spellings they replaced
  were most of this function's bulk and every copy was another chance to unbalance a quote.
  The 12 weather rows (`wcfxWX`) and the corner names (`wcfxCR`) are emitted from the C++
  tables, not written out again here.
- **`WCFX_DEFAULT_TRANSITION_MS`** build flag (optional) re-applies the boot transition time.

## Settings-UI quirks (hard-won — read before touching `appendConfigData`)

- WLED renders each usermod field as `label <input><br>`. `addInfo(name, 1, html)` injects
  **between the input and its trailing `<br>`** — a cleanup IIFE after the weather status card
  removes that stray `<br>` (keep it, it's what fixes the spacing).
- All UI code is JS inside `oappend(F("…"))` C-strings. **One unbalanced quote silently breaks
  the entire settings page** (fields render raw). `python3 tools/check_settings_js.py` now
  catches that class of mistake — but it checks **syntax only**. A successful compile *and* a
  passing syntax check still do NOT prove the UI works; the user must check in a browser.
- Helpers defined there: `wcfxsec` (section header), `wcfxlbl` (relabel), `wcfxtbl` (move fields
  into a table), `wcfxwxTest`/`wcfxledTest` (test buttons), `wcfxrefresh`/`wcfxupd` (status panel).
- Info-panel (`/json/info` → `u`) values render via `innerHTML`, so `<a>` links work. Keep
  "Word Clock source" as a short link (`open-meteo.com` text, full query URL in `href`) — a raw
  URL overflows the panel and `&current=` gets mangled as the `&curren;` entity. The settings
  panel's "view source" regex-extracts the `href` from that value.

## JSON API

`{"WordClockFx": {…}}` accepts: `"temp": 22.5` (push °C), `"update": true` (fetch now),
`"wxtest": 1-12` (force weather state; 12 = SEVERE), `"ledtest": N` (light pixel N for 3 s),
`"reloadLayout": true` (re-read the selected layout file), `"reseedLayouts": true`
(force-rewrite all stock layout files from the embedded copies, then reload — the escape
hatch for seed-if-missing staleness; user-named files untouched).

## Release process

The user consumes `#main`, so every push is live on their next (cache-cleared) build; releases
are checkpoints. For each user-visible batch:

1. Bump the version in **7 spots across 4 files**: `usermod_word_clock_fx.cpp` header
   `Version :` + `Updated :` date + the `WCFX_VERSION` define, `library.json` `version`,
   readme `#vX.Y.Z` pin example, `examples/platformio_override.sample.ini` header + pin comment.
2. Semver: breaking settings/config-key change → minor; fixes/UI polish → patch.
3. Build-verify (loop above) **and run the test suite** (see "Tests" below), commit with a
   `Co-Authored-By: Claude <model> <noreply@anthropic.com>` trailer, push `main`.
4. `gh release create vX.Y.Z --title vX.Y.Z --notes "…"` (gh must be authed as the repo owner).

**Every** change bumps the version — docs-only / file-organization batches are a **patch** bump
(maintainer's rule: any change increments the version, even minor ones).

### Maintainer environment notes (Austin's workstation — ignore on other machines)

- WLED checkout: `/home/austin.st.aubin/Documents/PlatformIO/WLED`; its personal override uses
  env `esp32dev_lolin32_wordclock_16x16` (+ `_ota`) instead of the sample's names; `pio` lives at
  `~/.platformio/penv/bin/pio`.
- OTA target: `wordclock01.internal`.
- A private NAS mirror is configured as git remote `nas` — after any push to GitHub, also run
  `git push nas main --tags`.
