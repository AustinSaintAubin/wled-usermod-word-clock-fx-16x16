#!/usr/bin/env python3
"""wcfx_validate.py - validator/scorer for Word Clock FX faces (exact + 5-minute).

Hard constraints (pass/fail):
  C1 coverage      - every role the grammar can emit exists in the face
  C2 letters match - each word's coordinates spell the expected text on the grid
  C3 reading order - for all 1440 minutes, lit words appear in strict row-major
                     reading order (fusions allowed: adjacency still increases)
  C4 separation    - co-lit words on the same row have >=1 dark cell between
                     them, except whitelisted intentional fusions

Quality metrics:
  spare cells, avg/min/max lit LEDs, per-cell usage heatmap summary

This module re-implements wcfxBuildMask() from usermod_word_clock_fx.cpp in Python.
The two are pinned together by tools/test_grammar.py, which compiles the real C++
and diffs it against sentence() across all 1440 minutes - if you change the grammar
in either place, that test fails until both agree.

Every reported problem is an entry in the issue list. Nothing here raises on bad
input: a face that is missing roles, uses an unknown role, or has odd dimensions is
exactly what this tool exists to report on, so it must survive long enough to say so.
"""
import json, sys
from collections import defaultdict

ROLE_TEXT = {
    "it": "IT", "is": "IS", "a": "A", "quarter": "QUARTER", "half": "HALF",
    "past": "PAST", "until": "UNTIL", "oclock": "OCLOCK", "minutes": "MINUTES",
    "am": "AM", "pm": "PM", "in": "IN", "the": "THE", "at": "AT",
    "morning": "MORNING", "afternoon": "AFTERNOON", "evening": "EVENING",
    "night": "NIGHT", "and": "&", "cold": "COLD", "cool": "COOL",
    "warm": "WARM", "hot": "HOT", "midnight": "MIDNIGHT", "to": "TO",
    # Aliases the firmware's roleFromToken() accepts (usermod_word_clock_fx.cpp):
    # 'until' is already above as its own tile text; 'amp' is the legacy '&' token.
    "amp": "&",
}
NUM = ["", "ONE", "TWO", "THREE", "FOUR", "FIVE", "SIX", "SEVEN", "EIGHT",
       "NINE", "TEN", "ELEVEN", "TWELVE", "THIRTEEN", "FOURTEEN", "FIFTEEN",
       "SIXTEEN", "SEVENTEEN", "EIGHTEEN", "NINETEEN", "TWENTY"]
for i in range(1, 21):
    ROLE_TEXT[f"m{i}"] = NUM[i]
for i in range(1, 13):
    ROLE_TEXT[f"h{i}"] = NUM[i]
# Dedicated TWENTYFIVE tile: a 5-minute face may carry it instead of spelling
# TWENTY + FIVE from two separate tiles (wcfxLightMinutesFive, case 25).
ROLE_TEXT["m25"] = "TWENTYFIVE"

GRAMMARS = ("exact", "five")


def minute_roles(m):
    """Exact grammar: the spoken minute value 1..29 as tiles (TWENTY + ones)."""
    if m <= 20:
        return [f"m{m}"]
    return ["m20", f"m{m - 20}"]


def minute_roles_five(val, roles):
    """5-minute grammar: mirrors wcfxLightMinutesFive(). Note there is no MINUTES
    word in this grammar, and 25 prefers a dedicated m25 tile when the face has one."""
    if val == 15:
        return ["a", "quarter"]
    if val == 30:
        return ["half"]
    if val == 25:
        return ["m25"] if "m25" in roles else ["m20", "m5"]
    return [f"m{val}"]


def sentence(t, roles=(), period_mode="words", connector="until", grammar="exact"):
    """Ordered role sequence for minute-of-day t, per the documented grammar.

    `roles` is the set of roles the face actually carries. It is consulted exactly
    where wcfxBuildMask() consults the layout - the MIDNIGHT tile and the m25 tile
    are both "use it if present, otherwise fall back" - so the model matches the
    firmware on faces that lack them instead of assuming a maximal face.
    """
    roles = set(roles)
    h24, m = divmod(t, 60)
    # 5-minute faces floor to the last 5-minute step (10:04 still reads TEN O'CLOCK).
    mm = (m // 5) * 5 if grammar == "five" else m
    five = grammar == "five"

    if h24 == 0 and mm == 0 and "midnight" in roles:
        return ["it", "is", "midnight"]          # standalone by design
    seq = ["it", "is"]
    if mm == 0:
        hour = h24 % 12 or 12
        seq += [f"h{hour}", "oclock"]
    elif mm <= 30:
        hour = h24 % 12 or 12
        seq += minute_roles_five(mm, roles) if five else _exact_minutes(mm)
        seq += ["past", f"h{hour}"]
    else:
        val = 60 - mm
        hour = (h24 + 1) % 12 or 12
        seq += minute_roles_five(val, roles) if five else _exact_minutes(val)
        seq += [connector, f"h{hour}"]

    if period_mode == "words":
        if h24 <= 11:
            seq += ["in", "the", "morning"]
        elif h24 <= 16:
            seq += ["in", "the", "afternoon"]
        elif h24 <= 20:
            seq += ["in", "the", "evening"]
        else:
            seq += ["at", "night"]
    elif period_mode == "ampm":
        seq += ["am" if h24 < 12 else "pm"]
    return seq


def _exact_minutes(val):
    """Exact grammar: mirrors wcfxLightMinutesExact(). A QUARTER and HALF drop the
    MINUTES word; everything else keeps it."""
    if val == 15:
        return ["a", "quarter"]
    if val == 30:
        return ["half"]
    return minute_roles(val) + ["minutes"]


# Roles exempt from the C3 reading-order chain. AM/PM are indicator glyphs, not
# spoken sentence words, and faces legitimately park them as a corner badge - the
# 11x10 WordClock 2022 puts them at the top-right of row 0, ahead of the whole
# sentence body, which strict reading order can never satisfy. They are still
# covered by C1 (present) and C2 (spelled correctly); only their position in the
# chain is unchecked.
ORDER_EXEMPT = frozenset({"am", "pm"})


def validate(name, grid, words, fusions=frozenset(), period_modes=("words",),
             connectors=("until",), grammar="exact", w=None, h=None,
             order_exempt=ORDER_EXEMPT):
    print(f"\n=== {name} ===")
    errs = []

    # Dimensions come from the caller (the layout's own width/height), not a
    # module constant - this validator is not 16x16-only.
    h = h if h is not None else len(grid)
    w = w if w is not None else (max((len(r) for r in grid), default=0))
    if len(grid) != h or any(len(r) != w for r in grid):
        errs.append(f"grid is not {w}x{h} (got {len(grid)} rows, "
                    f"widths {sorted({len(r) for r in grid})})")
        # Can't index reliably past this point; report and stop.
        print(f"result: FAIL  (1 unique issue)\n  ! {errs[0]}")
        return False, 0

    if grammar not in GRAMMARS:
        errs.append(f"unknown grammar {grammar!r} (expected one of {GRAMMARS})")
        grammar = "exact"

    # C2: coordinates spell the right text. An unrecognized role is reported rather
    # than raised - the firmware rejects it too, and this is the message that says why.
    for role, (x, y, ln) in sorted(words.items()):
        if role not in ROLE_TEXT:
            errs.append(f"C2 {role}: unknown role (not accepted by roleFromToken)")
            continue
        if y >= h or x + ln > w:
            errs.append(f"C2 {role}: [{x},{y},{ln}] runs outside the {w}x{h} grid")
            continue
        got = grid[y][x:x + ln]
        want = ROLE_TEXT[role]
        if got != want:
            errs.append(f"C2 {role}: expected {want!r}, grid has {got!r} at ({x},{y})")

    # C1 + C3 + C4 across all minutes, for every period mode x connector the face
    # carries (a dual-connector face must read correctly with either), plus the
    # '&'+temp ordering once.
    usage = defaultdict(int)
    lit_counts = []
    roles = set(words)
    combos = [(m, c) for m in period_modes for c in connectors]
    for mode, connector in combos:
        for t in range(1440):
            seq = sentence(t, roles, mode, connector, grammar)
            missing = [r for r in seq if r not in words]
            if missing:
                errs.append(f"C1 t={t} mode={mode} connector={connector}: missing roles {missing}")
                continue
            spans = []
            lit = 0
            for r in seq:
                x, y, ln = words[r]
                spans.append((r, y * w + x, y * w + x + ln - 1, y))
                lit += ln
                for i in range(ln):
                    usage[(x + i, y)] += 1
            if (mode, connector) == combos[0]:
                lit_counts.append(lit)
            # Indicator tiles stay in `spans` (they count toward lit LEDs and cell
            # usage) but drop out of the ordering chain, so the words on either side
            # of them are still compared against each other.
            chain = [s for s in spans if s[0] not in order_exempt]
            for (r1, s1, e1, y1), (r2, s2, e2, y2) in zip(chain, chain[1:]):
                if s2 <= e1:
                    errs.append(f"C3 t={t}: {r2} does not follow {r1} in reading order")
                elif y1 == y2 and s2 - e1 - 1 < 1 and (r1, r2) not in fusions:
                    errs.append(f"C4 t={t}: {r1}+{r2} co-lit with no gap")

    # Temperature ordering ('&' precedes each temp word). The '&' tile is optional -
    # the firmware treats a missing role as a silent no-op, so a face without any
    # temperature words is valid and simply has nothing to order here.
    if "and" in words:
        ax, ay, aln = words["and"]
        for temp in ("cold", "cool", "warm", "hot"):
            if temp not in words:
                continue
            tx, ty, _ = words[temp]
            if ty * w + tx <= ay * w + ax + aln - 1:
                errs.append(f"C3 temp: {temp} not after '&'")

    covered = {(words[r][0] + i, words[r][1]) for r in words for i in range(words[r][2])}
    spare = w * h - len(covered)
    dedup = sorted(set(errs))
    print(f"result: {'PASS' if not dedup else 'FAIL'}  "
          f"({len(dedup)} unique issues)")
    for e in dedup[:12]:
        print("  !", e)
    if len(dedup) > 12:
        print(f"  ... and {len(dedup) - 12} more")
    print(f"spare cells (no word coverage): {spare}/{w * h}")
    # lit_counts is empty when *every* minute failed C1 (a face missing a universal
    # role like 'it'). The C1 errors above are the real report; don't divide by zero
    # on the way to printing them.
    if lit_counts:
        print(f"lit LEDs per sentence: avg {sum(lit_counts)/len(lit_counts):.1f}, "
              f"min {min(lit_counts)}, max {max(lit_counts)}")
    else:
        print("lit LEDs per sentence: n/a (no minute produced a complete sentence)")
    if usage:
        rows_used = defaultdict(int)
        for (x, y), n in usage.items():
            rows_used[y] += n
        top = max(rows_used.values())
        print("row usage share:", " ".join(f"{rows_used[y]*100//top:3d}" for y in range(h)))
    return not dedup, spare
