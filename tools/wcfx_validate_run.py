#!/usr/bin/env python3
"""Driver for wcfx_validate.py: validate every face in layouts/ that can be checked.

Run after ANY layout edit (see layouts/wcfx-16x16-mk3-notes.md section 6):

    python3 tools/wcfx_validate_run.py

Loads each layouts/wcfx-*.json, converts its words list to the validator's
{role: (x, y, len)} form, and enforces C1-C4 across all 1440 minutes in every
applicable period mode. Exits non-zero if any face fails.

Faces are selected by what they *contain* (a "letters" grid to check against),
not by filename - a new face called anything at all is picked up automatically.
"""
import glob
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from wcfx_validate import validate  # noqa: E402

# Intentional same-row fusions (no dark cell between two co-lit words).
#   ('and','cold')  - '&' butts against COLD; a symbol boundary reads cleanly.
#   ('m20','m5')    - TWENTY|FIVE share a row on 5-minute faces that spell :25
#                     from two tiles instead of carrying a dedicated m25 tile.
FUSIONS = frozenset({("and", "cold"), ("m20", "m5")})

ok_all = True
checked = 0
for path in sorted(glob.glob(os.path.join(ROOT, "layouts", "wcfx-*.json"))):
    name = os.path.basename(path)
    try:
        with open(path) as fh:
            doc = json.load(fh)
    except (OSError, ValueError) as e:
        print(f"FAIL {name}: cannot read/parse ({e})")
        ok_all = False
        continue

    # "letters" is optional in the schema (gen_layouts.py treats it as such), and
    # C2 is the only check that needs it. A face without one simply isn't checkable
    # here - say so rather than crashing on a KeyError.
    grid = doc.get("letters")
    if not grid:
        print(f"skip {name}: no 'letters' grid to validate against")
        continue

    words = {}
    for entry in doc.get("words", []):
        role, x, y, ln = entry
        # Repeating a role is a documented feature (multi-segment words - readme.md
        # "Layout schema"). The validator models one span per role, so it can only
        # check the first; note it and move on rather than failing the face.
        if role in words:
            print(f"note {name}: role {role!r} repeated (multi-segment word); "
                  "validating the first span only")
            continue
        words[role] = (x, y, ln)

    grammar = doc.get("grammar", "five")
    # Check every connector the face prints: the firmware's Connector setting can
    # select either one on a face that carries both (MK3).
    connectors = [c for c in ("until", "to") if c in words] or ["to"]
    # Only demand AM/PM coverage of faces that have the tiles (the firmware treats
    # missing roles as silent no-ops, so a face without them is valid - e.g. MK1).
    # Likewise the IN THE MORNING wording: check it only where the tiles exist.
    modes = []
    if "morning" in words:
        modes.append("words")
    if "am" in words and "pm" in words:
        modes.append("ampm")
    if not modes:
        modes = ["none"]

    passed, spare = validate(name, grid, words,
                             fusions=FUSIONS, period_modes=tuple(modes),
                             connectors=tuple(connectors), grammar=grammar,
                             w=doc.get("width", doc.get("w")),
                             h=doc.get("height", doc.get("h")))
    ok_all &= passed
    checked += 1

print(f"\n{checked} face(s) validated - {'ALL PASS' if ok_all else 'FAILURES ABOVE'}")
sys.exit(0 if ok_all else 1)
