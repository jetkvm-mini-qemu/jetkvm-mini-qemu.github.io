# AGENTS.md: working on the JetKVM Mini emulator

Everything needed to rebuild, run, debug and extend this project: QEMU with
models of the JetKVM Mini (ESP32-P4) and its ESP32-C5 radio, built natively
and for WebAssembly, and the web page that runs the official firmware with
it in a browser.

## Rules

- **Never modify the firmware.** The official JetKVM images run unmodified;
  anything that fails is fixed in the QEMU models (or the page), as real
  hardware would behave.
- One commit per change, each one building on its own. Commits are made as
  `JetKVM Mini QEMU <dev@jetkvm-mini-qemu.github.io>` with `git commit -s`
  (the repository's local git config). Kohei Tokunaga's wasm64 patches
  keep his Signed-off-by and a Link: to each patch on lore.
- Published at https://github.com/jetkvm-mini-qemu/jetkvm-mini-qemu.github.io, page at
  https://jetkvm-mini-qemu.github.io/ (GitHub Pages, `.github/workflows/pages.yml`).

## Repository

The history is one root commit, "Import QEMU v11.2.0-rc4" (QEMU's source
tree at that tag, without its history), then, in order:

1. `Remove AGENTS.md` (QEMU's own agent guidelines).
2. The ESP32-P4 support of Espressif's QEMU fork
   (https://github.com/espressif/qemu, branch `esp-develop-9.2.2-20261109`),
   P4 only, ported to the 11.2 APIs: m25p80 GigaDevice parts, a TLB flush on
   the owning CPU on IOMMU unmap, RISC-V hooks (mstatus WARL mask, mret hook,
   mtvec CLIC mode), SHA block functions, the Espressif RISC-V CPU
   (`target/riscv/esp_cpu.c`), the P4 peripherals by subsystem, the
   `esp32p4` machine and its ROM (`pc-bios/esp32p4-rom.bin`).
   11.2 API differences met: headers moved to `hw/core/` and `system/`;
   const Property arrays without `DEFINE_PROP_END_OF_LIST`; class_init
   takes `const void *data`; `CharBackend` became `CharFrontend`; CSR write
   callbacks take the return address; `has_work` lives in `SysemuCPUOps`;
   loader functions take an `Error **`.
3. The JetKVM Mini models and fixes (see "Hardware" below), the wasm
   chardev/netdev backends, the Emscripten fixes, and speed fixes.
4. Kohei Tokunaga's "wasm: Add Wasm TCG backend based on wasm64" v4
   (https://lore.kernel.org/qemu-devel/cover.1769407033.git.ktokunaga.mail@gmail.com/),
   32 of its 33 patches (the emsdk bump is not needed), conflicts resolved
   for 11.2 (configure/meson option text, `tcg.c`, `getpc.h`, `tcg.h`; the
   stubs for the removed `tcg/mips64` backend dropped; his `MAINTAINERS`
   lines were lost in the port), then one fix on top: the TCG operations
   added since (smax/smin/umax/umin, revbit, lea) declared unimplemented.
5. `jetkvm/` (page and tools), `build.sh`, `run.sh`, `container.sh`,
   `Dockerfile`, the GitHub Pages workflow, the README.

`git log --oneline <root>..` lists them; `git show <commit>` explains each.

## Building for the web

```sh
./build.sh    # in a podman container (Dockerfile); output: web/
./run.sh      # serves web/ on http://127.0.0.1:8090/
```

- `build.sh` restarts itself through `container.sh` unless
  `JETKVM_BUILD_CONTAINER` is set (the image sets it). The image (Debian
  trixie) holds Emscripten 5.0.2 (`/opt/emsdk`, the version upstream QEMU's
  `emsdk-wasm64-cross` container uses) and the wasm64 libraries
  (`/opt/wasm-deps`: zlib, libffi, glib 2.84, pixman, libgpg-error,
  libgcrypt; `jetkvm/tools/build-deps.sh`). `container.sh` rebuilds it when
  the Dockerfile or `build-deps.sh` changes.
- QEMU is configured in `build/wasm` with `--static --cpu=wasm64
  --enable-wasm64-32bit-address-limit --target-list=riscv32-softmmu
  --without-default-features --enable-gcrypt`, and link flags:
  `-sASYNCIFY=1 -sPROXY_TO_PTHREAD=1 -sTOTAL_MEMORY=2GB -sEXPORT_ES6=1
  -sSTACK_SIZE=4MB -sDEFAULT_PTHREAD_STACK_SIZE=4MB`, `HEAPU8` exported.
- `jetkvm/tools/make-page.py` bundles `jetkvm/page/*.js` into one
  `index.html` (imports/exports stripped), copies `sw.js` and QEMU, and packs
  the chip ROM in `esp32p4-rom.pack.gz` (u32 index length, JSON index
  `{files:[{name,offset,size}]}`, data; gzip). The firmware is not
  bundled.
- `web/` is static and relocatable: any path of any web server, over https
  or on localhost (the page needs a service worker and SharedArrayBuffer,
  which browsers give only to secure contexts). No special headers needed.
- `make-page.py` puts the commit it builds from in the page's header (12
  hex digits, linked to GitHub, `-dirty` with uncommitted changes).
- The Pages workflow keeps the container image in the Actions cache
  (`podman save` | zstd, 0.9 GB), keyed by `./container.sh --image-name`
  (the hash of the Dockerfile and `build-deps.sh`): it is made again only
  when those change, or when GitHub evicted it (a week unused).

## Building and running natively (for development and debugging)

```sh
mkdir -p build/native && cd build/native
../../configure --target-list=riscv32-softmmu --without-default-features \
    --enable-tcg --enable-slirp --enable-gcrypt --enable-hmp \
    --disable-werror --disable-docs --disable-user
ninja qemu-system-riscv32
```

Host packages: glib, pixman, libslirp, libgcrypt (Debian: `libglib2.0-dev
libpixman-1-dev libslirp-dev libgcrypt20-dev`), ninja, python3-venv.

Firmware images (full flash images, 12.6 MB, padded to 16 MiB with 0xff):

```sh
v=0.5.25   # releases: https://github.com/jetkvm/mini/releases (skip -dev ones)
curl -O https://update.jetkvm.com/mini/$v/skus/jetkvm-mini-ethernet/jetkvm-mini-full.bin
# Wi-Fi board: .../skus/jetkvm-mini-wireless/jetkvm-mini-full.bin
cp jetkvm-mini-full.bin flash.bin && truncate -s 16M flash.bin
```

Run (Ctrl-A X quits; every run should use a fresh copy of the image, the
firmware writes its NVS into it):

```sh
build/native/qemu-system-riscv32 -L pc-bios -nographic \
    -machine esp32p4,board=ethernet \
    -drive file=flash.bin,if=mtd,format=raw -serial mon:stdio \
    -nic user,hostfwd=tcp:<LAN-IP>:8082-:80 \
    -chardev socket,id=panel,path=/tmp/panel.sock,server=on,wait=off \
    -global st7789.chardev=panel
# Wi-Fi board: board=wifi, plus
#   -chardev socket,id=air,path=/tmp/ble.sock,server=on,wait=off
#   -global driver=esp32c5.hosted,property=ble-chardev,value=air
```

- The device is 10.0.2.15 and answers only to its own address: HTTP requests
  need `Host: 10.0.2.15` (and `Origin: http://10.0.2.15` for the UI's
  checks), else 421. `curl -H 'Host: 10.0.2.15' http://<LAN-IP>:8082/device/status`.
- WebRTC through slirp: the firmware sends ICE checks to the address the
  signaling came from; slirp maps host loopback to 10.0.2.2 and back to
  127.0.0.1, where a browser has no ICE socket. Forward on the LAN address
  and connect through it.
- Options (`-global`): `tc358743.width/height/fps` (HDMI mode, default
  1280x720@60; 640x480 to 1920x1080, 1080p up to 30 Hz),
  `driver=esp32p4.camera,property=image,value=pic.ppm` (binary PPM instead of
  the test card), `driver=esp32p4.usb_otg,property=beep,value=off` (silent
  speaker), `driver=esp32c5.hosted,property=networks,value="ssid:pw:rssi:ch;..."`
  (default QEMU-Home/jetkvm-home 2.4 GHz ch 6, QEMU-Office/jetkvm-office
  5 GHz ch 36, QEMU-Guest open ch 11), `driver=esp32p4.efuse,property=mac,...`
  (default 52:54:00:12:34:56, device id 525400123456).
- Environment of QEMU: `JETKVM_H264_DUMP=out.h264` (append the encoded
  stream; `ffmpeg -i out.h264 f.png`), `JETKVM_USB_DEBUG=1` (control
  transfers, HID reports). `-d guest_errors` logs failing GDMA descriptor
  chains and unimplemented registers.
- Panel chardev: the ST7789 picture out, `press <n>` / `release <n>` in
  (n: 0 = SW3 top, 1 = SW2 bottom; hold at least 150 ms, the firmware
  debounces). Bluetooth chardev: a line protocol for the radio
  (advertisements, connect/disconnect, L2CAP frames); see
  `hw/net/esp32c5_hosted.c` and `jetkvm/page/phone.js`, which plays the
  phone (ATT/GATT client, ESP protocomm Security 1: X25519, setup code
  hashed into the key, AES-256-CTR; network_provisioning messages).

## The firmware (to read, rebuild or symbolize; never to modify)

Source: https://github.com/jetkvm/mini (MIT), tag `release/0.5.25` (commit
`b7f62ad7`). Official images: its GitHub releases, `SHA256SUMS` included.

Rebuild as `tools/release_r2.sh` does:

```sh
git clone https://github.com/jetkvm/mini && cd mini && git checkout release/0.5.25
# the web UI, embedded in the image
(cd frontend/jetkvm-ui && podman run --rm -v $PWD:$PWD -w $PWD node:22.21.1-bookworm-slim \
    sh -c 'HUSKY=0 npm ci && npm run build:device -- --outDir dist-p4')
# each board: variant ethernet (SKU jetkvm-mini-ethernet) or wifi (jetkvm-mini-wireless)
podman run --rm -v $PWD:$PWD -w $PWD -e HOME=/tmp espressif/idf:v6.0.2 \
    idf.py -B build-release-ethernet -DSDKCONFIG=build-release-ethernet/sdkconfig \
    -DJETKVM_BOARD_VARIANT=ethernet -DPROJECT_VER=0.5.25 \
    -DJETKVM_WIFI_SETUP_LOG_CODE=0 -DJETKVM_MOCK_CLOUD_JWKS_URL= reconfigure build
# a fresh build dir may stop with "Run the build again" (TinyUSB patch): run it again
```

Outputs `jetkvm-mini.bin` (app), `jetkvm-mini-full.bin` (flash image),
`jetkvm-mini.elf` (symbols). Reproducibility, checked for 0.5.25: the
official UI was built with the lockfile of commit `f63bac4` (vite 8.0.3,
rolldown 1.0.0-rc.12), not the tag's; with it the UI is byte-identical, and
the app images differ only in compile time/date, app ELF SHA-256 and the
image checksum/SHA-256 trailer. Use the ELF of a local build only to read
code; its addresses match the official image only when the build is
identical (the panic handler prints the ELF SHA-256 prefix).
Release builds set `JETKVM_WIFI_SETUP_LOG_CODE=0` (the Wi-Fi setup code is not logged).

Firmware facts that matter for the models:
- ESP-IDF 6.0, FreeRTOS SMP on the P4's two cores; task WDT does not panic.
- `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE` is 2304: the `sys_evt` task has
  about 84 bytes to spare after the Wi-Fi join (it saves the network to NVS
  from the event handler), and in the browser it sometimes overflows
  ("A stack overflow in task sys_evt has been detected") and reboots; the
  saved network survives.
- Network endpoints: the update check (`api.jetkvm.com/releases`, 15 min
  after boot then hourly), cloud only after registration, NTP to
  `time.apple.com`; mDNS `jetkvm-<id>.local`.
- Wi-Fi setup screen states: advertising (`JetKVM_<6 digits>`), code (a
  random 6-digit code, rotated after 3 wrong tries), paired, joining.

## Hardware (what the models implement)

ESP32-P4 machine (`hw/riscv/esp32p4.c`, `-machine esp32p4,board=ethernet|wifi`):

| Block | Model | Notes |
|---|---|---|
| PSRAM user commands, MSPI1 `0x5008F000` | `hw/misc/esp32p4_psram_mem.c` | AP Memory 256 Mbit hex PSRAM (MR1 0x0D, MR2 density 7) |
| Non-cacheable L2MEM `0x8FF00000`, PSRAM `0x88000000` | `hw/riscv/esp32p4.c` | DMA descriptors live there |
| GPSPI2/3 | `hw/misc/esp32p4_gpspi.c` | transactions complete at once; bytes go to the panel with the D/C level |
| ST7789 240x240 panel + 2 buttons | `hw/display/st7789.c` | CASET/RASET/RAMWR, MADCTL, RGB565/666 |
| GPIO, 57 pads | `hw/gpio/esp32p4_gpio.c` | interrupts; pin-in/pin-out lines for board models |
| I2C0 `0x500C4000`, irq 44 | `hw/i2c/esp32_i2c.c` (p4 mode) | P4 opcodes, 8 command slots |
| TC358743 HDMI bridge, I2C 0x0f | `hw/misc/tc358743.c` | locked source, mode from properties |
| MIPI-CSI, ISP, DW-GDMA (`0x5009F000`, `0x500A1000`, `0x50081000`, irqs 24/100) | `hw/misc/esp32p4_camera.c` | 30 fps O_UYY_E_VYY frames; test card with a text box of USB keyboard input and a pointer square |
| H.264 core + DMA (`0x50084000`, `0x500A7000`, irq 126) | `hw/misc/esp32p4_h264.c` | lossless baseline encoder: Intra16x16 without residual or I_PCM, QP 0, P-frame skips; keeps the decoder's reconstruction when the 512 KB buffer is short |
| GDMA, AXI-GDMA | `hw/dma/esp_gdma.c`, `esp32p4_axi_gdma.c` | channel lookup by peripheral; full 32-bit P4 descriptor addresses (these two bugs froze AES-GCM) |
| Ethernet GMAC + IP101GRI PHY | `hw/net/esp32p4_emac.c` | enhanced descriptors; replaces open_eth; `-nic` selects it |
| USB OTG (DWC2 4.00a) device mode + built-in host | `hw/usb/esp32p4_usb_otg.c` | enumerates like a PC: HID keyboard/abs mouse/mouse, UAC2 speaker fed a chime every 2 s (one packet per 125 us microframe; late audio is delayed, never skipped; the tick never runs in the past, so a host slower than a tick per microframe still boots; a guest slower than a microframe per packet, as in a phone's browser, gets packets further apart by the cube of its slowness, else its usb_audio task starves the boot) |
| SD/MMC host (DW MSHC + IDMAC), 2 slots | `hw/sd/esp32p4_sdmmc.c` | slot 1 holds the C5 on the Wi-Fi board |
| ESP32-C5 (ESP-Hosted-MCU 2.12 over SDIO) | `hw/net/esp32c5_hosted.c` | RPCs answered, simulated APs, station frames to `-nic`, BLE controller (HCI for NimBLE) |
| PIE SIMD (26 instructions) | `target/riscv/tcg/esp_pie.c` | 128-bit ld/st, MAC into the 40-bit XACC, FreeRTOS save/restore; lazily enabled through EXT_ILL as on the chip |
| eFuse | `hw/nvram/esp32p4_efuse.c` | factory MAC property |
| Timer group watchdogs (MWDT) | `hw/timer/esp_timg.c` | a stage acts only after 5 s of healthy host time (each vCPU probed every 10 ms): a busy or slow host does not trip the interrupt WDT; real hangs are caught 5 s late |

Board pins: panel on GPSPI2 (MOSI 3, SCLK 13, RST 21, CS 22, backlight 4,
D/C 20 on Ethernet, 14 on Wi-Fi); buttons active low: SW3 GPIO23 (Ethernet)
or 17 (Wi-Fi), SW2 GPIO47. C5 on SD/MMC slot 1 (4-bit SDIO): EN GPIO9, BOOT
GPIO7, interrupt on DAT1 = GPIO21. HDMI bridge reset 32, interrupt 33.

Not modelled: PPA (local HDMI preview on the panel), LEDC backlight level,
TF card contents, SoftAP, BLE SMP pairing, USB mass storage/microphone use,
keyboard LED reports.

## The web page (`jetkvm/page/`)

- `ports.js` + QEMU's `-chardev wasm` / `-netdev wasm` (`util/wasm-port.c`,
  `chardev/char-wasm.c`, `net/wasm.c`): SPSC rings in the wasm memory, a
  table at `qemu_wasm_port_table()`, polled every 4 ms: serial, panel, the
  Bluetooth air, Ethernet frames.
- `netstack.js`: the host side of the network: DHCP, ARP, ICMP, DNS
  (NXDOMAIN), a TCP client, HTTP and WebSocket clients, and the device's
  cookies (a service worker can neither see `Cookie` nor store
  `Set-Cookie`). A DHCP DISCOVER after the lease means the device restarted:
  connections are aborted, the UI reloads once the web server answers.
- `sw.js`: adds COOP/COEP/CORP (cross-origin isolation for
  SharedArrayBuffer) and sends the UI frame's requests (nested clients, and
  navigations under `dev/`) to the page, which forwards them to the device.
- `webrtc.js`: an `RTCPeerConnection` for the UI frame, since a browser's
  WebRTC cannot reach the emulated network: ICE (controlling, STUN), a DTLS
  1.2 server (ECDHE-ECDSA-AES128-GCM, use_srtp, a self-signed P-256
  certificate), SCTP + DCEP (libpeer is the SCTP client), SRTP, H.264 and
  Opus through WebCodecs. The UI polls `pc.sctp.state === 'connected'` and
  drops the session after 10 s otherwise.
  The offer comes from a real RTCPeerConnection; when the browser has no
  H.264 of its own (Firefox without its OpenH264 plugin), H.264 is added to
  it, and `RTCRtpReceiver.getCapabilities('video')` reports it in the UI
  frame, since WebCodecs decodes it (else the device sends no video and the
  UI says "The browser cannot decode this video"). Without
  `MediaStreamTrackGenerator` (Firefox), frames are drawn on a canvas whose
  captured stream is the video track.
- `index.html`: the header (the title links back to the start screen, the
  commit, GitHub), the UI frame, the device's display and buttons, the
  console; below 900 px (phones) one scrolling column instead of two.
- `app.js`: start screen (board choice), QEMU arguments, UI frame (the shim
  makes the frame think it is at its site's root; full navigations that
  leave the page's folder are brought back under `dev/`), boot watchdog
  (bootloader silent for 30 s of the page's own running time: restart,
  twice at most; the app is not watched, on a phone its first NVS setup
  is silent for more than 15 s).
- `firmware.js`: release list from the GitHub API (10 min cache, 0.5.25 if
  GitHub does not answer), images from `update.jetkvm.com` (CORS), Cache
  Storage, uploads in IndexedDB (`?fw=upload`). URL: `?board=`, `?fw=`,
  `?beep=0`, `?fps=N`, `?debug`.
- `phone.js`: the Bluetooth setup phone.

Emscripten pitfalls met: an indirect call through a pointer of another type
traps (glib's `g_queue_clear_full()`, the SHA wrappers); the default 64 KB
pthread stack overflows (4 MB); `ppoll()` is declared but fails, so
`qemu_poll_ns()` waits on a futex woken by event notifiers; `longjmp` is a
JavaScript exception (cpu_loop_exit is costly: TBs end after an I/O
instruction that rewound them).

## Testing

There is no automated suite; changes are checked by driving the page (or
the native build) in headless Chrome and Firefox with Playwright (in
Firefox, `keyboard.type()` loses Shift: hold it with `keyboard.down`):
- boot: status "ready" within seconds (`?board=ethernet&fw=0.5.25`), from a
  subfolder of a plain static server too (relocation);
- Ethernet: "Set up your JetKVM" > No Password (or a password, then log in
  again after clearing the page's cookies) > video element playing 1280x720;
  type into the video, the text appears in the test card;
- Wi-Fi: Connect, read the code from the panel canvas, a wrong code, the
  right one, a wrong password, join QEMU-Office, then the UI over Wi-Fi;
- audio: Audio > Turn on, then capture the decoded samples of the track
  (a chime: E5 then C5 every 2 s, no discontinuities);
- WebRTC stability: one session for minutes (no "No data channel after
  10 s" reconnects), `?debug` logs the signaling;
- boots in a row: the known bootloader hang (about 1 in 30, browser only)
  must stay rare;
- phone: the same Ethernet flow with Playwright's `devices['Pixel 7']`
  (412 px wide, mobile user agent), the UI full width; and
  with the browser on a fraction of a CPU core (`taskset` with busy loops
  on the same core) for a slow device.

Native profiling: `perf record` on `qemu-system-riscv32`; wasm: Node 24 with
`--cpu-prof` on the module (Node 22 needs `--experimental-wasm-memory64`).

## Known problems

- In the browser only, about 1 boot in 30 stops in the bootloader while it
  checks the app image (after "segment 7"): cause unknown (the SHA model
  completes synchronously). The page restarts the emulator.
- The firmware's `sys_evt` stack overflow after a Wi-Fi join (above).
- The flash is not kept between page loads.
- Speed: the wasm backend is far slower than native QEMU; remaining costs
  include the USB host's 1 ms tick and the test card redraw on every frame.
