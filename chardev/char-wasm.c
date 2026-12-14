/*
 * Character device to the JavaScript of the page (Emscripten builds)
 *
 * "-chardev wasm,id=NAME": the page reads and writes the bytes through the
 * wasm port NAME (see util/wasm-port.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "qemu/module.h"
#include "qemu/wasm-port.h"
#include "qom/object.h"

typedef struct WasmChardev {
    Chardev parent;
    WasmPort *port;
} WasmChardev;

#define TYPE_CHARDEV_WASM "chardev-wasm"
OBJECT_DECLARE_SIMPLE_TYPE(WasmChardev, CHARDEV_WASM)

/*
 * Give the frontend what it has room for (a UART takes up to its 128-byte
 * FIFO): the port offers the rest again later.
 */
static size_t wasm_chr_receive(void *opaque, const uint8_t *buf, size_t len)
{
    Chardev *chr = opaque;
    int n = qemu_chr_be_can_write(chr);

    if (n <= 0) {
        return 0;
    }
    len = MIN(len, (size_t)n);
    qemu_chr_be_write(chr, buf, len);
    return len;
}

static int wasm_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    return wasm_port_write(CHARDEV_WASM(chr)->port, buf, len);
}

static bool wasm_chr_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    WasmChardev *s = CHARDEV_WASM(chr);

    s->port = wasm_port_new(chr->label, false, wasm_chr_receive, chr, errp);
    if (!s->port) {
        return false;
    }
    qemu_chr_be_event(chr, CHR_EVENT_OPENED);
    return true;
}

static void wasm_chr_finalize(Object *obj)
{
    WasmChardev *s = CHARDEV_WASM(obj);

    if (s->port) {
        wasm_port_free(s->port);
    }
}

static void char_wasm_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = wasm_chr_open;
    cc->chr_write = wasm_chr_write;
}

static const TypeInfo char_wasm_type_info = {
    .name = TYPE_CHARDEV_WASM,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(WasmChardev),
    .instance_finalize = wasm_chr_finalize,
    .class_init = char_wasm_class_init,
};

static void register_types(void)
{
    type_register_static(&char_wasm_type_info);
}

type_init(register_types);
