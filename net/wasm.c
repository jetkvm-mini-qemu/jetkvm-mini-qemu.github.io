/*
 * Network backend to the JavaScript of the page (Emscripten builds)
 *
 * "-netdev wasm,id=ID[,port=NAME]": each Ethernet frame goes through the
 * framed wasm port NAME (default ID, see util/wasm-port.c); the page
 * provides the network.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-types-net.h"
#include "net/net.h"
#include "clients.h"
#include "qemu/wasm-port.h"

typedef struct NetWasmState {
    NetClientState nc;
    WasmPort *port;
} NetWasmState;

static ssize_t net_wasm_receive(NetClientState *nc, const uint8_t *buf,
                                size_t size)
{
    NetWasmState *s = DO_UPCAST(NetWasmState, nc, nc);

    /* a full ring drops the frame, as a busy link would */
    wasm_port_write(s->port, buf, size);
    return size;
}

static bool net_wasm_from_page(void *opaque, const uint8_t *buf, size_t len)
{
    NetWasmState *s = opaque;

    if (!qemu_can_receive_packet(s->nc.peer)) {
        return false;
    }
    qemu_send_packet(&s->nc, buf, len);
    return true;
}

static void net_wasm_cleanup(NetClientState *nc)
{
    NetWasmState *s = DO_UPCAST(NetWasmState, nc, nc);

    if (s->port) {
        wasm_port_free(s->port);
        s->port = NULL;
    }
}

static NetClientInfo net_wasm_info = {
    .type = NET_CLIENT_DRIVER_WASM,
    .size = sizeof(NetWasmState),
    .receive = net_wasm_receive,
    .cleanup = net_wasm_cleanup,
};

int net_init_wasm(const Netdev *netdev, const char *name,
                  NetClientState *peer, Error **errp)
{
    const NetdevWasmOptions *opts = &netdev->u.wasm;
    const char *port = opts->port ? opts->port : name;
    NetClientState *nc;
    NetWasmState *s;

    nc = qemu_new_net_client(&net_wasm_info, peer, "wasm", name);
    s = DO_UPCAST(NetWasmState, nc, nc);
    s->port = wasm_port_new(port, true, net_wasm_from_page, s, errp);
    if (!s->port) {
        qemu_del_net_client(nc);
        return -1;
    }
    qemu_set_info_str(nc, "wasm port %s", port);
    return 0;
}
