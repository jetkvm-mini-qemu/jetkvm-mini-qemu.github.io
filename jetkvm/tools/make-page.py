#!/usr/bin/env python3
"""Assemble the JetKVM Mini web page.

usage: make-page.py OUT_DIR QEMU_BUILD_DIR ROM

OUT_DIR gets:
  index.html                 the page: all its scripts and styles inline
  sw.js                      its service worker (must be a separate file)
  qemu-system-riscv32.js     QEMU, WebAssembly build (loader + payload)
  qemu-system-riscv32.wasm
  esp32p4-rom.pack.gz        data pack with the chip ROM (gzip of: u32 index
                             length, JSON index {files: [{name, offset,
                             size}]}, data)

The firmware is not in the page: it downloads the release asked for (the
latest by default) from JetKVM's update server, or uses your own image.
"""
import gzip
import json
import os
import re
import shutil
import struct
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
page = os.path.join(os.path.dirname(here), "page")
out, build, rom = sys.argv[1:4]
os.makedirs(out, exist_ok=True)

# the modules, in dependency order, as one script
MODULES = ["ports.js", "netstack.js", "phone.js", "webrtc.js", "firmware.js", "app.js"]
code = []
for m in MODULES:
    p = os.path.join(page, m)
    if not os.path.exists(p):
        continue
    s = open(p).read()
    s = re.sub(r"^import .*?;\s*$", "", s, flags=re.M)
    s = re.sub(r"^export (default )?", "", s, flags=re.M)
    code.append(f"// ---- {m} ----\n{s}")
html = open(os.path.join(page, "index.html")).read()
html = html.replace("/*SCRIPTS*/", "\n".join(code).replace("</script", "<\\/script"))
css = os.path.join(page, "phone.css")
html = html.replace("/*PHONE_CSS*/", open(css).read() if os.path.exists(css) else "")
backend = {"wasm64": "TCG wasm64 backend", "tci": "TCI"}.get(os.environ.get("BACKEND", "wasm64"), "TCG wasm64 backend")
html = html.replace("%BACKEND%", backend)


def git(*args):
    """Run git in the repository (owned by another user in the container)."""
    return subprocess.run(["git", "-c", "safe.directory=*", "-C", here, *args],
                          capture_output=True, text=True, check=True).stdout.strip()


# the commit the page and QEMU were built from, next to the GitHub link
REPO = "https://github.com/jetkvm-mini-qemu/jetkvm-mini-qemu.github.io"
try:
    full = git("rev-parse", "HEAD")
    dirty = git("status", "--porcelain", "--untracked-files=no") != ""
    label = full[:12] + ("-dirty" if dirty else "")
    title = "the emulator's commit" + (", with uncommitted changes" if dirty else "")
    commit = (f'<a id="commit" href="{REPO}/commit/{full}" target="_blank" '
              f'rel="noopener" title="{title}">{label}</a>')
except (OSError, subprocess.CalledProcessError):
    commit = '<span id="commit" title="built outside a git checkout">unknown</span>'
html = html.replace("<!--COMMIT-->", commit)
open(os.path.join(out, "index.html"), "w").write(html)
shutil.copy(os.path.join(page, "sw.js"), out)
for ext in ("js", "wasm"):
    shutil.copy(os.path.join(build, f"qemu-system-riscv32.{ext}"), out)


def pack(name, files):
    index, blobs, off = [], [], 0
    for fname, data in files:
        index.append({"name": fname, "offset": off, "size": len(data)})
        blobs.append(data)
        off += len(data)
    head = json.dumps({"files": index}).encode()
    raw = struct.pack("<I", len(head)) + head + b"".join(blobs)
    with gzip.open(os.path.join(out, name), "wb", compresslevel=9) as f:
        f.write(raw)


for old in ("jetkvm-ethernet.pack.gz", "jetkvm-wifi.pack.gz"):   # the packs with firmware, before
    if os.path.exists(os.path.join(out, old)):
        os.remove(os.path.join(out, old))
pack("esp32p4-rom.pack.gz", [("/share/esp32p4-rom.bin", open(rom, "rb").read())])
print(f"make-page.py: {out}")
