#!/usr/bin/env python3
"""Static check of data/index.html — the whole web UI is one file.

  1. every <script> block parses (node --check; esprima when there is no node)
  2. every $('id') literal in the scripts has a matching id="..." in the markup
  3. no id="..." is declared twice

Usage:  python scripts/check_ui.py [path/to/index.html]

Exit status: 0 = OK; 1 = a real problem (a script block that does not parse, a
$('id') with no id, an id declared twice); 2 = COULD NOT check — no JavaScript
parser is around. CI fails on both 1 and 2: a skipped syntax check is how a
page with a typo gets flashed into a device. make_webflash.bat warns on 2.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

SCRIPT_RE = re.compile(r"<script(?:\s[^>]*)?>([\s\S]*?)</script>", re.IGNORECASE)
# an id ATTRIBUTE only: not data-id= / aria-id= (a "-" is a word boundary for \b)
ID_ATTR_RE = re.compile(r'(?<![\w-])id="([^"]+)"')
# $('id') / $("id") literals in the scripts; $(id) with a variable is invisible here
ID_REF_RE = re.compile(r"(?<![\w$.])\$\(\s*(['\"])([A-Za-z0-9_-]+)\1\s*\)")


def check_syntax(blocks):
    """Returns (ok, messages). Raises RuntimeError when no parser is available."""
    node = shutil.which("node")
    if node:
        messages = []
        ok = True
        for i, body in enumerate(blocks):
            with tempfile.NamedTemporaryFile("w", suffix=".js", encoding="utf-8", delete=False) as f:
                f.write(body)
                name = f.name
            try:
                r = subprocess.run([node, "--check", name], capture_output=True, text=True)
            finally:
                os.unlink(name)
            if r.returncode != 0:
                ok = False
                messages.append("script block #%d does not parse (node --check):\n%s"
                                % (i, r.stderr.strip()))
        return ok, messages
    try:
        import esprima  # pip install esprima
    except ImportError:
        raise RuntimeError("no JavaScript parser found: install node, or `pip install esprima`")
    messages = []
    ok = True
    for i, body in enumerate(blocks):
        try:
            esprima.parseScript(body, {"tolerant": False})
        except Exception as e:  # esprima.Error
            ok = False
            messages.append("script block #%d does not parse (esprima): %s" % (i, e))
    return ok, messages


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "data", "index.html")
    with open(path, encoding="utf-8") as f:
        src = f.read()

    blocks = SCRIPT_RE.findall(src)
    if not blocks:
        print("FAIL: no <script> block found in %s" % path)
        return 1

    failed = False

    try:
        ok, messages = check_syntax(blocks)
    except RuntimeError as e:
        print("FAIL: %s" % e)
        return 2  # nothing was checked — CI must not take this for a pass
    print("syntax : %d script block(s) %s" % (len(blocks), "OK" if ok else "BROKEN"))
    for m in messages:
        print("  " + m.replace("\n", "\n  "))
    failed |= not ok

    ids = ID_ATTR_RE.findall(src)
    dup = sorted({i for i in ids if ids.count(i) > 1})
    print("ids    : %d declared%s" % (len(ids), "" if not dup else ", DUPLICATES: " + ", ".join(dup)))
    if dup:
        failed = True

    declared = set(ids)
    refs = [name for _quote, name in ID_REF_RE.findall(src)]
    missing = sorted({r for r in refs if r not in declared})
    print("$('id') : %d references, %d distinct%s"
          % (len(refs), len(set(refs)), "" if not missing else ", MISSING: " + ", ".join(missing)))
    if missing:
        failed = True

    print("RESULT : %s" % ("FAILED" if failed else "OK"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
