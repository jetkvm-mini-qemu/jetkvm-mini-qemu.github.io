/*
 * Byte and frame channels between QEMU and the JavaScript of the page,
 * for Emscripten builds
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QEMU_WASM_PORT_H
#define QEMU_WASM_PORT_H

typedef struct WasmPort WasmPort;

/*
 * Called from the main loop with what the page sent: a run of bytes, or
 * one whole frame for a framed port. Returns how much it took: for a byte
 * stream, the first bytes (what the consumer has room for), the rest is
 * offered again later; a frame is taken whole (len) or not at all (0).
 */
typedef size_t (*WasmPortReceive)(void *opaque, const uint8_t *buf,
                                  size_t len);

/*
 * A port named @name: the page finds it in the table returned by
 * qemu_wasm_port_table(). A framed port carries whole frames (network
 * packets), an unframed one a byte stream.
 */
WasmPort *wasm_port_new(const char *name, bool framed,
                        WasmPortReceive receive, void *opaque, Error **errp);
void wasm_port_free(WasmPort *port);

/*
 * Queue data for the page. A byte stream port takes what fits and returns
 * that count; a framed port takes the whole frame or nothing (0).
 */
size_t wasm_port_write(WasmPort *port, const uint8_t *buf, size_t len);

/* Free space for the page, in bytes (a frame also takes 4 bytes) */
size_t wasm_port_space(WasmPort *port);

#endif
