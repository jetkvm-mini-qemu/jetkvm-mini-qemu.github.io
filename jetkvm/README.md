# JetKVM Mini emulator for the web

This repository is QEMU (upstream v11.2.0-rc4 and its history) with the
commits that emulate the JetKVM Mini and run it in a browser.

The official JetKVM Mini firmware, unmodified, running in QEMU compiled to
WebAssembly, in a browser tab. The page shows the device's web UI (with live
video, keyboard, mouse and audio over its WebRTC), its built-in display and
buttons, and QEMU's output. Both boards are emulated: JetKVM Mini
(Ethernet) and JetKVM Mini W (Wi-Fi, set up over Bluetooth from a phone the
page plays).

## Build and run

```sh
./build.sh      # builds in a podman container; the host needs only podman
./run.sh        # serves web/ on http://127.0.0.1:8090/ (needs python3)
```

`build.sh` runs itself in a container made from the `Dockerfile` (Debian,
Emscripten 5.0.2 and the libraries QEMU needs, built for wasm64) by
`container.sh`, on first use and whenever the Dockerfile changes. QEMU's
configure also fetches its `dtc` and `keycodemapdb` subprojects on the first
build. `./container.sh COMMAND` runs any other command in that container,
`./container.sh ./run.sh` for instance.

`build.sh` writes `web/`, a self-contained static folder:

| File | What |
|---|---|
| `index.html` | The page, its scripts and styles inline |
| `sw.js` | Its service worker (a file of its own, as browsers require) |
| `qemu-system-riscv32.js`, `.wasm` | QEMU |
| `esp32p4-rom.pack.gz` | The ESP32-P4 chip ROM |

Serve it from any web server, at any path (`https://example.com/some/dir/`
works as well as the root), over https or on http://localhost: browsers give
a service worker and SharedArrayBuffer only to secure contexts. The page
needs no special headers: its service worker adds the cross-origin isolation
headers. It needs a recent Chrome, Edge or Firefox (WebAssembly memory64).

To share it, host `web/` on any static https host: the emulator runs
entirely in each visitor's browser. On GitHub, `.github/workflows/pages.yml`
builds and publishes it on GitHub Pages at each push of the `master` branch
(set Settings > Pages > Source to "GitHub Actions"; the first run takes about
20 minutes, for the container image, which is then cached).

Options: `OUT=dir` (both; for build.sh, a folder under this one or the
current one), `PORT=`, `BIND=` (run.sh).

## Using the page

The page asks for the board first, then downloads the latest firmware
release and boots it. **Firmware...** (top right) lists the releases (from
the GitHub API, dev builds left out; 0.5.25 if GitHub does not answer) and takes an image of your own (a full
flash image, `jetkvm-mini-*-full-*.bin`, kept in the browser). Release
images come from JetKVM's update server,
`https://update.jetkvm.com/mini/<version>/skus/jetkvm-mini-{ethernet,wireless}/jetkvm-mini-full.bin`,
which allows cross-origin downloads; they are cached in the browser.

On the Wi-Fi board, the page plays the phone of the real setup
(jetkvm.com/wireless, Web Bluetooth): connect, enter the code shown on the
device screen, pick a network (the emulated networks' passwords are shown
when one is selected). Its web UI opens once the device is on the network.

URL options: `?board=ethernet|wifi` (skips the question),
`?fw=<version>|upload`, `?beep=0` (no test sound), `?fps=N` (HDMI frame
rate), `?debug` (logs the signaling and WebRTC traffic).

The emulation is slower than the hardware and than native QEMU: a slower
boot, a lower frame rate, some audio gaps, more so on a slow machine. Every
page load starts from a fresh flash (nothing is kept).

Known issue: rarely (2 boots in about 100 in Chrome, never with native
QEMU), the bootloader stops while it checks the app image. The cause is
not known yet; the page notices the silent console and restarts the
emulator, at most twice.

## How it works

- **QEMU**: the commits on top of v11.2.0-rc4 (`git log v11.2.0-rc4..`):
  - the ESP32-P4 support of Espressif's QEMU fork (P4 only),
  - the JetKVM Mini models and fixes: the boards, HDMI bridge and CSI
    capture, H.264 encoder, display, USB host with keyboard, mouse and a
    speaker playing a chime, ESP32-C5 Wi-Fi/Bluetooth over ESP-Hosted, PIE
    SIMD instructions, and the web backends below,
  - Kohei Tokunaga's "wasm: Add Wasm TCG backend based on wasm64" series
    (v4, January 2026) and a fix on top: hot code is compiled to
    WebAssembly modules, the rest interpreted,
  - then this folder and the build scripts.
- **`-chardev wasm`, `-netdev wasm`**: rings in the WebAssembly memory that
  the page reads and writes directly: serial console, display, Bluetooth
  air, Ethernet/Wi-Fi frames.
- **The page** (`jetkvm/page/`, assembled by `jetkvm/tools/make-page.py`):
  - `netstack.js`: a small TCP/IP stack (DHCP, ARP, TCP, HTTP and
    WebSocket client, the device's cookies) in place of a host network;
  - `sw.js`: the service worker, which sends the UI frame's requests to it
    and adds the isolation headers;
  - `webrtc.js`: an `RTCPeerConnection` for the UI frame (ICE, a DTLS 1.2
    server, SCTP data channels, SRTP, H.264 and Opus through WebCodecs),
    since a browser's own WebRTC cannot reach the emulated network;
  - `phone.js`: the Bluetooth setup phone; `firmware.js`: the firmware
    choice; `app.js`: the rest.

## License

QEMU and the changes to it: GPL-2.0-or-later (see `COPYING`). The
page and tools: GPL-2.0-or-later.
