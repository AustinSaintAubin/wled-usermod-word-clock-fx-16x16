#!/usr/bin/env python3
"""Host test: pin the C++ grammar to the Python model that validates the faces.

    python3 tools/test_grammar.py [-v]

tools/wcfx_validate.py re-implements wcfxBuildMask() in Python so it can check the
faces. Nothing used to stop the two drifting: a change to the C++ grammar left the
validator silently checking the *old* sentence, so it would keep printing PASS for a
face the firmware no longer renders correctly. This test closes that hole.

It slices the grammar section straight out of usermod_word_clock_fx.cpp (no copy to
keep in sync), compiles it for the host with a tiny Arduino stub, drives the real
wcfxBuildMask() over every layout for all 1440 minutes x {4 period modes} x
{UNTIL, TO connector} x {no temperature, one temperature band}, and diffs the resulting lit-cell bitmaps
against the Python model. Any disagreement is reported as the exact minute and row.

Needs a C++ compiler. Prefers g++; falls back to `podman run docker.io/library/gcc:14`
(this workstation has no local g++, so podman is the normal path here). Skips with a
clear message - not a false pass - if neither is available.
"""
import json
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CPP = os.path.join(ROOT, "usermod_word_clock_fx.cpp")
sys.path.insert(0, HERE)

from wcfx_validate import sentence  # noqa: E402

VERBOSE = "-v" in sys.argv

# The grammar lives between these two markers. Matching on text rather than line
# numbers keeps this working as the file grows.
START_MARK = "// ---- Layouts ---"
END_MARK = "// Per-segment render state"

PRELUDE = r"""
// Auto-generated host harness - see tools/test_grammar.py. Do not edit.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
// Arduino/ESP shims: the grammar section only needs PROGMEM to be a no-op.
#define PROGMEM
typedef const char *PGM_P;
"""

MAIN = r"""
// ---- harness -------------------------------------------------------------------
// Reads a layout on stdin:  <w> <h> <grammar 0=exact,1=five> <n>
// then n lines of:          <roleToken> <x> <y> <len>
// Emits one line per (periodMode, connector, tempBand, minute):
//   "p;c;b;t;<row hex>,<row hex>,..."
int main() {
  int w, h, gram, n;
  if (scanf("%d %d %d %d", &w, &h, &gram, &n) != 4) return 2;
  static WcfxLayoutWord tbl[256];
  int used = 0;
  for (int i = 0; i < n; i++) {
    char tok[64]; int x, y, ln;
    if (scanf("%63s %d %d %d", tok, &x, &y, &ln) != 4) return 2;
    const int role = roleFromToken(tok);
    if (role < 0) { fprintf(stderr, "harness: unknown role '%s'\n", tok); return 3; }
    tbl[used++] = { (uint8_t)role, (uint8_t)x, (uint8_t)y, (uint8_t)ln };
  }
  WcfxLayout L = { (uint8_t)w, (uint8_t)h, (uint8_t)gram, (uint8_t)used, tbl };

  static const uint8_t bands[] = { 0, 2 };   // none, and one temperature word (COOL)
  WcfxRow mask[WCFX_MAX_H];
  for (int p = WCFX_PERIOD_OFF; p <= WCFX_PERIOD_BOTH; p++) {
    wcfx_periodMode = (uint8_t)p;
    for (int c = WCFX_CONN_UNTIL; c <= WCFX_CONN_TO; c++) {
      wcfx_connector = (uint8_t)c;
      for (unsigned bi = 0; bi < sizeof(bands)/sizeof(bands[0]); bi++) {
        wcfx_tempBand = bands[bi];
        wcfx_showTemp = (bands[bi] != 0);
        for (int t = 0; t < 1440; t++) {
          wcfxBuildMask(mask, L, t / 60, t % 60);
          printf("%d;%d;%u;%d;", p, c, (unsigned)bands[bi], t);
          for (int y = 0; y < h; y++) printf("%s%lx", y ? "," : "", (unsigned long)mask[y]);
          putchar('\n');
        }
      }
    }
  }
  return 0;
}
"""


def extract_grammar():
    """Slice the layout+grammar block and roleFromToken() out of the usermod."""
    with open(CPP) as f:
        src = f.read()
    i = src.find(START_MARK)
    j = src.find(END_MARK)
    if i < 0 or j < 0 or j <= i:
        raise SystemExit(f"test_grammar.py: could not locate {START_MARK!r}..{END_MARK!r} "
                         "in usermod_word_clock_fx.cpp (markers moved?)")
    block = src[i:j]

    # roleFromToken lives inside the class; take it by brace matching so the slice
    # survives edits above and below it.
    m = re.search(r"static int roleFromToken\(const char \*t\) \{", src)
    if not m:
        raise SystemExit("test_grammar.py: roleFromToken() not found (renamed?)")
    k = m.end() - 1
    depth = 0
    for e in range(k, len(src)):
        if src[e] == "{":
            depth += 1
        elif src[e] == "}":
            depth -= 1
            if depth == 0:
                role_fn = src[m.start():e + 1]
                break
    else:
        raise SystemExit("test_grammar.py: unbalanced braces in roleFromToken()")
    return block, role_fn


def compiler():
    """(argv_prefix, needs_container) for building the harness."""
    if shutil.which("g++"):
        probe = subprocess.run(["g++", "--version"], capture_output=True)
        if probe.returncode == 0:
            return ["g++"], False
    if shutil.which("podman"):
        return ["podman", "run", "--rm", "-v", f"{ROOT}:/src:z", "-w", "/src",
                "docker.io/library/gcc:14", "g++"], True
    return None, False


def layout_words(doc):
    return [(r, x, y, ln) for r, x, y, ln in doc["words"]]


PERIOD_WORDS, PERIOD_AMPM = 1, 2          # WcfxPeriodMode bit flags (BOTH = 3)
CONNECTORS = ("until", "to")              # WcfxConnector order


def period_roles(h24, mode, roles):
    """The period roles the firmware lights, mirroring the C++ rules that
    wcfx_validate.sentence() deliberately doesn't model (it stays strict so the
    face validator reports missing words): the noun lights first and its IN THE /
    AT only with it, and a single-kind mode falls back to the other kind."""
    def words():
        noun = ("morning" if h24 < 12 else "afternoon" if h24 < 17
                else "evening" if h24 < 21 else "night")
        if noun not in roles:
            return []
        return [noun] + (["at"] if noun == "night" else ["in", "the"])

    def ampm():
        r = "am" if h24 < 12 else "pm"
        return [r] if r in roles else []

    w = words() if mode & PERIOD_WORDS else []
    a = ampm() if mode & PERIOD_AMPM else []
    if mode == PERIOD_WORDS and not w:
        a = ampm()
    if mode == PERIOD_AMPM and not a:
        w = words()
    return w + a


def expected_masks(doc, w, h):
    """The Python model's bitmap for every (period mode, connector, band, minute),
    matching wcfxBuildMask exactly: the chosen connector, or the face's only one;
    period words / AM/PM per mode with fallback; nothing after IT IS MIDNIGHT."""
    roles = {}
    for r, x, y, ln in layout_words(doc):
        roles.setdefault(r, []).append((x, y, ln))
    grammar = doc.get("grammar", "five")
    out = {}
    for c, want in enumerate(CONNECTORS):
        other = CONNECTORS[1 - c]
        connector = want if want in roles else other
        for p in range(4):
            for band in (0, 2):
                for t in range(1440):
                    seq = list(sentence(t, roles, "none", connector, grammar))
                    if p and "midnight" not in seq:
                        seq += period_roles(t // 60, p, roles)
                    if band:
                        seq += ["and", ("cold", "cool", "warm", "hot")[band - 1]]
                    rows = [0] * h
                    for r in seq:
                        for (x, y, ln) in roles.get(r, ()):     # missing role = no-op
                            if y >= h:
                                continue
                            for i in range(ln):
                                if x + i < w:
                                    rows[y] |= 1 << (x + i)
                    out[(p, c, band, t)] = rows
    return out


def main():
    cc, containered = compiler()
    if cc is None:
        print("test_grammar.py: SKIP - no g++ and no podman available")
        return 0

    block, role_fn = extract_grammar()
    tmp = tempfile.mkdtemp(prefix="wcfx-grammar-")
    # Build inside the repo so the generated layouts header resolves, but keep the
    # artifact out of the tree by name.
    harness = os.path.join(ROOT, "._wcfx_grammar_harness.cpp")
    binary = os.path.join(tmp, "harness")
    with open(harness, "w") as f:
        f.write(PRELUDE + block + "\n" + role_fn + "\n" + MAIN)

    try:
        if containered:
            out_bin = "/src/._wcfx_grammar_harness.bin"
            cmd = cc + ["-std=gnu++17", "-O1", "-I", "/src",
                        "/src/._wcfx_grammar_harness.cpp", "-o", out_bin]
        else:
            cmd = cc + ["-std=gnu++17", "-O1", "-I", ROOT, harness, "-o", binary]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("test_grammar.py: FAILED to compile the harness")
            print(r.stdout[-4000:])
            print(r.stderr[-4000:])
            return 1
        if containered:
            binary = os.path.join(ROOT, "._wcfx_grammar_harness.bin")

        failures = 0
        checked = 0
        for path in sorted(glob.glob(os.path.join(ROOT, "layouts", "wcfx-*.json"))):
            name = os.path.basename(path)
            with open(path) as fh:
                doc = json.load(fh)
            w = doc.get("width", doc.get("w"))
            h = doc.get("height", doc.get("h"))
            gram = 1 if doc.get("grammar", "five") == "five" else 0
            words = layout_words(doc)
            stdin = f"{w} {h} {gram} {len(words)}\n" + "".join(
                f"{r} {x} {y} {ln}\n" for r, x, y, ln in words)

            if containered:
                run = ["podman", "run", "--rm", "-i", "-v", f"{ROOT}:/src:z",
                       "docker.io/library/gcc:14", "/src/._wcfx_grammar_harness.bin"]
            else:
                run = [binary]
            got = subprocess.run(run, input=stdin, capture_output=True, text=True)
            if got.returncode != 0:
                print(f"FAIL {name}: harness exited {got.returncode}: {got.stderr.strip()}")
                failures += 1
                continue

            exp = expected_masks(doc, w, h)
            diffs = []
            seen = 0
            for line in got.stdout.splitlines():
                p_s, c_s, band_s, t_s, hexrows = line.split(";", 4)
                p, c, band, t = int(p_s), int(c_s), int(band_s), int(t_s)
                actual = [int(v, 16) for v in hexrows.split(",")]
                want = exp[(p, c, band, t)]
                seen += 1
                if actual != want:
                    for y, (a, b) in enumerate(zip(actual, want)):
                        if a != b:
                            diffs.append(f"    t={t:4d} ({t//60:02d}:{t%60:02d}) period={p} "
                                         f"conn={CONNECTORS[c]} band={band} row {y}: "
                                         f"C++ {a:#0{w+2}x} != py {b:#0{w+2}x}")
            if seen != len(exp):
                print(f"FAIL {name}: harness produced {seen} rows, expected {len(exp)}")
                failures += 1
                continue
            if diffs:
                print(f"FAIL {name}: {len(diffs)} disagreement(s) over {seen} cases")
                for d in diffs[:10]:
                    print(d)
                if len(diffs) > 10:
                    print(f"    ... and {len(diffs)-10} more")
                failures += 1
            else:
                print(f"PASS {name}: {seen} cases "
                      "(1440 min x 4 period modes x 2 connectors x 2 temp bands)")
                if VERBOSE:
                    print(f"      grammar={doc.get('grammar')} {w}x{h} {len(words)} words")
            checked += 1

        print(f"\n{checked} layout(s) cross-checked C++ vs Python - "
              f"{'ALL PASS' if not failures else f'{failures} FAILED'}")
        return 1 if failures else 0
    finally:
        for junk in (harness, os.path.join(ROOT, "._wcfx_grammar_harness.bin")):
            if os.path.exists(junk):
                os.remove(junk)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
