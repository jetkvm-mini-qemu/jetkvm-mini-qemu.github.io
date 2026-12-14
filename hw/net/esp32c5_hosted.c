/*
 * ESP32-C5 Wi-Fi coprocessor running ESP-Hosted-MCU, on an SDIO slot of the
 * ESP32-P4 SD/MMC host (JetKVM Mini W).
 *
 * The model is what the P4's ESP-Hosted host driver (2.12.x) talks to:
 *
 *  - an SDIO card that answers once the C5 runs its application: EN (reset,
 *    high = running) rising with BOOT high. A boot with BOOT low is the ROM
 *    download mode, not modelled: the card then does not answer, and the
 *    host's ROM-loader provisioning attempt fails at once. The card's
 *    interrupt is level on the SDMMC slot and low on DAT1 ("dat1" GPIO out),
 *    which the host reads before waiting for one.
 *  - CCCR/FBR/CIS, function 1 with the ESP32 SDIO slave host registers
 *    (interrupt raw/status/clear/enable, receive buffer tokens, cumulative
 *    packet length, host-to-slave interrupt in scratch register 7), and its
 *    data window: a host write ending at 0x1F800 completes a packet to the
 *    slave, a host read ending there takes one packet from the slave,
 *  - ESP-Hosted: the 12-byte payload header, the private INIT event when the
 *    host opens the data path, the RPC endpoint (protobuf Rpc messages in
 *    "RPCRsp"/"RPCEvt" TLVs on the serial interface): every request gets a
 *    response; the Wi-Fi ones act on a simulated radio,
 *  - a simulated radio: a scan finds the networks of the "networks"
 *    property ("ssid:password:rssi:channel;...", empty password = open);
 *    connecting needs the right password. Once connected, station frames are
 *    bridged to the QEMU network backend of this NIC (e.g. -nic user).
 *    Scans honour the requested channel (the JetKVM provisioning walks
 *    them one at a time).
 *  - the BLE controller, HCI over the hosted transport (H4 type in the
 *    payload header towards the slave, first payload byte towards the
 *    host): enough of the command set for NimBLE as a peripheral, legacy
 *    advertising, one connection, ACL with flow control. The radio side is
 *    the "ble-chardev" chardev, a line protocol for a central (a phone):
 *      from QEMU  adv <adv data hex|-> <scan response hex|->, advstop,
 *                 connected, disconnected <reason>, l2cap <cid> <hex>
 *      to QEMU    connect, disconnect, l2cap <cid> <hex>, state
 *    A connection is reported encrypted at once (Encryption Change, no SMP
 *    pairing): the air between QEMU and the phone needs no protection, and
 *    the services that require an encrypted link then work.
 *    jetkvm/page/phone.js (the web page's setup phone) is such a central.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "net/net.h"
#include "hw/sd/esp32p4_sdmmc.h"
#include "hw/net/esp32c5_hosted.h"
#include "chardev/char-fe.h"
#include "hw/core/qdev-properties-system.h"
#include "qemu/guest-random.h"

/* ---------------- constants ---------------- */

#define CMD53_END           0x1F800
#define RX_BUFFER_SIZE      1536        /* slave receive buffer */
#define MAX_PKT             1536        /* transport buffer */
#define HDR_LEN             12

#define REG_TOKEN_RDATA     0x44
#define REG_INT_RAW         0x50
#define REG_INT_ST          0x58
#define REG_PACKET_LEN      0x60
#define REG_SCRATCH7        0x8c        /* host -> slave interrupt */
#define REG_INT_CLR         0xd4
#define REG_HOST_INT_ENA    0xdc
#define INT_NEW_PACKET      (1u << 23)

enum { IF_STA = 1, IF_AP = 2, IF_SERIAL = 3, IF_HCI = 4, IF_PRIV = 5 };
enum { HOST_OPEN_DATA_PATH, HOST_CLOSE_DATA_PATH, HOST_RESET };
#define FLAG_MORE_FRAGMENT  (1u << 0)

/* RPC */
enum { RPC_REQ = 1, RPC_RESP = 2, RPC_EVENT = 3 };
#define RPC_RESP_OFFSET     256
#define EV_ESP_INIT         769
#define EV_WIFI_NO_ARGS     773
#define EV_STA_SCAN_DONE    774
#define EV_STA_CONNECTED    775
#define EV_STA_DISCONNECTED 776

enum {
    WIFI_EVENT_SCAN_DONE = 1, WIFI_EVENT_STA_START = 2, WIFI_EVENT_STA_STOP = 3,
    WIFI_EVENT_AP_START = 12, WIFI_EVENT_AP_STOP = 13,
};
#define REASON_ASSOC_LEAVE          8
#define REASON_4WAY_HANDSHAKE_TIMEOUT 15
#define REASON_NO_AP_FOUND          201
#define ESP_ERR_WIFI_NOT_CONNECT    0x300a

#define MAX_NETWORKS 8

typedef struct C5Network {
    char ssid[33];
    char password[65];
    int rssi;
    int channel;
} C5Network;

typedef enum { C5_OFF, C5_DOWNLOAD, C5_APP } C5Mode;

struct Esp32C5HostedState {
    DeviceState parent_obj;

    NICState *nic;
    NICConf conf;
    Esp32P4SdmmcState *sdmmc;
    uint32_t slot;
    char *networks_prop;
    QEMUTimer *scan_timer, *connect_timer;

    /* pins */
    bool en, boot;
    C5Mode mode;

    /* SDIO card */
    uint8_t io_enable, int_enable, bus_if, speed;
    uint16_t blksize[3];
    struct {
        bool active, write, inc;
        int fn;
        uint32_t addr;
        uint32_t len;
    } xfer;

    /* slave host registers */
    uint32_t int_raw, int_ena;
    uint8_t scratch[0x100];
    uint32_t rx_buffers_used;       /* receive buffers taken by host writes */
    uint32_t packet_len;            /* cumulative bytes queued to the host */

    /* slave -> host packets */
    GQueue to_host;
    GByteArray *cur;                /* packet being read by the host */
    uint32_t cur_off;
    /* host -> slave */
    GByteArray *rx;
    GByteArray *serial;             /* fragmented serial payload */

    /* ESP-Hosted / RPC */
    bool data_path;
    /* simulated radio */
    C5Network net[MAX_NETWORKS];
    int nnet;
    int wifi_mode;
    bool started;
    uint8_t sta_ssid[33];
    uint8_t sta_password[65];
    int connected;                  /* network index, -1 if not */
    uint32_t scan_id;
    int scan_hits[MAX_NETWORKS];  /* networks the last scan found */
    int nscan_hits;

    /* BLE controller (HCI over the hosted transport) and its "air" */
    qemu_irq dat1;                  /* SDIO DAT1 level, as the host sees it */
    CharFrontend air;
    char air_line[1200];
    int air_len;
    uint8_t adv_data[31], scan_rsp[31];
    uint8_t adv_len, scan_rsp_len;
    bool adv_enabled;
    bool ble_connected;
    GByteArray *acl_rx;             /* L2CAP frame being reassembled */
};

/* Bounds on what the host or the phone can make the model buffer */
#define MAX_TO_HOST         256         /* packets waiting for the host */
#define MAX_HOST_PACKET     (64 * 1024) /* one host write, one serial message */

static void c5_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void c5_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    info_report("esp32c5: %s", msg);
}

static bool c5_debug(void)
{
    static int on = -1;
    if (on < 0) {
        on = getenv("JETKVM_C5_DEBUG") != NULL;
    }
    return on;
}

/* ---------------- protobuf ---------------- */

static void pb_varint(GByteArray *b, uint64_t v)
{
    do {
        uint8_t c = v & 0x7f;
        v >>= 7;
        if (v) {
            c |= 0x80;
        }
        g_byte_array_append(b, &c, 1);
    } while (v);
}

static void pb_uint(GByteArray *b, int field, uint64_t v)
{
    if (v) {
        pb_varint(b, (uint64_t)field << 3);
        pb_varint(b, v);
    }
}

static void pb_int(GByteArray *b, int field, int64_t v)
{
    pb_uint(b, field, (uint64_t)v);      /* int32: negative as 10 bytes */
}

static void pb_bytes(GByteArray *b, int field, const void *data, size_t len)
{
    pb_varint(b, ((uint64_t)field << 3) | 2);
    pb_varint(b, len);
    g_byte_array_append(b, data, len);
}

static void pb_sub(GByteArray *b, int field, GByteArray *sub)
{
    pb_bytes(b, field, sub->data, sub->len);
}

typedef struct PbField {
    int num;
    int wt;
    uint64_t v;
    const uint8_t *p;
    size_t len;
} PbField;

/* A varint; false if the message ends inside it or it is over 10 bytes */
static bool pb_get_varint(const uint8_t **p, const uint8_t *end, uint64_t *out)
{
    uint64_t v = 0;

    for (int shift = 0; shift < 64; shift += 7) {
        if (*p >= end) {
            return false;
        }
        uint8_t c = *(*p)++;
        v |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) {
            *out = v;
            return true;
        }
    }
    return false;
}

static bool pb_next(const uint8_t **p, const uint8_t *end, PbField *f)
{
    uint64_t key, v;

    if (!pb_get_varint(p, end, &key)) {
        return false;
    }
    f->num = key >> 3;
    f->wt = key & 7;
    f->v = 0;
    f->p = NULL;
    f->len = 0;
    switch (f->wt) {
    case 0:
        return pb_get_varint(p, end, &f->v);
    case 2:
        if (!pb_get_varint(p, end, &v) || v > (uint64_t)(end - *p)) {
            return false;
        }
        f->p = *p;
        f->len = v;
        *p += v;
        return true;
    case 5:
    case 1: {
        size_t n = f->wt == 5 ? 4 : 8;
        if ((size_t)(end - *p) < n) {
            return false;
        }
        *p += n;
        return true;
    }
    default:
        return false;
    }
}

/* Find field @num in a message; true if present */
static bool pb_find(const uint8_t *msg, size_t len, int num, PbField *out)
{
    const uint8_t *p = msg, *end = msg + len;
    PbField f;
    while (pb_next(&p, end, &f)) {
        if (f.num == num) {
            *out = f;
            return true;
        }
    }
    return false;
}

/* ---------------- slave -> host packets ---------------- */

static void c5_update_irq(Esp32C5HostedState *s)
{
    bool level = s->mode == C5_APP && (s->int_raw & s->int_ena) &&
                 (s->int_enable & 0x01) && (s->int_enable & 0x02);
    if (s->sdmmc) {
        esp32p4_sdmmc_set_card_irq(s->sdmmc, s->slot, level);
    }
    /* DAT1 doubles as the active-low SDIO interrupt line: the host reads it
     * before waiting, so it must idle high. */
    qemu_set_irq(s->dat1, !level);
}

static void c5_queue_packet(Esp32C5HostedState *s, uint8_t if_type,
                            uint8_t flags, uint8_t pkt_type,
                            const uint8_t *data, size_t len)
{
    if (s->mode != C5_APP || g_queue_get_length(&s->to_host) >= MAX_TO_HOST) {
        return;
    }
    GByteArray *b = g_byte_array_sized_new(HDR_LEN + len);
    uint8_t h[HDR_LEN] = { 0 };

    h[0] = if_type & 0xf;
    h[1] = flags;
    h[2] = len;
    h[3] = len >> 8;
    h[4] = HDR_LEN;
    h[11] = pkt_type;
    g_byte_array_append(b, h, HDR_LEN);
    g_byte_array_append(b, data, len);
    uint16_t sum = 0;
    for (size_t i = 0; i < b->len; i++) {
        sum += b->data[i];
    }
    b->data[6] = sum;
    b->data[7] = sum >> 8;
    g_queue_push_tail(&s->to_host, b);
    s->packet_len = (s->packet_len + b->len) & 0xfffff;
    s->int_raw |= INT_NEW_PACKET;
    c5_update_irq(s);
}

/* A serial (RPC) message, fragmented to the transport size */
static void c5_send_serial(Esp32C5HostedState *s, const char *ep,
                           GByteArray *payload)
{
    GByteArray *t = g_byte_array_new();
    uint8_t hdr[3];
    size_t eplen = strlen(ep);

    hdr[0] = 1; hdr[1] = eplen; hdr[2] = eplen >> 8;
    g_byte_array_append(t, hdr, 3);
    g_byte_array_append(t, (const uint8_t *)ep, eplen);
    hdr[0] = 2; hdr[1] = payload->len; hdr[2] = payload->len >> 8;
    g_byte_array_append(t, hdr, 3);
    g_byte_array_append(t, payload->data, payload->len);

    const size_t frag = MAX_PKT - HDR_LEN;
    for (size_t off = 0; off < t->len; off += frag) {
        size_t n = MIN(frag, t->len - off);
        c5_queue_packet(s, IF_SERIAL,
                        off + n < t->len ? FLAG_MORE_FRAGMENT : 0, 0,
                        t->data + off, n);
    }
    g_byte_array_free(t, true);
}

static void c5_rpc_send(Esp32C5HostedState *s, int type, int id, uint32_t uid,
                        GByteArray *body)
{
    g_autoptr(GByteArray) m = g_byte_array_new();
    pb_uint(m, 1, type);
    pb_uint(m, 2, id);
    pb_uint(m, 3, uid);
    pb_sub(m, id, body);
    c5_send_serial(s, type == RPC_EVENT ? "RPCEvt" : "RPCRsp", m);
}

static void c5_event(Esp32C5HostedState *s, int id, GByteArray *body)
{
    c5_rpc_send(s, RPC_EVENT, id, 0, body);
}

static void c5_wifi_event(Esp32C5HostedState *s, int event_id)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    pb_int(b, 2, event_id);
    c5_event(s, EV_WIFI_NO_ARGS, b);
}

/* ---------------- ESP-Hosted start ---------------- */

static void c5_send_init(Esp32C5HostedState *s)
{
    /* esp_priv_event: type INIT (0x22), length, TLVs */
    uint8_t ev[64];
    int n = 2;
    const uint32_t fw = (2 << 16) | (12 << 8) | 3;    /* ESP-Hosted-MCU 2.12.3 */
    const uint32_t cap_ext = (1 << 4) | (1 << 5);     /* WLAN, BT on transport */

    ev[0] = 0x22;
#define TLV1(t, v) do { ev[n++] = (t); ev[n++] = 1; ev[n++] = (v); } while (0)
    TLV1(0x12, 0x17);           /* chip id: ESP32-C5 */
    TLV1(0x18, 0);              /* SDIO packet mode */
    TLV1(0x11, 0x01 | 0x04 | 0x08);   /* WLAN + BT (BLE only) over SDIO */
    TLV1(0x13, 0);              /* no raw throughput test */
    TLV1(0x15, 20);             /* TX queue */
    TLV1(0x14, 20);             /* RX queue */
#undef TLV1
    ev[n++] = 0x16; ev[n++] = 4;
    ev[n++] = cap_ext; ev[n++] = cap_ext >> 8; ev[n++] = 0; ev[n++] = 0;
    ev[n++] = 0x17; ev[n++] = 4;
    ev[n++] = fw & 0xff; ev[n++] = (fw >> 8) & 0xff;
    ev[n++] = (fw >> 16) & 0xff; ev[n++] = fw >> 24;
    ev[1] = n - 2;
    c5_queue_packet(s, IF_PRIV, 0, 0x33, ev, n);

    g_autoptr(GByteArray) b = g_byte_array_new();
    c5_event(s, EV_ESP_INIT, b);
    c5_log("ESP-Hosted data path open: sent INIT (C5, firmware 2.12.3)");
}

/* ---------------- simulated radio ---------------- */

static void c5_parse_networks(Esp32C5HostedState *s)
{
    const char *def = "QEMU-Home:jetkvm-home:-45:6;"
                      "QEMU-Office:jetkvm-office:-62:36;"
                      "QEMU-Guest::-71:11";
    g_auto(GStrv) items = g_strsplit(s->networks_prop && *s->networks_prop ?
                                     s->networks_prop : def, ";", MAX_NETWORKS);
    s->nnet = 0;
    for (int i = 0; items[i] && s->nnet < MAX_NETWORKS; i++) {
        g_auto(GStrv) f = g_strsplit(items[i], ":", 4);
        if (!f[0] || !*f[0]) {
            continue;
        }
        C5Network *n = &s->net[s->nnet++];
        g_strlcpy(n->ssid, f[0], sizeof(n->ssid));
        g_strlcpy(n->password, f[1] ? f[1] : "", sizeof(n->password));
        n->rssi = f[1] && f[2] ? atoi(f[2]) : -50;
        n->channel = f[1] && f[2] && f[3] ? atoi(f[3]) : 6;
    }
}

static void c5_bssid(int i, uint8_t out[6])
{
    static const uint8_t base[6] = { 0x02, 0x51, 0x45, 0x4d, 0x55, 0x00 };
    memcpy(out, base, 6);
    out[5] = 0x10 + i;
}

static void c5_ap_record(Esp32C5HostedState *s, int i, GByteArray *rec)
{
    C5Network *n = &s->net[i];
    uint8_t bssid[6];
    bool open = !n->password[0];
    c5_bssid(i, bssid);
    pb_bytes(rec, 1, bssid, 6);
    pb_bytes(rec, 2, n->ssid, strlen(n->ssid));
    pb_uint(rec, 3, n->channel);
    pb_int(rec, 5, n->rssi);
    pb_int(rec, 6, open ? 0 : 3);            /* OPEN / WPA2_PSK */
    pb_int(rec, 7, open ? 0 : 4);            /* CCMP */
    pb_int(rec, 8, open ? 0 : 4);
    pb_uint(rec, 10, 0x7);                   /* 11b/g/n */
    g_autoptr(GByteArray) cc = g_byte_array_new();
    pb_bytes(cc, 1, "01", 2);
    pb_uint(cc, 2, 1);
    pb_uint(cc, 3, 13);
    pb_int(cc, 4, 20);
    pb_sub(rec, 11, cc);
    /* The host copies he_ap without a NULL check: always send it. */
    g_autoptr(GByteArray) he = g_byte_array_new();
    pb_sub(rec, 12, he);
    pb_uint(rec, 13, 1);                     /* 20 MHz */
}

static int c5_find_network(Esp32C5HostedState *s, const uint8_t *ssid)
{
    for (int i = 0; i < s->nnet; i++) {
        if (!strcmp((const char *)ssid, s->net[i].ssid)) {
            return i;
        }
    }
    return -1;
}

static void c5_disconnected(Esp32C5HostedState *s, const uint8_t *ssid,
                            int reason, int rssi)
{
    g_autoptr(GByteArray) d = g_byte_array_new();
    g_autoptr(GByteArray) b = g_byte_array_new();
    size_t l = strlen((const char *)ssid);
    int i = c5_find_network(s, ssid);
    uint8_t bssid[6] = { 0 };
    if (i >= 0) {
        c5_bssid(i, bssid);
    }
    /* the host refuses the event without SSID and BSSID bytes */
    pb_bytes(d, 1, l ? ssid : (const uint8_t *)" ", l ? l : 1);
    pb_uint(d, 2, l);
    pb_bytes(d, 3, bssid, 6);
    pb_uint(d, 4, reason);
    pb_int(d, 5, rssi);
    pb_sub(b, 2, d);
    c5_event(s, EV_STA_DISCONNECTED, b);
}

static void c5_scan_done(void *opaque)
{
    Esp32C5HostedState *s = opaque;
    g_autoptr(GByteArray) d = g_byte_array_new();
    g_autoptr(GByteArray) b = g_byte_array_new();
    pb_uint(d, 2, s->nscan_hits);
    pb_uint(d, 3, s->scan_id);
    pb_sub(b, 2, d);
    c5_event(s, EV_STA_SCAN_DONE, b);
    if (c5_debug()) {
        c5_log("scan done: %d network(s)", s->nscan_hits);
    }
}

static void c5_connect_done(void *opaque)
{
    Esp32C5HostedState *s = opaque;
    int i = c5_find_network(s, s->sta_ssid);
    if (i < 0) {
        c5_log("connect to \"%s\": no such network", s->sta_ssid);
        c5_disconnected(s, s->sta_ssid, REASON_NO_AP_FOUND, 0);
        return;
    }
    if (strcmp((const char *)s->sta_password, s->net[i].password)) {
        c5_log("connect to \"%s\": wrong password", s->sta_ssid);
        c5_disconnected(s, s->sta_ssid, REASON_4WAY_HANDSHAKE_TIMEOUT,
                        s->net[i].rssi);
        return;
    }
    s->connected = i;
    g_autoptr(GByteArray) d = g_byte_array_new();
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint8_t bssid[6];
    c5_bssid(i, bssid);
    pb_bytes(d, 1, s->net[i].ssid, strlen(s->net[i].ssid));
    pb_uint(d, 2, strlen(s->net[i].ssid));
    pb_bytes(d, 3, bssid, 6);
    pb_uint(d, 4, s->net[i].channel);
    pb_int(d, 5, s->net[i].password[0] ? 3 : 0);
    pb_int(d, 6, 1);
    pb_sub(b, 2, d);
    c5_event(s, EV_STA_CONNECTED, b);
    c5_log("connected to \"%s\" (channel %d)", s->net[i].ssid,
           s->net[i].channel);
    qemu_flush_queued_packets(qemu_get_queue(s->nic));
}

static void c5_schedule(QEMUTimer *t, int ms)
{
    timer_mod(t, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

/* ---------------- RPC ---------------- */

static void c5_rpc(Esp32C5HostedState *s, const uint8_t *msg, size_t len)
{
    PbField f;
    uint32_t id = 0, uid = 0, type = 0;
    const uint8_t *req = NULL;
    size_t req_len = 0;
    const uint8_t *p = msg, *end = msg + len;

    while (pb_next(&p, end, &f)) {
        if (f.num == 1 && f.wt == 0) {
            type = f.v;
        } else if (f.num == 2 && f.wt == 0) {
            id = f.v;
        } else if (f.num == 3 && f.wt == 0) {
            uid = f.v;
        } else if (f.wt == 2 && f.num >= 256) {
            req = f.p;
            req_len = f.len;
        }
    }
    if ((type && type != RPC_REQ) || !id) {       /* the host omits msg_type */
        return;
    }
    if (c5_debug()) {
        c5_log("rpc request 0x%x (%zu bytes)", id, req_len);
    }

    g_autoptr(GByteArray) r = g_byte_array_new();
    switch (id) {
    case 0x101: {                                   /* GetMACAddress */
        uint8_t mac[6];
        memcpy(mac, s->conf.macaddr.a, 6);
        if (pb_find(req, req_len, 1, &f) && f.v == 1) {
            mac[5] ^= 0x01;                          /* soft-AP MAC */
        }
        pb_bytes(r, 1, mac, 6);
        break;
    }
    case 0x103:                                     /* GetWifiMode */
        pb_int(r, 1, s->wifi_mode);
        break;
    case 0x104:                                     /* SetWifiMode */
        if (pb_find(req, req_len, 1, &f)) {
            s->wifi_mode = f.v;
        }
        break;
    case 0x118:                                     /* WifiStart */
        s->started = true;
        c5_rpc_send(s, RPC_RESP, id + RPC_RESP_OFFSET, uid, r);
        if (s->wifi_mode & 1) {
            c5_wifi_event(s, WIFI_EVENT_STA_START);
        }
        if (s->wifi_mode & 2) {
            c5_wifi_event(s, WIFI_EVENT_AP_START);
        }
        return;
    case 0x119:                                     /* WifiStop */
        s->started = false;
        s->connected = -1;
        timer_del(s->scan_timer);
        timer_del(s->connect_timer);
        c5_rpc_send(s, RPC_RESP, id + RPC_RESP_OFFSET, uid, r);
        c5_wifi_event(s, WIFI_EVENT_STA_STOP);
        return;
    case 0x11a:                                     /* WifiConnect */
        c5_log("connect to \"%s\"", s->sta_ssid);
        c5_schedule(s->connect_timer, 800);
        break;
    case 0x11b:                                     /* WifiDisconnect */
        timer_del(s->connect_timer);
        if (s->connected >= 0) {
            int i = s->connected;
            s->connected = -1;
            c5_rpc_send(s, RPC_RESP, id + RPC_RESP_OFFSET, uid, r);
            c5_disconnected(s, (const uint8_t *)s->net[i].ssid,
                            REASON_ASSOC_LEAVE, s->net[i].rssi);
            return;
        }
        break;
    case 0x11c: {                                   /* WifiSetConfig */
        PbField cfg, sta, v;
        /* iface 0 (station) is the proto3 default: usually omitted */
        int iface = pb_find(req, req_len, 1, &f) ? f.v : 0;
        if (iface == 0 && pb_find(req, req_len, 2, &cfg) &&
            pb_find(cfg.p, cfg.len, 2, &sta)) {
            memset(s->sta_ssid, 0, sizeof(s->sta_ssid));
            memset(s->sta_password, 0, sizeof(s->sta_password));
            if (pb_find(sta.p, sta.len, 1, &v)) {
                memcpy(s->sta_ssid, v.p, MIN(v.len, 32));
            }
            if (pb_find(sta.p, sta.len, 2, &v)) {
                memcpy(s->sta_password, v.p, MIN(v.len, 64));
            }
        }
        break;
    }
    case 0x11d: {                                   /* WifiGetConfig */
        g_autoptr(GByteArray) cfg = g_byte_array_new();
        g_autoptr(GByteArray) sta = g_byte_array_new();
        int iface = pb_find(req, req_len, 1, &f) ? f.v : 0;
        if (iface == 0) {
            pb_bytes(sta, 1, s->sta_ssid, strlen((char *)s->sta_ssid));
            pb_bytes(sta, 2, s->sta_password, strlen((char *)s->sta_password));
            pb_sub(cfg, 2, sta);
        }
        pb_int(r, 2, iface);
        pb_sub(r, 3, cfg);
        break;
    }
    case 0x11e: {                                   /* WifiScanStart */
        /* config.channel: one channel (as the JetKVM provisioning manager
         * walks them), or 0 for all */
        uint32_t channel = 0;
        if (pb_find(req, req_len, 1, &f) && f.wt == 2) {
            PbField c;
            if (pb_find(f.p, f.len, 3, &c)) {
                channel = c.v;
            }
        }
        s->nscan_hits = 0;
        for (int i = 0; i < s->nnet; i++) {
            if (!channel || s->net[i].channel == channel) {
                s->scan_hits[s->nscan_hits++] = i;
            }
        }
        s->scan_id++;
        c5_schedule(s->scan_timer, channel ? 40 : 400);
        break;
    }
    case 0x120:                                     /* WifiScanGetApNum */
        pb_int(r, 2, s->nscan_hits);
        break;
    case 0x121: {                                   /* WifiScanGetApRecords */
        uint64_t want = pb_find(req, req_len, 1, &f) ? f.v : s->nscan_hits;
        int n = MIN(want, (uint64_t)s->nscan_hits);
        pb_int(r, 2, n);
        for (int i = 0; i < n; i++) {
            g_autoptr(GByteArray) rec = g_byte_array_new();
            c5_ap_record(s, s->scan_hits[i], rec);
            pb_sub(r, 3, rec);
        }
        break;
    }
    case 0x126:                                     /* WifiStaGetApInfo */
        if (s->connected < 0) {
            pb_int(r, 1, ESP_ERR_WIFI_NOT_CONNECT);
        } else {
            g_autoptr(GByteArray) rec = g_byte_array_new();
            c5_ap_record(s, s->connected, rec);
            pb_sub(r, 2, rec);
        }
        break;
    case 0x15b:                                     /* WifiGetBand */
        pb_uint(r, 2, s->connected >= 0 && s->net[s->connected].channel > 14 ?
                2 : 1);
        break;
    case 0x15d:                                     /* WifiGetBandMode */
        pb_uint(r, 2, 3);                           /* auto (2.4 + 5 GHz) */
        break;
    case 0x183:                                     /* FeatureControl: echo */
        for (int k = 1; k <= 3; k++) {
            if (pb_find(req, req_len, k, &f)) {
                pb_uint(r, k + 1, f.v);
            }
        }
        if (pb_find(req, req_len, 2, &f) && f.v == 3) {
            c5_log("Bluetooth controller enabled");
        }
        break;
    case 0x15e:                                     /* GetCoprocessorFwVersion */
        pb_uint(r, 2, 2);
        pb_uint(r, 3, 12);
        pb_uint(r, 4, 3);
        pb_uint(r, 8, 0x17);
        break;
    default:
        /* setters and the rest: ESP_OK (all fields zero) */
        break;
    }
    c5_rpc_send(s, RPC_RESP, id + RPC_RESP_OFFSET, uid, r);
}

/* ---------------- host -> slave packets ---------------- */

static void ble_host_packet(Esp32C5HostedState *s, uint8_t type,
                            const uint8_t *d, size_t n);

static void c5_host_packet(Esp32C5HostedState *s, const uint8_t *b, size_t n)
{
    if (n < HDR_LEN) {
        return;
    }
    uint8_t if_type = b[0] & 0xf;
    uint8_t flags = b[1];
    uint16_t len = b[2] | b[3] << 8, off = b[4] | b[5] << 8;
    if (c5_debug()) {
        c5_log("host packet: if %u flags 0x%x len %u offset %u (%zu bytes)",
               if_type, flags, len, off, n);
    }
    if (off + len > n) {
        return;
    }
    const uint8_t *data = b + off;

    switch (if_type) {
    case IF_SERIAL:
        if (s->serial->len + len > MAX_HOST_PACKET) {
            g_byte_array_set_size(s->serial, 0);    /* lost fragments */
            return;
        }
        g_byte_array_append(s->serial, data, len);
        if (flags & FLAG_MORE_FRAGMENT) {
            return;
        }
        if (c5_debug()) {
            g_autoptr(GString) hex = g_string_new(NULL);
            for (guint k = 0; k < s->serial->len && k < 48; k++) {
                g_string_append_printf(hex, "%02x ", s->serial->data[k]);
            }
            c5_log("serial payload: %s", hex->str);
        }
        /* TLV: [1][len][endpoint] [2][len][protobuf] */
        if (s->serial->len > 6 && s->serial->data[0] == 1) {
            size_t ep = s->serial->data[1] | s->serial->data[2] << 8;
            size_t i = 3 + ep;
            if (i + 3 <= s->serial->len && s->serial->data[i] == 2) {
                size_t dl = s->serial->data[i + 1] | s->serial->data[i + 2] << 8;
                if (i + 3 + dl <= s->serial->len) {
                    c5_rpc(s, s->serial->data + i + 3, dl);
                }
            }
        }
        g_byte_array_set_size(s->serial, 0);
        break;
    case IF_HCI:
        /* the H4 packet type travels in the header, not the payload */
        ble_host_packet(s, b[11], data, len);
        break;
    case IF_STA:
        if (s->connected >= 0) {
            qemu_send_packet(qemu_get_queue(s->nic), data, len);
        }
        break;
    default:
        break;
    }
}


/* ---------------- BLE controller ---------------- */

#define BLE_HANDLE      0x0001
#define BLE_ACL_MTU     251
static const uint8_t ble_phone_addr[6] = { 0x50, 0x48, 0x4f, 0x4e, 0x45, 0xc0 };

static void ble_send_h4(Esp32C5HostedState *s, uint8_t type,
                        const uint8_t *data, size_t len)
{
    g_autofree uint8_t *b = g_malloc(len + 1);
    b[0] = type;
    memcpy(b + 1, data, len);
    c5_queue_packet(s, IF_HCI, 0, type, b, len + 1);
}

static void ble_event(Esp32C5HostedState *s, uint8_t code,
                      const uint8_t *params, size_t len)
{
    uint8_t ev[260];
    ev[0] = code;
    ev[1] = len;
    memcpy(ev + 2, params, len);
    ble_send_h4(s, 0x04, ev, len + 2);
}

static void ble_cmd_complete(Esp32C5HostedState *s, uint16_t op,
                             const uint8_t *ret, size_t len)
{
    uint8_t p[256];
    p[0] = 1;
    p[1] = op;
    p[2] = op >> 8;
    memcpy(p + 3, ret, len);
    ble_event(s, 0x0e, p, len + 3);
}

static void ble_cmd_status(Esp32C5HostedState *s, uint16_t op, uint8_t status)
{
    uint8_t p[4] = { status, 1, op & 0xff, op >> 8 };
    ble_event(s, 0x0f, p, 4);
}

static void ble_le_meta(Esp32C5HostedState *s, const uint8_t *p, size_t len)
{
    ble_event(s, 0x3e, p, len);
}

static void air_printf(Esp32C5HostedState *s, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);
static void air_printf(Esp32C5HostedState *s, const char *fmt, ...)
{
    va_list ap;
    if (!qemu_chr_fe_backend_connected(&s->air)) {
        return;
    }
    va_start(ap, fmt);
    g_autofree char *line = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    qemu_chr_fe_write_all(&s->air, (const uint8_t *)line, strlen(line));
}

static char *hex(const uint8_t *b, size_t n)
{
    char *out = g_malloc(n * 2 + 1);
    for (size_t i = 0; i < n; i++) {
        sprintf(out + i * 2, "%02x", b[i]);
    }
    out[n * 2] = 0;
    return out;
}

static void air_adv(Esp32C5HostedState *s)
{
    if (s->adv_enabled && !s->ble_connected) {
        g_autofree char *a = hex(s->adv_data, s->adv_len);
        g_autofree char *r = hex(s->scan_rsp, s->scan_rsp_len);
        air_printf(s, "adv %s %s\n", a[0] ? a : "-", r[0] ? r : "-");
    } else {
        air_printf(s, "advstop\n");
    }
}

static void ble_disconnect(Esp32C5HostedState *s, uint8_t reason)
{
    if (!s->ble_connected) {
        return;
    }
    s->ble_connected = false;
    g_byte_array_set_size(s->acl_rx, 0);
    uint8_t p[4] = { 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8, reason };
    ble_event(s, 0x05, p, 4);
    air_printf(s, "disconnected %u\n", reason);
    c5_log("BLE: disconnected (reason 0x%02x)", reason);
}

/* L2CAP frame from the host (reassembled) to the air */
static void ble_acl_from_host(Esp32C5HostedState *s, const uint8_t *d, size_t n)
{
    if (n < 4) {
        return;
    }
    uint16_t handle = (d[0] | d[1] << 8) & 0x0fff;
    uint8_t pb = (d[1] >> 4) & 3;
    uint16_t len = d[2] | d[3] << 8;
    const uint8_t *data = d + 4;
    len = MIN(len, n - 4);

    /* flow control: the packet left the controller's buffer */
    uint8_t nocp[5] = { 1, handle & 0xff, handle >> 8, 1, 0 };
    ble_event(s, 0x13, nocp, 5);

    if (pb != 1) {                      /* start of an L2CAP frame */
        g_byte_array_set_size(s->acl_rx, 0);
    } else if (!s->acl_rx->len) {
        return;                         /* continuation of nothing */
    }
    if (!s->ble_connected || handle != BLE_HANDLE) {
        return;
    }
    g_byte_array_append(s->acl_rx, data, len);
    if (s->acl_rx->len >= 4) {
        uint16_t l2len = s->acl_rx->data[0] | s->acl_rx->data[1] << 8;
        uint16_t cid = s->acl_rx->data[2] | s->acl_rx->data[3] << 8;
        if (s->acl_rx->len >= 4u + l2len) {
            g_autofree char *h = hex(s->acl_rx->data + 4, l2len);
            air_printf(s, "l2cap %u %s\n", cid, h);
            g_byte_array_set_size(s->acl_rx, 0);
        }
    }
}

/* L2CAP frame from the air to the host, in ACL fragments */
static void ble_acl_to_host(Esp32C5HostedState *s, uint16_t cid,
                            const uint8_t *p, size_t n)
{
    g_autofree uint8_t *frame = g_malloc(n + 4);
    frame[0] = n; frame[1] = n >> 8; frame[2] = cid; frame[3] = cid >> 8;
    memcpy(frame + 4, p, n);
    size_t total = n + 4;
    for (size_t off = 0; off < total; off += BLE_ACL_MTU) {
        size_t chunk = MIN(BLE_ACL_MTU, total - off);
        uint8_t acl[4 + BLE_ACL_MTU];
        uint16_t hf = BLE_HANDLE | (off ? 0x1000 : 0x2000);
        acl[0] = hf; acl[1] = hf >> 8; acl[2] = chunk; acl[3] = chunk >> 8;
        memcpy(acl + 4, frame + off, chunk);
        ble_send_h4(s, 0x02, acl, chunk + 4);
    }
}

static void ble_hci_command(Esp32C5HostedState *s, const uint8_t *d, size_t n)
{
    if (n < 3) {
        return;
    }
    uint16_t op = d[0] | d[1] << 8;
    size_t plen = MIN(d[2], n - 3);
    uint8_t p[256] = { 0 };         /* short parameters read as zeros */
    uint8_t r[72] = { 0 };          /* r[0]: status 0 */

    memcpy(p, d + 3, plen);

    if (c5_debug()) {
        c5_log("HCI command 0x%04x (%zu bytes)", op, plen);
    }
    switch (op) {
    case 0x0c03:                    /* Reset: no connection, no advertising */
        if (s->ble_connected) {
            s->ble_connected = false;
            air_printf(s, "disconnected %u\n", 0x16);
        }
        s->adv_enabled = false;
        s->adv_len = s->scan_rsp_len = 0;
        g_byte_array_set_size(s->acl_rx, 0);
        air_adv(s);
        break;
    case 0x1001: {                  /* Read Local Version Information */
        uint8_t v[] = { 0, 0x0d, 0, 0, 0x0d, 0xe5, 0x02, 0, 0 };
        ble_cmd_complete(s, op, v, sizeof(v));
        return;
    }
    case 0x1002:                    /* Read Local Supported Commands */
        memset(r + 1, 0xff, 64);
        ble_cmd_complete(s, op, r, 65);
        return;
    case 0x1003:                    /* Read Local Supported Features */
        r[1 + 4] = 0x60;            /* LE supported, BR/EDR not supported */
        ble_cmd_complete(s, op, r, 9);
        return;
    case 0x1005:                    /* Read Buffer Size (BR/EDR: none) */
        ble_cmd_complete(s, op, r, 8);
        return;
    case 0x1009:                    /* Read BD_ADDR */
        for (int i = 0; i < 6; i++) {
            r[1 + i] = s->conf.macaddr.a[5 - i];
        }
        r[1] += 2;                  /* BT address: Wi-Fi MAC + 2 */
        ble_cmd_complete(s, op, r, 7);
        return;
    case 0x2002:                    /* LE Read Buffer Size v1 */
        r[1] = BLE_ACL_MTU; r[3] = 10;
        ble_cmd_complete(s, op, r, 4);
        return;
    case 0x2060:                    /* LE Read Buffer Size v2 */
        r[1] = BLE_ACL_MTU; r[3] = 10;
        ble_cmd_complete(s, op, r, 7);
        return;
    case 0x2003:                    /* LE Read Local Supported Features */
        r[1] = 0x20;                /* data length extension */
        ble_cmd_complete(s, op, r, 9);
        return;
    case 0x2007:                    /* LE Read Advertising Channel Tx Power */
        r[1] = 0;
        ble_cmd_complete(s, op, r, 2);
        return;
    case 0x2008:                    /* LE Set Advertising Data */
        if (plen >= 1) {
            s->adv_len = MIN(p[0], 31);
            memcpy(s->adv_data, p + 1, MIN(s->adv_len, plen - 1));
            air_adv(s);
        }
        break;
    case 0x2009:                    /* LE Set Scan Response Data */
        if (plen >= 1) {
            s->scan_rsp_len = MIN(p[0], 31);
            memcpy(s->scan_rsp, p + 1, MIN(s->scan_rsp_len, plen - 1));
            air_adv(s);
        }
        break;
    case 0x200a:                    /* LE Set Advertising Enable */
        if (plen >= 1 && s->adv_enabled != !!p[0]) {
            s->adv_enabled = p[0];
            c5_log("BLE: advertising %s", s->adv_enabled ? "on" : "off");
            air_adv(s);
        }
        break;
    case 0x200f:                    /* LE Read Filter Accept List Size */
    case 0x202a:                    /* LE Read Resolving List Size */
        r[1] = 8;
        ble_cmd_complete(s, op, r, 2);
        return;
    case 0x2018:                    /* LE Rand */
        qemu_guest_getrandom_nofail(r + 1, 8);
        ble_cmd_complete(s, op, r, 9);
        return;
    case 0x201c:                    /* LE Read Supported States */
        memset(r + 1, 0xff, 8);
        ble_cmd_complete(s, op, r, 9);
        return;
    case 0x2022:                    /* LE Set Data Length */
        r[1] = p[0]; r[2] = p[1];
        ble_cmd_complete(s, op, r, 3);
        return;
    case 0x2023:                    /* LE Read Suggested Default Data Length */
        r[1] = 27; r[3] = 0x48; r[4] = 0x01;
        ble_cmd_complete(s, op, r, 5);
        return;
    case 0x202f:                    /* LE Read Maximum Data Length */
        r[1] = 251; r[3] = 0x48; r[4] = 0x08;
        r[5] = 251; r[7] = 0x48; r[8] = 0x08;
        ble_cmd_complete(s, op, r, 9);
        return;
    case 0x1405:                    /* Read RSSI */
        r[1] = p[0]; r[2] = p[1]; r[3] = (uint8_t)-50;
        ble_cmd_complete(s, op, r, 4);
        return;
    case 0x0406:                    /* Disconnect */
        ble_cmd_status(s, op, s->ble_connected ? 0 : 0x02);
        ble_disconnect(s, 0x16);    /* terminated by local host */
        return;
    case 0x2016: {                  /* LE Read Remote Features */
        ble_cmd_status(s, op, 0);
        uint8_t ev[12] = { 0x04, 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8, 0x21 };
        ble_le_meta(s, ev, 12);
        return;
    }
    case 0x041d: {                  /* Read Remote Version Information */
        ble_cmd_status(s, op, 0);
        uint8_t ev[8] = { 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8, 0x0d, 0x0f, 0, 0, 0 };
        ble_event(s, 0x0c, ev, 8);
        return;
    }
    case 0x2013: {                  /* LE Connection Update */
        ble_cmd_status(s, op, 0);
        uint8_t ev[10] = { 0x03, 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8,
                           p[2], p[3], p[6], p[7], p[8], p[9] };
        ble_le_meta(s, ev, 10);
        return;
    }
    default:
        break;
    }
    ble_cmd_complete(s, op, r, 1);  /* status: success */
}

static void ble_host_packet(Esp32C5HostedState *s, uint8_t type,
                            const uint8_t *d, size_t n)
{
    switch (type) {
    case 0x01:
        ble_hci_command(s, d, n);
        break;
    case 0x02:
        ble_acl_from_host(s, d, n);
        break;
    default:
        c5_log("HCI: unexpected packet type %u", type);
    }
}

/* ---------------- the air: a central (phone) on the chardev ---------------- */

static void air_line(Esp32C5HostedState *s, char *line)
{
    if (!strcmp(line, "connect")) {
        if (!s->adv_enabled || s->ble_connected) {
            air_printf(s, "error not advertising\n");
            return;
        }
        s->ble_connected = true;
        uint8_t ev[19] = { 0x01, 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8,
                           1 /* peripheral */, 0 };
        for (int i = 0; i < 6; i++) {
            ev[6 + i] = ble_phone_addr[5 - i];
        }
        ev[12] = 0x18;                      /* interval 30 ms */
        ev[16] = 0x48;                      /* supervision timeout */
        ble_le_meta(s, ev, 19);
        /* The emulated air needs no pairing: report the link encrypted. */
        uint8_t enc[4] = { 0, BLE_HANDLE & 0xff, BLE_HANDLE >> 8, 1 };
        ble_event(s, 0x08, enc, 4);
        air_printf(s, "connected\n");
        c5_log("BLE: phone connected");
    } else if (!strcmp(line, "disconnect")) {
        ble_disconnect(s, 0x13);            /* remote user terminated */
    } else if (!strncmp(line, "l2cap ", 6)) {
        char *sp;
        unsigned cid = strtoul(line + 6, &sp, 10);
        while (*sp == ' ') {
            sp++;
        }
        size_t n = strlen(sp) / 2;
        g_autofree uint8_t *b = g_malloc(n + 1);
        for (size_t i = 0; i < n; i++) {
            int hi = g_ascii_xdigit_value(sp[2 * i]);
            int lo = g_ascii_xdigit_value(sp[2 * i + 1]);
            if (hi < 0 || lo < 0) {
                air_printf(s, "error bad hex\n");
                return;
            }
            b[i] = hi << 4 | lo;
        }
        if (s->ble_connected && cid <= 0xffff) {
            ble_acl_to_host(s, cid, b, n);
        }
    } else if (!strcmp(line, "state")) {
        air_adv(s);
    }
}

static int air_can_receive(void *opaque)
{
    return 256;
}

static void air_receive(void *opaque, const uint8_t *buf, int size)
{
    Esp32C5HostedState *s = opaque;
    for (int i = 0; i < size; i++) {
        if (buf[i] == '\n') {
            s->air_line[s->air_len] = 0;
            air_line(s, s->air_line);
            s->air_len = 0;
        } else if (s->air_len < (int)sizeof(s->air_line) - 1) {
            s->air_line[s->air_len++] = buf[i];
        }
    }
}

static void air_event(void *opaque, QEMUChrEvent event)
{
    Esp32C5HostedState *s = opaque;
    if (event == CHR_EVENT_OPENED) {
        s->air_len = 0;
        air_adv(s);
    } else if (event == CHR_EVENT_CLOSED) {
        ble_disconnect(s, 0x13);
    }
}

/* ---------------- SDIO card ---------------- */

static const uint8_t c5_cis[] = {
    0x21, 0x02, 0x0c, 0x00,                     /* FUNCID */
    0x20, 0x04, 0x66, 0x66, 0x22, 0x22,         /* MANFID: 0x6666, 0x2222 */
    0xff,
};

static uint8_t c5_f0_read(Esp32C5HostedState *s, uint32_t a)
{
    if (a >= 0x1000 && a < 0x1000 + sizeof(c5_cis)) {
        return c5_cis[a - 0x1000];
    }
    switch (a) {
    case 0x00: return 0x43;                     /* CCCR 3.0, SDIO 3.0 */
    case 0x01: return 0x03;
    case 0x02: case 0x03: return s->io_enable;
    case 0x04: return s->int_enable;
    case 0x05: return (s->int_raw & s->int_ena) ? 0x02 : 0;
    case 0x07: return s->bus_if;
    case 0x08: return 0x02;                     /* multi-block */
    case 0x09: case 0x109: case 0x209: return 0x00;   /* CIS at 0x1000 */
    case 0x0a: case 0x10a: case 0x20a: return 0x10;
    case 0x0b: case 0x10b: case 0x20b: return 0x00;
    case 0x10: return s->blksize[0] & 0xff;
    case 0x11: return s->blksize[0] >> 8;
    case 0x13: return 0x01 | (s->speed & 0x02);
    case 0x110: return s->blksize[1] & 0xff;
    case 0x111: return s->blksize[1] >> 8;
    case 0x210: return s->blksize[2] & 0xff;
    case 0x211: return s->blksize[2] >> 8;
    default: return 0;
    }
}

static void c5_f0_write(Esp32C5HostedState *s, uint32_t a, uint8_t v)
{
    switch (a) {
    case 0x02: s->io_enable = v & 0x06; break;
    case 0x04: s->int_enable = v; c5_update_irq(s); break;
    case 0x07: s->bus_if = v; break;
    case 0x10: s->blksize[0] = (s->blksize[0] & 0xff00) | v; break;
    case 0x11: s->blksize[0] = (s->blksize[0] & 0xff) | v << 8; break;
    case 0x13: s->speed = v; break;
    case 0x110: s->blksize[1] = (s->blksize[1] & 0xff00) | v; break;
    case 0x111: s->blksize[1] = (s->blksize[1] & 0xff) | v << 8; break;
    case 0x210: s->blksize[2] = (s->blksize[2] & 0xff00) | v; break;
    case 0x211: s->blksize[2] = (s->blksize[2] & 0xff) | v << 8; break;
    }
}

static uint32_t c5_reg32(Esp32C5HostedState *s, uint32_t a)
{
    switch (a) {
    case REG_TOKEN_RDATA:
        return ((s->rx_buffers_used + 20) & 0xfff) << 16;
    case REG_INT_RAW:
        return s->int_raw;
    case REG_INT_ST:
        return s->int_raw & s->int_ena;
    case REG_PACKET_LEN:
        return s->packet_len;
    case REG_HOST_INT_ENA:
        return s->int_ena;
    default:
        return ldl_le_p(&s->scratch[a & 0xfc]);
    }
}

static uint8_t c5_f1_reg_read(Esp32C5HostedState *s, uint32_t a)
{
    return c5_reg32(s, a & ~3u) >> ((a & 3) * 8);
}

static void c5_f1_reg_write(Esp32C5HostedState *s, uint32_t a, uint8_t v)
{
    uint32_t w = a & ~3u, shift = (a & 3) * 8;

    switch (w) {
    case REG_INT_CLR:
        s->int_raw &= ~((uint32_t)v << shift);
        break;
    case REG_HOST_INT_ENA:
        s->int_ena = (s->int_ena & ~(0xffu << shift)) | ((uint32_t)v << shift);
        break;
    case REG_SCRATCH7:
        for (int bit = 0; bit < 8; bit++) {
            if (!(v & (1 << bit))) {
                continue;
            }
            switch (bit + shift) {
            case HOST_OPEN_DATA_PATH:
                s->data_path = true;
                c5_send_init(s);
                break;
            case HOST_CLOSE_DATA_PATH:
                s->data_path = false;
                break;
            }
        }
        break;
    default:
        s->scratch[a & 0xff] = v;
        break;
    }
    c5_update_irq(s);
}

static void c5_power_on(Esp32C5HostedState *s)
{
    s->io_enable = s->int_enable = s->bus_if = s->speed = 0;
    memset(s->blksize, 0, sizeof(s->blksize));
    /* as the slave firmware sets at start: new packet and the 8 general
     * purpose bits raise the SDIO interrupt */
    s->int_raw = 0;
    s->int_ena = INT_NEW_PACKET | 0xff;
    s->rx_buffers_used = 0;
    s->packet_len = 0;
    s->data_path = false;
    s->started = false;
    s->connected = -1;
    s->wifi_mode = 0;
    s->xfer.active = false;
    timer_del(s->scan_timer);
    timer_del(s->connect_timer);
    /*
     * Not g_queue_clear_full(): glib calls the free function through a
     * GFunc (two arguments), which traps on WebAssembly.
     */
    while (!g_queue_is_empty(&s->to_host)) {
        g_byte_array_unref(g_queue_pop_head(&s->to_host));
    }
    if (s->cur) {
        g_byte_array_unref(s->cur);
        s->cur = NULL;
    }
    g_byte_array_set_size(s->rx, 0);
    g_byte_array_set_size(s->serial, 0);
    if (s->ble_connected) {
        air_printf(s, "disconnected 8\n");
    }
    s->ble_connected = false;
    s->adv_enabled = false;
    s->adv_len = s->scan_rsp_len = 0;
    if (s->acl_rx) {
        g_byte_array_set_size(s->acl_rx, 0);
    }
    air_adv(s);
    c5_update_irq(s);
}

static bool c5_command(void *opaque, uint8_t idx, uint32_t arg, uint32_t resp[4])
{
    Esp32C5HostedState *s = opaque;

    if (s->mode != C5_APP) {
        return false;
    }
    switch (idx) {
    case 0:
        return true;
    case 5:                                     /* IO_SEND_OP_COND: R4 */
        resp[0] = 0x80000000u | (2u << 28) | 0x00ff8000u;
        return true;
    case 3:                                     /* SEND_RELATIVE_ADDR: R6 */
        resp[0] = 0x00010000u;
        return true;
    case 7:                                     /* SELECT_CARD */
        resp[0] = 0;
        return true;
    case 52: {                                  /* IO_RW_DIRECT: R5 */
        bool write = arg >> 31;
        int fn = (arg >> 28) & 7;
        bool raw = (arg >> 27) & 1;
        uint32_t a = (arg >> 9) & 0x1ffff;
        uint8_t v = arg & 0xff;
        if (fn > 1) {
            resp[0] = 0x1000 | 0x0200;          /* FUNCTION_NUMBER error */
            return true;
        }
        if (write) {
            if (fn == 0) {
                c5_f0_write(s, a, v);
            } else if (a < 0x400) {
                c5_f1_reg_write(s, a, v);
            }
        }
        uint8_t out = 0;
        if (!write || raw) {
            out = fn == 0 ? c5_f0_read(s, a) :
                  a < 0x400 ? c5_f1_reg_read(s, a) : 0;
        }
        resp[0] = 0x1000 | out;
        return true;
    }
    case 53: {                                  /* IO_RW_EXTENDED: R5 */
        int fn = (arg >> 28) & 7;
        if (fn > 1) {
            s->xfer.active = false;
            resp[0] = 0x2000 | 0x0200;          /* FUNCTION_NUMBER error */
            return true;
        }
        bool block = (arg >> 27) & 1;
        uint32_t count = arg & 0x1ff;
        s->xfer.active = true;
        s->xfer.write = arg >> 31;
        s->xfer.fn = fn;
        s->xfer.inc = (arg >> 26) & 1;
        s->xfer.addr = (arg >> 9) & 0x1ffff;
        if (block) {
            uint16_t bs = s->blksize[fn] ? s->blksize[fn] : 512;
            s->xfer.len = (count ? count : 512) * bs;
        } else {
            s->xfer.len = count ? count : 512;
        }
        resp[0] = 0x2000;
        return true;
    }
    default:
        return false;                           /* no memory part */
    }
}

static void c5_read(void *opaque, uint8_t *buf, size_t len)
{
    Esp32C5HostedState *s = opaque;
    uint32_t a = s->xfer.addr;

    if (!s->xfer.active) {
        memset(buf, 0, len);
        return;
    }
    if (s->xfer.fn == 0) {
        for (size_t i = 0; i < len; i++) {
            buf[i] = c5_f0_read(s, s->xfer.inc ? a + i : a);
        }
    } else if (a < 0x400) {
        for (size_t i = 0; i < len; i++) {
            buf[i] = c5_f1_reg_read(s, s->xfer.inc ? a + i : a);
        }
    } else {
        if (!s->cur) {
            s->cur = g_queue_pop_head(&s->to_host);
            s->cur_off = 0;
        }
        for (size_t i = 0; i < len; i++) {
            buf[i] = s->cur && s->cur_off < s->cur->len ?
                     s->cur->data[s->cur_off] : 0;
            s->cur_off++;
        }
        if (a + len >= CMD53_END) {
            /* the read reached the end of the window: packet taken */
            if (s->cur) {
                g_byte_array_unref(s->cur);
                s->cur = NULL;
            }
            if (!g_queue_is_empty(&s->to_host)) {
                s->int_raw |= INT_NEW_PACKET;
            }
            c5_update_irq(s);
        }
    }
    s->xfer.addr += s->xfer.inc ? len : 0;
    s->xfer.len -= MIN(len, s->xfer.len);
}

static void c5_write(void *opaque, const uint8_t *buf, size_t len)
{
    Esp32C5HostedState *s = opaque;
    uint32_t a = s->xfer.addr;

    if (!s->xfer.active) {
        return;
    }
    if (s->xfer.fn == 0) {
        for (size_t i = 0; i < len; i++) {
            c5_f0_write(s, s->xfer.inc ? a + i : a, buf[i]);
        }
    } else if (a < 0x400) {
        for (size_t i = 0; i < len; i++) {
            c5_f1_reg_write(s, s->xfer.inc ? a + i : a, buf[i]);
        }
    } else {
        if (c5_debug()) {
            c5_log("cmd53 write fn %d addr 0x%x len %zu", s->xfer.fn, a, len);
        }
        if (s->rx->len + len > MAX_HOST_PACKET) {
            g_byte_array_set_size(s->rx, 0);
            return;
        }
        g_byte_array_append(s->rx, buf, len);
        if (a + len >= CMD53_END) {
            /* the write reached the end of the window: one packet */
            s->rx_buffers_used += (s->rx->len + RX_BUFFER_SIZE - 1) / RX_BUFFER_SIZE;
            c5_host_packet(s, s->rx->data, s->rx->len);
            g_byte_array_set_size(s->rx, 0);
        }
    }
    s->xfer.addr += s->xfer.inc ? len : 0;
    s->xfer.len -= MIN(len, s->xfer.len);
}

/* ---------------- pins ---------------- */

static void c5_set_en(void *opaque, int n, int level)
{
    Esp32C5HostedState *s = opaque;

    if (level && !s->en) {
        c5_power_on(s);
        s->mode = s->boot ? C5_APP : C5_DOWNLOAD;
        if (c5_debug()) {
            c5_log("boot: %s", s->boot ? "application" : "ROM download (not modelled)");
        }
    } else if (!level && s->en) {
        c5_power_on(s);                 /* held in reset: everything lost */
        s->mode = C5_OFF;
        c5_update_irq(s);
    }
    s->en = level;
}

static void c5_set_boot(void *opaque, int n, int level)
{
    Esp32C5HostedState *s = opaque;
    s->boot = level;
}

/* ---------------- NIC ---------------- */

static bool c5_can_receive(NetClientState *nc)
{
    Esp32C5HostedState *s = qemu_get_nic_opaque(nc);
    return s->mode == C5_APP && s->data_path && s->connected >= 0 &&
           g_queue_get_length(&s->to_host) < 64;
}

static ssize_t c5_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Esp32C5HostedState *s = qemu_get_nic_opaque(nc);

    if (size <= MAX_PKT - HDR_LEN) {
        c5_queue_packet(s, IF_STA, 0, 0, buf, size);
    }
    return size;
}

static NetClientInfo c5_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = c5_can_receive,
    .receive = c5_receive,
};

/* ---------------- device ---------------- */

static void c5_reset(DeviceState *dev)
{
    Esp32C5HostedState *s = ESP32C5_HOSTED(dev);

    c5_power_on(s);
    /* EN has a pull-up: the C5 runs its application until the host drives
     * EN and BOOT. */
    s->en = true;
    s->boot = true;
    s->mode = C5_APP;
}

static void c5_realize(DeviceState *dev, Error **errp)
{
    Esp32C5HostedState *s = ESP32C5_HOSTED(dev);
    static const Esp32P4SdmmcCard card_ops = {
        .command = c5_command, .read = c5_read, .write = c5_write,
    };

    if (s->slot >= ESP32P4_SDMMC_SLOTS) {
        error_setg(errp, "slot must be below %d", ESP32P4_SDMMC_SLOTS);
        return;
    }
    c5_parse_networks(s);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&c5_net_info, &s->conf, object_get_typename(OBJECT(dev)),
                          dev->id, &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    s->scan_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, c5_scan_done, s);
    s->connect_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, c5_connect_done, s);
    if (s->sdmmc) {
        Esp32P4SdmmcCard card = card_ops;
        card.opaque = s;
        esp32p4_sdmmc_attach(s->sdmmc, s->slot, &card);
    }
    qemu_chr_fe_set_handlers(&s->air, air_can_receive, air_receive, air_event,
                             NULL, s, NULL, true);
    qdev_init_gpio_in_named(dev, c5_set_en, "en", 1);
    qdev_init_gpio_out_named(dev, &s->dat1, "dat1", 1);
    qdev_init_gpio_in_named(dev, c5_set_boot, "boot", 1);
    for (int i = 0; i < s->nnet; i++) {
        c5_log("network \"%s\" (%s, channel %d, %d dBm)", s->net[i].ssid,
               s->net[i].password[0] ? "WPA2" : "open", s->net[i].channel,
               s->net[i].rssi);
    }
}

static void c5_init(Object *obj)
{
    Esp32C5HostedState *s = ESP32C5_HOSTED(obj);
    g_queue_init(&s->to_host);
    s->rx = g_byte_array_new();
    s->serial = g_byte_array_new();
    s->acl_rx = g_byte_array_new();
    s->connected = -1;
}

static const Property c5_properties[] = {
    DEFINE_NIC_PROPERTIES(Esp32C5HostedState, conf),
    DEFINE_PROP_LINK("sdmmc", Esp32C5HostedState, sdmmc, TYPE_ESP32P4_SDMMC,
                     Esp32P4SdmmcState *),
    DEFINE_PROP_UINT32("slot", Esp32C5HostedState, slot, 1),
    DEFINE_PROP_STRING("networks", Esp32C5HostedState, networks_prop),
    DEFINE_PROP_CHR("ble-chardev", Esp32C5HostedState, air),
};

static void c5_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = c5_realize;
    device_class_set_legacy_reset(dc, c5_reset);
    device_class_set_props(dc, c5_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo c5_info = {
    .name = TYPE_ESP32C5_HOSTED,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(Esp32C5HostedState),
    .instance_init = c5_init,
    .class_init = c5_class_init,
};

static void c5_register_types(void)
{
    type_register_static(&c5_info);
}

type_init(c5_register_types)
