#!/usr/bin/env python3
"""Syntax-check the JS/CSS that appendConfigData() injects into the settings page.

    python3 tools/check_settings_js.py [-p]     # -p: print the reconstructed JS

The settings UI is built entirely from JS emitted as C++ string literals. A clean
firmware compile proves nothing about it: **one unbalanced quote makes WLED's settings
page render every field raw**, and the only way that has ever been caught is a human
loading the page. This reconstructs the emitted payload the way the compiler would and
runs it through a JS parser, so at least the syntax half is caught automatically.

What this does NOT prove: that the DOM manipulation works against WLED's actual
settings markup. Loading /settings/um in a browser is still required after any change
to appendConfigData() -- see AGENTS.md, "Settings-UI quirks".

Needs `node` (or `deno`/`qjs`). Skips loudly if none is present.
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CPP = os.path.join(ROOT, "usermod_word_clock_fx.cpp")

# Stand-ins for the two runtime-built regions, so the result parses standalone:
# a whole array element (the FS-scanned layout entries) vs string content
# (the WCFX_WX key/name pairs, emitted between the quotes of ["  ","  "],).
SAMPLE_ELEMENT = '["wcfx-16x16-mk1.json","MK1","http://x"],'
SAMPLE_CONTENT = "sample"


def function_body(src, signature):
    start = src.index(signature)
    i = src.index("{", start)
    depth = 0
    for e in range(i, len(src)):
        if src[e] == "{":
            depth += 1
        elif src[e] == "}":
            depth -= 1
            if depth == 0:
                return src[i:e + 1]
    raise SystemExit(f"check_settings_js.py: unbalanced braces in {signature}")


def scan_call(text, pos):
    """From the '(' after oappend, return (concatenated string literals, end index).

    Handles adjacent literals separated by comments, which is how most of the big
    blocks in appendConfigData are written.
    """
    depth, p, lits = 0, pos, []
    while p < len(text):
        c = text[p]
        if c == "(":
            depth += 1
            p += 1
        elif c == ")":
            depth -= 1
            p += 1
            if depth == 0:
                return "".join(lits), p
        elif text[p:p + 2] == "//":
            p = text.index("\n", p) + 1
        elif text[p:p + 2] == "/*":
            p = text.index("*/", p) + 2
        elif c == '"':
            q, buf = p + 1, []
            while text[q] != '"':
                if text[q] == "\\":
                    buf.append(text[q:q + 2]); q += 2
                else:
                    buf.append(text[q]); q += 1
            lits.append("".join(buf))
            p = q + 1
        else:
            p += 1
    raise SystemExit("check_settings_js.py: unterminated oappend(")


def unescape(s):
    """Undo the C escaping, as the compiler would."""
    return s.replace('\\"', '"').replace("\\\\", "\\")


def reconstruct():
    with open(CPP) as f:
        src = f.read()
    body = function_body(src, "void appendConfigData()")

    chunks, runtime = [], []
    p = 0
    while True:
        k = body.find("oappend(", p)
        if k < 0:
            break
        argstart = k + len("oappend")
        lit, p = scan_call(body, argstart)
        arg = body[argstart:p]
        # oappend(F("...")) is a literal emit. Anything else (wcfxJsEntry(...),
        # WCFX_WX[i].key, ...) is built at runtime -- any literals inside it are
        # arguments to that call, not part of the emitted stream.
        if arg.lstrip("( \n\t").startswith("F("):
            chunks.append(unescape(lit))
        else:
            runtime.append(len(chunks))
            chunks.append(None)

    for idx in runtime:
        prev = chunks[idx - 1] if idx else ""
        inside_string = prev.endswith('["') or prev.endswith('","')
        chunks[idx] = SAMPLE_CONTENT if inside_string else SAMPLE_ELEMENT

    return "".join(chunks), len(chunks), len(runtime)


def js_engine():
    for exe, args in (("node", ["--check"]), ("deno", ["check"]), ("qjs", ["--check"])):
        if shutil.which(exe):
            return exe, args
    return None, None


def main():
    js, n_chunks, n_runtime = reconstruct()
    if "-p" in sys.argv:
        print(js)

    exe, args = js_engine()
    if not exe:
        print("check_settings_js.py: SKIP - no node/deno/qjs to parse with")
        return 0

    fd, path = tempfile.mkstemp(suffix=".js")
    try:
        with os.fdopen(fd, "w") as f:
            f.write(js)
        r = subprocess.run([exe] + args + [path], capture_output=True, text=True)
        if r.returncode != 0:
            print(f"FAIL: the emitted settings JS does not parse "
                  f"({n_chunks} oappend fragments, {len(js)} chars)")
            print(r.stderr.strip()[:2000])
            print("\nA quote or bracket is unbalanced in appendConfigData(). On the "
                  "device this makes every settings field render as raw text.")
            return 1
        print(f"PASS: emitted settings JS parses "
              f"({n_chunks} oappend fragments, {n_runtime} runtime-built, {len(js)} chars)")
        print("Note: syntax only. Load /settings/um in a browser to verify the UI itself.")
        return 0
    finally:
        os.unlink(path)


if __name__ == "__main__":
    sys.exit(main())
