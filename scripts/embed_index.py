# Pre-build script: embed the web UI assets into the firmware.
#
# data/index.html is gzipped and emitted as src/index_html.h (PROGMEM array).
# data/favicon.svg is embedded raw as src/favicon_svg.h.
# The web server serves them from flash, so a single OTA upload updates the
# firmware, the UI and the icon atomically - LittleFS is not involved.
#
# Runs on every build (takes a few ms); the headers are rewritten only when
# their content actually changes, so scons doesn't recompile web.cpp for nothing.

Import("env")

import os
import struct
import zlib

# SCons scripts have no __file__; PlatformIO always provides PROJECT_DIR
ROOT = env.get("PROJECT_DIR") or os.getcwd()
SRC = os.path.join(ROOT, "data", "index.html")
DST = os.path.join(ROOT, "src", "index_html.h")
FAV_SRC = os.path.join(ROOT, "data", "favicon.svg")
FAV_DST = os.path.join(ROOT, "src", "favicon_svg.h")


def write_if_changed(path, content):
    old = ""
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as f:
            old = f.read()
    if old != content:
        with open(path, "w", encoding="utf-8") as f:
            f.write(content)
        return True
    return False


with open(SRC, "rb") as f:
    raw = f.read()
# The gzip container is written by hand, so nothing in it depends on the
# machine or the moment of the build: MTIME = 0, XFL = 2 (best compression),
# OS = 255 (unknown) - the fields CPython's gzip writes, minus the clock.
# (The deflate data is whatever the installed zlib produces; one zlib
# version always gives the same bytes.) With gzip.compress()'s default (the
# CURRENT time) the header changed on every build: src/index_html.h was
# rewritten each time, web.cpp recompiled for nothing, the file sat modified
# in git and the page's ETag moved.
# gzip.compress(..., mtime=0) is not used either: it delegates to zlib, whose
# OS byte depends on the platform the interpreter was built for.
gz = b"".join([
    b"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff",  # magic, deflate, no flags, mtime 0, XFL, OS
    zlib.compress(raw, 9, wbits=-15),             # raw deflate: no zlib header, no adler32
    struct.pack("<LL", zlib.crc32(raw) & 0xFFFFFFFF, len(raw) & 0xFFFFFFFF),
])

out = []
out.append("// AUTO-GENERATED from data/index.html by scripts/embed_index.py - do not edit")
out.append("// Served from PROGMEM (gzip) by web.cpp; OTA updates the UI together with the firmware.")
out.append("#pragma once")
out.append("#include <pgmspace.h>")
out.append("")
out.append("#define INDEX_HTML_GZ_LEN %d" % len(gz))
out.append("")
out.append("static const uint8_t INDEX_HTML_GZ[] PROGMEM = {")
for i in range(0, len(gz), 16):
    out.append("    " + ", ".join("0x%02x" % b for b in gz[i:i + 16]) + ",")
out.append("};")
out.append("")
if write_if_changed(DST, "\n".join(out)):
    print("[embed] data/index.html -> src/index_html.h (%d -> %d bytes gz)"
          % (len(raw), len(gz)))

fav = b""
if os.path.exists(FAV_SRC):
    with open(FAV_SRC, "rb") as f:
        fav = f.read()

out = []
out.append("// AUTO-GENERATED from data/favicon.svg by scripts/embed_index.py - do not edit")
out.append("// Served from PROGMEM by web.cpp at /favicon.svg.")
out.append("#pragma once")
out.append("#include <pgmspace.h>")
out.append("")
out.append("#define FAVICON_SVG_LEN %d" % len(fav))
out.append("")
out.append("static const uint8_t FAVICON_SVG[] PROGMEM = {")
for i in range(0, len(fav), 16):
    out.append("    " + ", ".join("0x%02x" % b for b in fav[i:i + 16]) + ",")
out.append("};")
out.append("")
if write_if_changed(FAV_DST, "\n".join(out)):
    print("[embed] data/favicon.svg -> src/favicon_svg.h (%d bytes)" % len(fav))
