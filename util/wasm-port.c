/*
 * Byte and frame channels between QEMU and the JavaScript of the page,
 * for Emscripten builds
 *
 * Each port has two single-producer single-consumer rings in the wasm
 * memory, which the page reads and writes directly (the memory is a
 * SharedArrayBuffer). A table of the ports is at the address returned by
 * qemu_wasm_port_table():
 *
 *   u32 magic ("QWP1"), u32 count, then 16 entries of 48 bytes:
 *     char name[32]; u32 framed; u32 to_page; u32 from_page; u32 reserved
 *
 * and each ring (to_page, from_page are their addresses) is:
 *
 *   u32 size (a power of two), u32 head (bytes written, ever),
 *   u32 tail (bytes read, ever), u32 reserved, then size bytes of data.
 *
 * The writer only moves head, the reader only tail, both with release
 * stores after the data. A framed port carries each frame as a 32-bit
 * little-endian length followed by the frame.
 *
 * The page cannot wake QEMU's main loop, so incoming data is polled by a
 * realtime timer, every millisecond while data flows and every 4 ms when
 * idle.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/wasm-port.h"
#include <emscripten.h>

#define WASM_PORT_MAX       16
#define WASM_PORT_RING_SIZE (1 << 20)
#define WASM_PORT_MAGIC     0x31505751 /* "QWP1" */

typedef struct WasmRing {
    uint32_t size;
    uint32_t head;
    uint32_t tail;
    uint32_t reserved;
    uint8_t data[];
} WasmRing;

typedef struct WasmPortDesc {
    char name[32];
    uint32_t framed;
    uint32_t to_page;
    uint32_t from_page;
    uint32_t reserved;
} WasmPortDesc;

struct WasmPort {
    int index;
    bool framed;
    WasmRing *out, *in;
    WasmPortReceive receive;
    void *opaque;
    uint8_t *frame;         /* framed input: the frame being delivered */
};

static struct {
    uint32_t magic;
    uint32_t count;
    WasmPortDesc ports[WASM_PORT_MAX];
} wasm_port_table;

static WasmPort *wasm_ports[WASM_PORT_MAX];
static QEMUTimer *wasm_port_timer;

EMSCRIPTEN_KEEPALIVE uint32_t qemu_wasm_port_table(void);
EMSCRIPTEN_KEEPALIVE uint32_t qemu_wasm_port_table(void)
{
    return (uint32_t)(uintptr_t)&wasm_port_table;
}

static WasmRing *ring_new(void)
{
    WasmRing *r = g_malloc0(sizeof(WasmRing) + WASM_PORT_RING_SIZE);

    r->size = WASM_PORT_RING_SIZE;
    return r;
}

static uint32_t ring_used(WasmRing *r)
{
    return qatomic_load_acquire(&r->head) - qatomic_read(&r->tail);
}

static uint32_t ring_space(WasmRing *r)
{
    return r->size - (qatomic_read(&r->head) - qatomic_load_acquire(&r->tail));
}

/* copy out of the ring without consuming, from offset @off past tail */
static void ring_peek(WasmRing *r, uint32_t off, uint8_t *buf, uint32_t len)
{
    uint32_t pos = (qatomic_read(&r->tail) + off) & (r->size - 1);
    uint32_t first = MIN(len, r->size - pos);

    memcpy(buf, r->data + pos, first);
    memcpy(buf + first, r->data, len - first);
}

static void ring_put(WasmRing *r, uint32_t off, const uint8_t *buf,
                     uint32_t len)
{
    uint32_t pos = (qatomic_read(&r->head) + off) & (r->size - 1);
    uint32_t first = MIN(len, r->size - pos);

    memcpy(r->data + pos, buf, first);
    memcpy(r->data, buf + first, len - first);
}

size_t wasm_port_space(WasmPort *port)
{
    return ring_space(port->out);
}

size_t wasm_port_write(WasmPort *port, const uint8_t *buf, size_t len)
{
    WasmRing *r = port->out;
    uint32_t space = ring_space(r);

    if (port->framed) {
        uint8_t hdr[4];

        if (len + 4 > space) {
            return 0;
        }
        stl_le_p(hdr, len);
        ring_put(r, 0, hdr, 4);
        ring_put(r, 4, buf, len);
        qatomic_store_release(&r->head, r->head + 4 + len);
        return len;
    }
    len = MIN(len, space);
    ring_put(r, 0, buf, len);
    qatomic_store_release(&r->head, r->head + len);
    return len;
}

/* deliver what the page sent; returns true if anything was taken */
static bool wasm_port_poll_one(WasmPort *port)
{
    WasmRing *r = port->in;
    bool progress = false;

    for (;;) {
        uint32_t used = ring_used(r);
        uint8_t buf[4096];
        uint32_t len;

        if (!used) {
            break;
        }
        if (port->framed) {
            uint8_t hdr[4];

            if (used < 4) {
                break;
            }
            ring_peek(r, 0, hdr, 4);
            len = ldl_le_p(hdr);
            if (len > r->size - 4 || used < 4 + len) {
                break;      /* the page is still writing it */
            }
            port->frame = g_realloc(port->frame, MAX(len, 1));
            ring_peek(r, 4, port->frame, len);
            if (port->receive(port->opaque, port->frame, len) != len) {
                break;
            }
            qatomic_store_release(&r->tail, r->tail + 4 + len);
        } else {
            len = MIN(used, sizeof(buf));
            ring_peek(r, 0, buf, len);
            len = MIN(port->receive(port->opaque, buf, len), len);
            if (!len) {
                break;
            }
            qatomic_store_release(&r->tail, r->tail + len);
        }
        progress = true;
    }
    return progress;
}

static void wasm_port_poll(void *opaque)
{
    bool progress = false;

    for (int i = 0; i < WASM_PORT_MAX; i++) {
        if (wasm_ports[i]) {
            progress |= wasm_port_poll_one(wasm_ports[i]);
        }
    }
    timer_mod(wasm_port_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              (progress ? 1 : 4));
}

WasmPort *wasm_port_new(const char *name, bool framed,
                        WasmPortReceive receive, void *opaque, Error **errp)
{
    WasmPortDesc *d;
    WasmPort *port;
    int i;

    for (i = 0; i < WASM_PORT_MAX && wasm_ports[i]; i++) {
        /* find a free slot */
    }
    if (i == WASM_PORT_MAX) {
        error_setg(errp, "too many wasm ports (%d at most)", WASM_PORT_MAX);
        return NULL;
    }
    if (strlen(name) >= sizeof(d->name)) {
        error_setg(errp, "wasm port name '%s' is too long", name);
        return NULL;
    }

    port = g_new0(WasmPort, 1);
    port->index = i;
    port->framed = framed;
    port->out = ring_new();
    port->in = ring_new();
    port->receive = receive;
    port->opaque = opaque;
    wasm_ports[i] = port;

    d = &wasm_port_table.ports[i];
    pstrcpy(d->name, sizeof(d->name), name);
    d->framed = framed;
    d->to_page = (uint32_t)(uintptr_t)port->out;
    d->from_page = (uint32_t)(uintptr_t)port->in;
    wasm_port_table.magic = WASM_PORT_MAGIC;
    qatomic_store_release(&wasm_port_table.count,
                          MAX(wasm_port_table.count, i + 1));

    if (!wasm_port_timer) {
        wasm_port_timer = timer_new_ms(QEMU_CLOCK_REALTIME, wasm_port_poll,
                                       NULL);
        timer_mod(wasm_port_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    }
    return port;
}

void wasm_port_free(WasmPort *port)
{
    WasmPortDesc *d = &wasm_port_table.ports[port->index];

    memset(d, 0, sizeof(*d));
    wasm_ports[port->index] = NULL;
    g_free(port->out);
    g_free(port->in);
    g_free(port->frame);
    g_free(port);
}
