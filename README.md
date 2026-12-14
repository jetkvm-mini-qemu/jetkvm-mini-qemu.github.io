# Web based emulator for [JetKVM Mini](https://jetkvm.com/jetkvm-mini)

**Try it: https://jetkvm-mini-qemu.github.io/**

This repository is a fork of QEMU with additional changes that emulate the
JetKVM Mini (ethernet and Wi-Fi models) and run it in a browser using
WebAssembly. It supports running unmodified JetKVM Mini firmwares.

![The emulator in a browser: the device's web UI with the emulated HDMI input, its display and buttons, and QEMU's output](demo.png)

## Build and run

```sh
./build.sh      # builds in a podman container; the host needs only podman
./run.sh        # serves web/ on http://127.0.0.1:8090/ (needs python3)
```

`build.sh` produces `web/`, self-contained, that can be served anywhere.

## Disclaimer

This is an independent project, not affiliated with, endorsed by or
supported by [JetKVM](https://jetkvm.com/). JetKVM, JetKVM Mini, their
names, logos, hardware and firmware are the intellectual property of
JetKVM, which keeps all rights to them. The firmware is not distributed
in this repository nor on the page: the page downloads the official
images from JetKVM's update server.

## Credits

- [QEMU](https://www.qemu.org/), upstream v11.2.0-rc4
  ([gitlab.com/qemu-project/qemu](https://gitlab.com/qemu-project/qemu)),
  the base of this repository.
- [Espressif's QEMU](https://github.com/espressif/qemu): the ESP32-P4
  support (chip, peripherals, ROM), imported here.
- Kohei Tokunaga's WebAssembly TCG backend,
  ["wasm: Add Wasm TCG backend based on wasm64" (v4)](https://lore.kernel.org/qemu-devel/cover.1769407033.git.ktokunaga.mail@gmail.com/),
  which runs QEMU's generated code as WebAssembly.

## License

QEMU and the changes to it: GPL-2.0-or-later (see `COPYING`). The
page and tools: GPL-2.0-or-later.
