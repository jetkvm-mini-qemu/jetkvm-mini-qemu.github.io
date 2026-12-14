/*
 * ESP32-P4 high-speed USB OTG controller (Synopsys DWC2 v4.00a) in device
 * mode, with a built-in USB host on the other end of the cable.
 *
 * The controller side models what TinyUSB's dcd_dwc2 driver uses in buffer
 * DMA mode: core reset, endpoint control/size/DMA registers, endpoint
 * interrupts, SETUP packets written to DOEPDMA0, IN data read from
 * DIEPDMAn and OUT data written to DOEPDMAn.
 *
 * The host side behaves as a PC would: after the device connects (soft
 * disconnect cleared) it resets the bus at high speed, enumerates the
 * device (descriptors, address, configuration, strings), reads the HID
 * report descriptors, then polls the interrupt IN endpoints. HID reports
 * are decoded (keyboard keys, pointer position, buttons, wheel) and made
 * available to other models through esp32p4_usb_host_get_input().
 *
 * If the device has a USB Audio Class 2 speaker (an isochronous OUT
 * streaming interface), the host selects its streaming alternate setting
 * and plays a test sound into it, as a PC playing audio: 48 kHz stereo
 * 16-bit PCM, one packet per high-speed microframe (125 us, 6 frames), the
 * endpoint's interval 1. The sound ("beep" property, on by default) is a
 * soft two-note chime (E5, C5) every two seconds. A packet the device has
 * not armed for in time waits (up to 200 ms) and is caught up a frame at a
 * time; beyond that the sound is delayed, never skipped, so that a slow
 * host (QEMU in a browser) does not cut the waveform. The tick never runs
 * in the past: on a host too slow for a tick per microframe, the missed
 * microframes join the backlog and the main loop keeps running. A guest
 * that takes more than a microframe to handle a packet gets them further
 * apart (spk_rearmed()), so that the stream never takes all of its time.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qemu/bswap.h"
#include <math.h>
#include "system/dma.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "hw/usb/esp32p4_usb_otg.h"

#define TYPE_ESP32P4_USB_OTG "esp32p4.usb_otg"
OBJECT_DECLARE_SIMPLE_TYPE(Esp32P4UsbOtgState, ESP32P4_USB_OTG)

#define OTG_MMIO_SIZE       0x40000
#define REGS_SIZE           0x1000
#define NUM_EP              16

/* Global registers */
#define GOTGCTL             0x000
#define GAHBCFG             0x008
#define GRSTCTL             0x010
#define   GRSTCTL_CSRST     (1u << 0)
#define   GRSTCTL_RXFFLSH   (1u << 4)
#define   GRSTCTL_TXFFLSH   (1u << 5)
#define   GRSTCTL_DONE      (1u << 29)
#define   GRSTCTL_AHBIDL    (1u << 31)
#define GINTSTS             0x014
#define GINTMSK             0x018
#define   GINT_SOF          (1u << 3)
#define   GINT_GONAKEFF     (1u << 7)
#define   GINT_USBRST       (1u << 12)
#define   GINT_ENUMDNE      (1u << 13)
#define   GINT_IEPINT       (1u << 18)
#define   GINT_OEPINT       (1u << 19)
#define   GINT_W1C          0xf0f0fc0au
#define GSNPSID             0x040
#define GHWCFG1             0x044
#define GHWCFG2             0x048
#define GHWCFG3             0x04c
#define GHWCFG4             0x050

/* Device registers */
#define DCFG                0x800
#define DCTL                0x804
#define   DCTL_SFTDISCON    (1u << 1)
#define   DCTL_SGONAK       (1u << 9)
#define   DCTL_CGONAK       (1u << 10)
#define DSTS                0x808
#define DIEPMSK             0x810
#define DOEPMSK             0x814
#define DAINT               0x818
#define DAINTMSK            0x81c
#define DIEP(n)             (0x900 + 0x20 * (n))
#define DOEP(n)             (0xb00 + 0x20 * (n))
#define EP_CTL              0x00
#define EP_INT              0x08
#define EP_TSIZ             0x10
#define EP_DMA              0x14
#define   CTL_EPENA         (1u << 31)
#define   CTL_EPDIS         (1u << 30)
#define   CTL_SNAK          (1u << 27)
#define   CTL_CNAK          (1u << 26)
#define   CTL_STALL         (1u << 21)
#define   CTL_NAKSTS        (1u << 17)
#define   CTL_WO            (0x3u << 28 | CTL_SNAK | CTL_CNAK)
#define   INT_XFRC          (1u << 0)
#define   INT_EPDISD        (1u << 1)
#define   OINT_STUP         (1u << 3)
#define   IINT_INEPNE       (1u << 6)
#define   TSIZ_XFER(v)      ((v) & 0x7ffff)
#define   TSIZ_PKT(v)       (((v) >> 19) & 0x3ff)
#define   TSIZ_STUPCNT(v)   (((v) >> 29) & 3)

/* ---------------- host side ---------------- */

typedef enum {
    HOST_OFF,           /* no device, or soft-disconnected */
    HOST_ATTACH,        /* debounce before reset */
    HOST_RESET,         /* bus reset signalled */
    HOST_ENUM,          /* control transfers */
    HOST_RUNNING,       /* configured, polling interrupt endpoints */
} HostState;

typedef enum {
    CT_IDLE, CT_SETUP, CT_DATA_IN, CT_DATA_OUT, CT_STATUS_IN, CT_STATUS_OUT,
} CtlPhase;

typedef struct HidField {
    uint8_t report_id;
    uint16_t bit_offset, size, count;
    uint16_t usage_page;
    uint16_t usage[16];         /* usages for variable fields */
    uint16_t usage_min, usage_max;
    int32_t logical_min, logical_max;
    bool variable, relative, constant;
} HidField;

#define HID_MAX_FIELDS  24

typedef struct HidIface {
    uint8_t iface;
    uint8_t ep;                 /* IN endpoint number */
    uint8_t protocol;
    uint16_t report_desc_len;
    bool has_report_ids;
    int nfields;
    HidField fields[HID_MAX_FIELDS];
    const char *kind;
} HidIface;

#define MAX_HID 4

/* USB Audio Class 2 speaker: 48 kHz stereo 16-bit, one high-speed microframe
 * (125 us) per packet */
#define SPK_RATE            48000
#define SPK_UFRAME_NS       125000
#define SPK_FRAMES_UFRAME   6
#define SPK_MAX_BACKLOG     (SPK_RATE / 5)          /* 200 ms */
#define SPK_LOOP            (2 * SPK_RATE)          /* the sound: 2 s */

typedef struct Speaker {
    bool found;                 /* streaming interface with an iso OUT ep */
    uint8_t iface, alt, ep;
    uint16_t max_packet;
    bool streaming;             /* alternate setting selected */
    uint32_t pos;               /* next sample of the loop */
    uint32_t backlog;           /* frames due but not delivered yet */
    int64_t next_ns;            /* next microframe */
    uint64_t delivered, dropped;
    int64_t given_ns;           /* last packet given, not re-armed yet */
    int64_t busy_ns;            /* the guest's time per packet (average) */
    int64_t hold_ns;            /* no packet before this */
} Speaker;

struct Esp32P4UsbOtgState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *timer;

    uint32_t regs[REGS_SIZE / 4];
    uint32_t gintsts;           /* W1C part of GINTSTS */
    uint32_t frame;
    bool gonak;                 /* global OUT NAK in effect */

    /* host */
    HostState hstate;
    int wait_ms;
    int step;
    CtlPhase phase;
    uint8_t setup[8];
    uint8_t data[1024];
    uint16_t data_len, data_want;
    int ctl_timeout;
    bool ctl_failed;
    uint8_t devdesc[18];
    uint8_t *config;
    uint16_t config_len;
    char manufacturer[64], product[64];
    int nhid;
    HidIface hid[MAX_HID];
    int hid_cursor;

    Speaker spk;
    bool beep;                  /* play the test sound */
    int16_t *sound;             /* SPK_LOOP mono samples */
    QEMUTimer *spk_timer;

    Esp32P4UsbInput input;
};

static Esp32P4UsbOtgState *usb_otg_singleton;

const Esp32P4UsbInput *esp32p4_usb_host_get_input(void)
{
    return usb_otg_singleton ? &usb_otg_singleton->input : NULL;
}

#define REG(s, off)   ((s)->regs[(off) / 4])

static bool otg_debug(void)
{
    static int on = -1;
    if (on < 0) {
        on = getenv("JETKVM_USB_DEBUG") != NULL;
    }
    return on;
}

#define DBG(fmt, ...) do { if (otg_debug()) { \
        info_report("usb-host[%" PRId64 "]: " fmt, \
                    qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), ## __VA_ARGS__); } } while (0)

static void otg_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void otg_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    info_report("usb-host: %s", msg);
}

/* ---------------- interrupts ---------------- */

static void otg_update_irq(Esp32P4UsbOtgState *s)
{
    uint32_t daint = 0;
    for (int n = 0; n < NUM_EP; n++) {
        if (REG(s, DIEP(n) + EP_INT) & (REG(s, DIEPMSK) | INT_XFRC)) {
            daint |= 1u << n;
        }
        if (REG(s, DOEP(n) + EP_INT) & (REG(s, DOEPMSK) | INT_XFRC | OINT_STUP)) {
            daint |= 1u << (16 + n);
        }
    }
    REG(s, DAINT) = daint;
    uint32_t sts = s->gintsts;
    if (daint & REG(s, DAINTMSK) & 0xffff) {
        sts |= GINT_IEPINT;
    }
    if (daint & REG(s, DAINTMSK) & 0xffff0000) {
        sts |= GINT_OEPINT;
    }
    bool level = (REG(s, GAHBCFG) & 1) && (sts & REG(s, GINTMSK));
    qemu_set_irq(s->irq, level);
}

static uint32_t otg_gintsts(Esp32P4UsbOtgState *s)
{
    otg_update_irq(s);
    uint32_t sts = s->gintsts;
    uint32_t daint = REG(s, DAINT) & REG(s, DAINTMSK);
    if (daint & 0xffff) {
        sts |= GINT_IEPINT;
    }
    if (daint & 0xffff0000) {
        sts |= GINT_OEPINT;
    }
    if (s->gonak) {
        sts |= GINT_GONAKEFF;
    }
    return sts;                 /* CURMOD = 0: device mode */
}

/* ---------------- device-side transfer primitives ---------------- */

static bool ep_in_ready(Esp32P4UsbOtgState *s, int n)
{
    return REG(s, DIEP(n) + EP_CTL) & CTL_EPENA;
}

static bool ep_stalled(Esp32P4UsbOtgState *s, int n, bool in)
{
    return REG(s, (in ? DIEP(n) : DOEP(n)) + EP_CTL) & CTL_STALL;
}

/* Take the data the device queued on IN endpoint n (one transfer) */
static int ep_in_take(Esp32P4UsbOtgState *s, int n, uint8_t *buf, int cap)
{
    uint32_t tsiz = REG(s, DIEP(n) + EP_TSIZ);
    int len = MIN((int)TSIZ_XFER(tsiz), cap);
    if (len > 0) {
        dma_memory_read(&address_space_memory, REG(s, DIEP(n) + EP_DMA), buf,
                        len, MEMTXATTRS_UNSPECIFIED);
    }
    REG(s, DIEP(n) + EP_DMA) += len;
    REG(s, DIEP(n) + EP_TSIZ) = 0;
    REG(s, DIEP(n) + EP_CTL) &= ~CTL_EPENA;
    REG(s, DIEP(n) + EP_INT) |= INT_XFRC;
    otg_update_irq(s);
    return len;
}

/* OUT endpoint n is armed for data (not only for a SETUP packet) */
static bool ep_out_ready(Esp32P4UsbOtgState *s, int n)
{
    uint32_t ctl = REG(s, DOEP(n) + EP_CTL);
    return (ctl & CTL_EPENA) &&
           !(n == 0 && TSIZ_STUPCNT(REG(s, DOEP(n) + EP_TSIZ)) &&
             TSIZ_XFER(REG(s, DOEP(n) + EP_TSIZ)) == 8);
}

static void ep_out_give(Esp32P4UsbOtgState *s, int n, const uint8_t *buf, int len)
{
    uint32_t tsiz = REG(s, DOEP(n) + EP_TSIZ);
    len = MIN(len, (int)TSIZ_XFER(tsiz));
    if (len > 0) {
        dma_memory_write(&address_space_memory, REG(s, DOEP(n) + EP_DMA), buf,
                         len, MEMTXATTRS_UNSPECIFIED);
    }
    REG(s, DOEP(n) + EP_TSIZ) = (tsiz & ~0x7ffffu) | (TSIZ_XFER(tsiz) - len);
    REG(s, DOEP(n) + EP_CTL) &= ~CTL_EPENA;
    REG(s, DOEP(n) + EP_INT) |= INT_XFRC;
    otg_update_irq(s);
}

/* Deliver a SETUP packet on EP0 (the core accepts it whenever OUT0 is armed) */
static bool ep0_setup(Esp32P4UsbOtgState *s, const uint8_t setup[8])
{
    uint32_t ctl = REG(s, DOEP(0) + EP_CTL);
    if (!(ctl & CTL_EPENA)) {
        return false;
    }
    dma_memory_write(&address_space_memory, REG(s, DOEP(0) + EP_DMA), setup, 8,
                     MEMTXATTRS_UNSPECIFIED);
    uint32_t tsiz = REG(s, DOEP(0) + EP_TSIZ);
    uint32_t stup = TSIZ_STUPCNT(tsiz);
    REG(s, DOEP(0) + EP_TSIZ) = (tsiz & ~(3u << 29)) | ((stup ? stup - 1 : 0) << 29);
    REG(s, DOEP(0) + EP_CTL) &= ~(CTL_EPENA | CTL_STALL);
    REG(s, DIEP(0) + EP_CTL) &= ~CTL_STALL;     /* SETUP clears EP0 stall */
    REG(s, DOEP(0) + EP_INT) |= OINT_STUP;
    otg_update_irq(s);
    return true;
}

/* ---------------- control transfers ---------------- */

static void ctl_start(Esp32P4UsbOtgState *s, uint8_t type, uint8_t req,
                      uint16_t value, uint16_t index, uint16_t len)
{
    uint8_t *p = s->setup;
    p[0] = type; p[1] = req;
    p[2] = value; p[3] = value >> 8;
    p[4] = index; p[5] = index >> 8;
    p[6] = len; p[7] = len >> 8;
    s->data_len = 0;
    s->data_want = MIN(len, sizeof(s->data));
    s->phase = CT_SETUP;
    DBG("request %02x %02x value %04x index %04x length %u", type, req, value,
        index, len);
    s->ctl_timeout = 1000;
    s->ctl_failed = false;
}

/* Advance the current control transfer. Returns true when it is over. */
static bool ctl_step(Esp32P4UsbOtgState *s)
{
    bool in = s->setup[0] & 0x80;

    if (--s->ctl_timeout <= 0) {
        otg_log("control request %02x/%02x timed out (phase %d)",
                s->setup[0], s->setup[1], s->phase);
        s->ctl_failed = true;
        s->phase = CT_IDLE;
        return true;
    }
    switch (s->phase) {
    case CT_SETUP:
        if (ep0_setup(s, s->setup)) {
            DBG("  setup delivered");
            s->phase = s->data_want ? (in ? CT_DATA_IN : CT_DATA_OUT)
                                    : CT_STATUS_IN;
        }
        return false;
    case CT_DATA_IN:
        if (ep_stalled(s, 0, true)) {
            s->ctl_failed = true;
            s->phase = CT_IDLE;
            return true;
        }
        if (ep_in_ready(s, 0)) {
            int n = ep_in_take(s, 0, s->data + s->data_len,
                               s->data_want - s->data_len);
            s->data_len += n;
            DBG("  data in %d bytes", n);
            if (n < 64 || s->data_len >= s->data_want) {
                s->phase = CT_STATUS_OUT;
            }
        }
        return false;
    case CT_DATA_OUT:
        if (ep_out_ready(s, 0)) {
            ep_out_give(s, 0, s->data, s->data_want);
            s->phase = CT_STATUS_IN;
        }
        return false;
    case CT_STATUS_IN:
        if (ep_stalled(s, 0, true)) {
            s->ctl_failed = true;
            s->phase = CT_IDLE;
            return true;
        }
        if (ep_in_ready(s, 0)) {
            uint8_t dummy[64];
            DBG("  status in (tsiz 0x%08x)", REG(s, DIEP(0) + EP_TSIZ));
            ep_in_take(s, 0, dummy, sizeof(dummy));
            s->phase = CT_IDLE;
            return true;
        }
        return false;
    case CT_STATUS_OUT:
        if (ep_out_ready(s, 0)) {
            DBG("  status out (tsiz 0x%08x)", REG(s, DOEP(0) + EP_TSIZ));
            ep_out_give(s, 0, NULL, 0);
            s->phase = CT_IDLE;
            return true;
        }
        return false;
    default:
        return true;
    }
}

/* ---------------- HID report descriptor parser ---------------- */

static int32_t hid_sval(const uint8_t *p, int n)
{
    switch (n) {
    case 1: return (int8_t)p[0];
    case 2: return (int16_t)(p[0] | p[1] << 8);
    case 4: return (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
    default: return 0;
    }
}

static uint32_t hid_uval(const uint8_t *p, int n)
{
    switch (n) {
    case 1: return p[0];
    case 2: return p[0] | p[1] << 8;
    case 4: return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    default: return 0;
    }
}

static void hid_parse(HidIface *h, const uint8_t *d, int len)
{
    uint16_t page = 0, rsize = 0, rcount = 0;
    int32_t lmin = 0, lmax = 0;
    uint8_t rid = 0;
    uint16_t usages[16] = { 0 };
    int nusage = 0;
    uint16_t umin = 0, umax = 0;
    uint16_t offset[256] = { 0 };

    h->nfields = 0;
    for (int i = 0; i < len;) {
        uint8_t b = d[i];
        int sz = (b & 3) == 3 ? 4 : (b & 3);
        int tag = b & 0xfc;
        const uint8_t *v = d + i + 1;
        if (i + 1 + sz > len) {
            break;
        }
        switch (tag) {
        case 0x04: page = hid_uval(v, sz); break;           /* usage page */
        case 0x14: lmin = hid_sval(v, sz); break;
        case 0x24: lmax = lmin < 0 ? hid_sval(v, sz) : (int32_t)hid_uval(v, sz);
                   break;
        case 0x74: rsize = hid_uval(v, sz); break;
        case 0x94: rcount = hid_uval(v, sz); break;
        case 0x84: rid = hid_uval(v, sz); h->has_report_ids = true; break;
        case 0x08: if (nusage < 16) {                       /* usage */
                       usages[nusage++] = hid_uval(v, sz);
                   }
                   break;
        case 0x18: umin = hid_uval(v, sz); break;
        case 0x28: umax = hid_uval(v, sz); break;
        case 0x80:                                          /* input */
            if (h->nfields < HID_MAX_FIELDS) {
                HidField *f = &h->fields[h->nfields++];
                uint32_t flags = hid_uval(v, sz);
                f->report_id = rid;
                f->bit_offset = offset[rid];
                f->size = rsize;
                f->count = rcount;
                f->usage_page = page;
                memcpy(f->usage, usages, sizeof(usages));
                for (int k = nusage; k < 16 && nusage; k++) {
                    f->usage[k] = usages[nusage - 1];
                }
                f->usage_min = nusage ? 0 : umin;
                f->usage_max = nusage ? 0 : umax;
                if (!nusage && umin <= umax) {
                    for (int k = 0; k < 16; k++) {
                        f->usage[k] = umin + k;
                    }
                }
                f->logical_min = lmin;
                f->logical_max = lmax;
                f->constant = flags & 1;
                f->variable = flags & 2;
                f->relative = flags & 4;
            }
            offset[rid] += rsize * rcount;
            /* fall through: local items reset */
        case 0x90: case 0xb0: case 0xa0: case 0xc0:         /* out/feature/coll */
            nusage = 0;
            umin = umax = 0;
            break;
        default:
            break;
        }
        i += 1 + sz;
    }
}

static int32_t hid_extract(const uint8_t *rep, int len, int bit, int size,
                           bool sign)
{
    uint32_t v = 0;
    if (size <= 0 || size > 32) {
        return 0;                       /* not a value this decoder handles */
    }
    for (int k = 0; k < size; k++) {
        int b = bit + k;
        if (b / 8 < len && (rep[b / 8] >> (b % 8)) & 1) {
            v |= 1u << k;
        }
    }
    if (sign && size < 32 && (v & (1u << (size - 1)))) {
        v |= ~0u << size;
    }
    return (int32_t)v;
}

/* US keyboard layout, HID usages 0x04..0x38 */
static char hid_key_char(uint8_t usage, bool shift)
{
    static const char lo[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
    static const char hi[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";
    if (usage >= 0x04 && usage <= 0x38) {
        return (shift ? hi : lo)[usage - 0x04];
    }
    return 0;
}

static void input_add_char(Esp32P4UsbInput *in, char c)
{
    if (c == '\b') {
        if (in->text_len) {
            in->text_len--;
        }
    } else if (c == '\n' || (c >= 0x20 && c < 0x7f)) {
        if (in->text_len >= sizeof(in->text) - 1) {
            memmove(in->text, in->text + 64, in->text_len - 64);
            in->text_len -= 64;
        }
        in->text[in->text_len++] = c;
    }
    in->text[in->text_len] = 0;
    in->generation++;
}

static void hid_report(Esp32P4UsbOtgState *s, HidIface *h, const uint8_t *rep,
                       int len)
{
    Esp32P4UsbInput *in = &s->input;
    uint8_t rid = 0;
    const uint8_t *body = rep;
    int blen = len;

    if (h->has_report_ids && len > 0) {
        rid = rep[0];
        body = rep + 1;
        blen = len - 1;
    }
    in->reports++;

    uint8_t mods = 0, keys[16];
    int nkeys = 0;
    bool keyboard = false, pointer = false;
    int32_t x = 0, y = 0, wheel = 0;
    bool has_x = false, has_y = false, x_rel = false, y_rel = false;
    int32_t xmax = 0, ymax = 0;
    uint32_t buttons = 0;

    for (int i = 0; i < h->nfields; i++) {
        HidField *f = &h->fields[i];
        if (f->report_id != rid || f->constant) {
            continue;
        }
        bool sign = f->logical_min < 0;
        /* stop at the end of the report: the descriptor may claim more */
        for (int k = 0; k < f->count &&
                        f->bit_offset + k * f->size < blen * 8; k++) {
            int32_t v = hid_extract(body, blen, f->bit_offset + k * f->size,
                                    f->size, sign);
            uint16_t usage = f->variable ? f->usage[MIN(k, 15)] : v;
            if (f->usage_page == 0x07) {            /* keyboard */
                keyboard = true;
                if (f->variable && usage >= 0xe0 && usage <= 0xe7 && v) {
                    mods |= 1 << (usage - 0xe0);
                } else if (!f->variable && v && nkeys < 16) {
                    keys[nkeys++] = v;
                }
            } else if (f->usage_page == 0x09) {      /* buttons */
                int nb = f->variable ? usage : v;
                if (v && nb >= 1 && nb <= 32) {
                    buttons |= 1u << (nb - 1);
                }
                pointer = true;
            } else if (f->usage_page == 0x01) {      /* generic desktop */
                if (usage == 0x30) {
                    x = v; has_x = true; x_rel = f->relative;
                    xmax = f->logical_max;
                } else if (usage == 0x31) {
                    y = v; has_y = true; y_rel = f->relative;
                    ymax = f->logical_max;
                } else if (usage == 0x38) {
                    wheel = v;
                }
                pointer = true;
            }
        }
    }

    if (keyboard) {
        bool shift = mods & 0x22;
        for (int i = 0; i < nkeys; i++) {
            bool was_down = false;
            for (int j = 0; j < in->nkeys; j++) {
                was_down |= in->keys[j] == keys[i];
            }
            if (!was_down) {
                char c = hid_key_char(keys[i], shift);
                otg_log("keyboard: usage 0x%02x modifiers 0x%02x '%s'", keys[i],
                        mods, c == '\n' ? "\\n" : c == '\b' ? "\\b" :
                        c >= 0x20 ? (char[]){ c, 0 } : "");
                if (c) {
                    input_add_char(in, c);
                }
            }
        }
        memcpy(in->keys, keys, nkeys);
        in->nkeys = nkeys;
        in->modifiers = mods;
        in->generation++;
    }
    if (pointer) {
        if (has_x) {
            if (x_rel) {
                in->x = CLAMP(in->x + x * 8, 0, 32767);
            } else if (xmax > 0) {
                in->x = (int64_t)x * 32767 / xmax;
            }
        }
        if (has_y) {
            if (y_rel) {
                in->y = CLAMP(in->y + y * 8, 0, 32767);
            } else if (ymax > 0) {
                in->y = (int64_t)y * 32767 / ymax;
            }
        }
        if (buttons != in->buttons || wheel) {
            otg_log("%s: buttons=0x%x wheel=%d pos=%d,%d", h->kind, buttons,
                    wheel, in->x, in->y);
        }
        DBG("%s: pos %d,%d buttons 0x%x", h->kind, in->x, in->y, buttons);
        in->buttons = buttons;
        in->generation++;
    }
}

/* ---------------- enumeration ---------------- */

static void parse_config(Esp32P4UsbOtgState *s)
{
    const uint8_t *c = s->config;
    int cur_iface = -1, cur_class = 0, cur_proto = 0, cur_sub = 0, cur_alt = 0;
    HidIface *cur_hid = NULL;

    s->nhid = 0;
    memset(&s->spk, 0, sizeof(s->spk));
    for (int i = 0; i + 1 < s->config_len && c[i] >= 2; i += c[i]) {
        const uint8_t *d = c + i;
        if (i + d[0] > s->config_len) {
            break;                                      /* truncated */
        }
        switch (d[1]) {
        case 4:                                         /* interface */
            if (d[0] < 9) {
                break;
            }
            cur_iface = d[2];
            cur_alt = d[3];
            cur_class = d[5];
            cur_sub = d[6];
            cur_proto = d[7];
            cur_hid = NULL;
            otg_log("  interface %d: class 0x%02x subclass 0x%02x protocol %d",
                    d[2], d[5], d[6], d[7]);
            if (cur_class == 3 && s->nhid < MAX_HID) {
                cur_hid = &s->hid[s->nhid++];
                memset(cur_hid, 0, sizeof(*cur_hid));
                cur_hid->iface = cur_iface;
                cur_hid->protocol = cur_proto;
            }
            break;
        case 0x21:                                      /* HID descriptor */
            if (cur_hid && d[0] >= 9) {
                cur_hid->report_desc_len = d[7] | d[8] << 8;
            }
            break;
        case 5:                                         /* endpoint */
            if (cur_hid && d[0] >= 7 && (d[2] & 0x80) && (d[3] & 3) == 3 && !cur_hid->ep) {
                cur_hid->ep = d[2] & 0x0f;
            }
            /* audio streaming (class 1, subclass 2): isochronous OUT */
            if (cur_class == 1 && cur_sub == 2 && d[0] >= 7 && !(d[2] & 0x80) &&
                (d[3] & 3) == 1 && !s->spk.found && (d[2] & 0x0f)) {
                s->spk.found = true;
                s->spk.iface = cur_iface;
                s->spk.alt = cur_alt;
                s->spk.ep = d[2] & 0x0f;
                s->spk.max_packet = (d[4] | d[5] << 8) & 0x7ff;
                otg_log("  audio: speaker on interface %d alternate %d, "
                        "endpoint 0x%02x (%u bytes)", cur_iface, cur_alt,
                        s->spk.ep, s->spk.max_packet);
            }
            break;
        }
    }
}

static void copy_string(char *dst, size_t cap, const uint8_t *d, int len)
{
    size_t o = 0;
    for (int i = 2; i + 1 < len && i < d[0] && o + 1 < cap; i += 2) {
        o += d[i] >= 0x20 && d[i] < 0x7f ? (dst[o] = d[i], 1) : 0;
    }
    dst[o] = 0;
}

/*
 * Enumeration, as a PC does it. Each step starts a control transfer; the
 * next step runs when it is over (s->data holds what it returned).
 * Returns false when enumeration is complete. Steps 0..4 are essential.
 */
#define ENUM_ESSENTIAL_STEPS 5
#define ENUM_HID_FIRST_STEP  8

static bool enum_next(Esp32P4UsbOtgState *s)
{
    int step = s->step++;

    switch (step) {
    case 0:
        ctl_start(s, 0x80, 6, 0x0100, 0, 64);           /* device descriptor */
        return true;
    case 1:
        ctl_start(s, 0x00, 5, 1, 0, 0);                 /* SET_ADDRESS 1 */
        return true;
    case 2:
        ctl_start(s, 0x80, 6, 0x0100, 0, 18);
        return true;
    case 3:
        memcpy(s->devdesc, s->data, 18);
        otg_log("device %04x:%04x USB %x.%02x class 0x%02x, %d configuration(s)",
                s->devdesc[8] | s->devdesc[9] << 8,
                s->devdesc[10] | s->devdesc[11] << 8, s->devdesc[3],
                s->devdesc[2], s->devdesc[4], s->devdesc[17]);
        ctl_start(s, 0x80, 6, 0x0200, 0, 9);            /* config header */
        return true;
    case 4:
        s->config_len = MIN(s->data[2] | s->data[3] << 8, sizeof(s->data));
        ctl_start(s, 0x80, 6, 0x0200, 0, s->config_len);
        return true;
    case 5:
        g_free(s->config);
        s->config_len = s->data_len;
        s->config = g_memdup2(s->data, s->data_len);
        /* manufacturer string (index 0, the language list, if none) */
        ctl_start(s, 0x80, 6, 0x0300 | s->devdesc[14], 0x0409, 64);
        return true;
    case 6:
        if (s->devdesc[14] && !s->ctl_failed) {
            copy_string(s->manufacturer, sizeof(s->manufacturer), s->data,
                        s->data_len);
        }
        ctl_start(s, 0x80, 6, 0x0300 | s->devdesc[15], 0x0409, 64);
        return true;
    case 7:
        if (s->devdesc[15] && !s->ctl_failed) {
            copy_string(s->product, sizeof(s->product), s->data, s->data_len);
        }
        otg_log("device \"%s\" by \"%s\"", s->product, s->manufacturer);
        parse_config(s);
        ctl_start(s, 0x00, 9, s->config_len > 5 ? s->config[5] : 1, 0, 0);
        return true;
    default: {
        /* per HID interface: SET_IDLE 0, then its report descriptor */
        int k = (step - ENUM_HID_FIRST_STEP) / 2;
        bool get_report_desc = (step - ENUM_HID_FIRST_STEP) % 2;

        if (!get_report_desc && k > 0) {
            HidIface *prev = &s->hid[k - 1];
            hid_parse(prev, s->data, s->ctl_failed ? 0 : s->data_len);
        }
        if (k >= s->nhid) {
            /* then start the speaker's stream, as a PC playing sound */
            if (s->beep && s->spk.found && !get_report_desc &&
                !s->spk.streaming) {
                ctl_start(s, 0x01, 0x0b, s->spk.alt, s->spk.iface, 0);
                s->spk.streaming = true;    /* confirmed in enum_finish */
                return true;
            }
            return false;
        }
        HidIface *h = &s->hid[k];
        if (!get_report_desc) {
            ctl_start(s, 0x21, 0x0a, 0, h->iface, 0);
        } else {
            ctl_start(s, 0x81, 6, 0x2200, h->iface,
                      MIN(h->report_desc_len ? h->report_desc_len : 256,
                          sizeof(s->data)));
        }
        return true;
    }
    }
}

static void enum_finish(Esp32P4UsbOtgState *s)
{
    for (int k = 0; k < s->nhid; k++) {
        HidIface *h = &s->hid[k];
        bool kbd = false, mouse = false, abs = false;
        for (int i = 0; i < h->nfields; i++) {
            kbd |= h->fields[i].usage_page == 0x07;
            if (h->fields[i].usage_page == 0x01 && h->fields[i].usage[0] == 0x30) {
                mouse = true;
                abs |= !h->fields[i].relative;
            }
        }
        h->kind = kbd ? "keyboard" : mouse ? (abs ? "absolute mouse" : "mouse")
                                           : "HID device";
        otg_log("connected: %s on interface %d, endpoint 0x%02x (%d fields)",
                h->kind, h->iface, 0x80 | h->ep, h->nfields);
    }
    if (s->spk.streaming) {
        if (s->ctl_failed) {
            otg_log("audio: the speaker refused alternate setting %d", s->spk.alt);
            s->spk.streaming = false;
        } else {
            otg_log("audio: playing a chime every two seconds into the "
                    "speaker (48 kHz stereo)");
            s->spk.pos = s->spk.backlog = 0;
            s->spk.given_ns = s->spk.busy_ns = s->spk.hold_ns = 0;
            s->spk.next_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SPK_UFRAME_NS;
            timer_mod(s->spk_timer, s->spk.next_ns);
        }
    }
    s->input.speaker = s->spk.streaming;
    s->input.connected = true;
    s->input.generation++;
}

/* ---------------- speaker: the test sound ---------------- */

/*
 * Two seconds of sound: a soft two-note chime, E5 at 0 s and C5 at 0.5 s,
 * as a doorbell. Each note is bell-like (fundamental with weaker second and
 * third harmonics that die out faster), with a 6 ms attack and an
 * exponential decay; the loop ends in silence, so that it joins smoothly.
 * Peak about -16 dBFS.
 */
static int16_t *spk_make_sound(void)
{
    float *mix = g_new0(float, SPK_LOOP);
    int16_t *out = g_new(int16_t, SPK_LOOP);
    static const struct { int start_ms; float freq; } notes[] = {
        { 0, 659.26f }, { 500, 523.25f },
    };
    const int attack = SPK_RATE * 6 / 1000, len = SPK_RATE * 14 / 10;

    for (size_t n = 0; n < ARRAY_SIZE(notes); n++) {
        int start = SPK_RATE * notes[n].start_ms / 1000;
        for (int i = 0; i < len && start + i < SPK_LOOP; i++) {
            float t = (float)i / SPK_RATE;
            float env = i < attack ? 0.5f - 0.5f * cosf((float)G_PI * i / attack)
                                   : expf(-(t - (float)attack / SPK_RATE) / 0.32f);
            float w = 2 * (float)G_PI * notes[n].freq * t;
            float v = sinf(w) + 0.30f * expf(-t / 0.12f) * sinf(2 * w) +
                      0.12f * expf(-t / 0.06f) * sinf(3 * w);
            if (i > len - SPK_RATE / 10) {           /* fade the tail out */
                env *= (float)(len - i) / (SPK_RATE / 10);
            }
            mix[start + i] += 0.13f * env * v;
        }
    }
    for (int i = 0; i < SPK_LOOP; i++) {
        out[i] = (int16_t)CLAMP(lrintf(mix[i] * 32767), -32768, 32767);
    }
    g_free(mix);
    return out;
}

/* One microframe: 6 frames are due; send what the armed endpoint takes */
static void spk_tick(void *opaque)
{
    Esp32P4UsbOtgState *s = opaque;
    Speaker *k = &s->spk;

    if (!k->streaming || s->hstate != HOST_RUNNING) {
        return;
    }
    /* Microframes since this tick was due: their frames are due too */
    int64_t start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t missed = MAX(start - k->next_ns, 0) / SPK_UFRAME_NS;
    k->backlog = MIN(k->backlog + (missed + 1) * SPK_FRAMES_UFRAME,
                     (int64_t)SPK_MAX_BACKLOG * 2);
    if (k->backlog > SPK_MAX_BACKLOG) {
        /* too late: delay the sound rather than skip it (no click) */
        k->dropped += k->backlog - SPK_MAX_BACKLOG;
        k->backlog = SPK_MAX_BACKLOG;
    }
    uint32_t ctl = REG(s, DOEP(k->ep) + EP_CTL);
    /* armed, and the guest had its time since the last packet */
    if ((ctl & CTL_EPENA) && !(ctl & CTL_NAKSTS) && !s->gonak &&
        start >= k->hold_ns) {
        /* one frame more than nominal to catch up, within the packet size */
        uint32_t n = MIN(k->backlog, SPK_FRAMES_UFRAME + 1);
        n = MIN(n, (uint32_t)(k->max_packet / 4));
        uint8_t pkt[4 * (SPK_FRAMES_UFRAME + 1)];
        for (uint32_t i = 0; i < n; i++) {
            int16_t v = s->sound[k->pos];
            k->pos = (k->pos + 1) % SPK_LOOP;
            stw_le_p(pkt + 4 * i, v);           /* left */
            stw_le_p(pkt + 4 * i + 2, v);       /* right */
        }
        ep_out_give(s, k->ep, pkt, n * 4);
        k->given_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        k->backlog -= n;
        k->delivered += n;
    }
    /*
     * The next microframe of the grid, never in the past: a timer re-armed
     * in the past runs again at once, in the same pass of the main loop.
     * On a slow host (QEMU in a phone's browser), where a tick takes longer
     * than a microframe, the main loop then never got out of its timers: no
     * I/O, no wasm port polling, the boot hung once the stream started.
     * Missed microframes are counted at the next tick (above), and the main
     * loop gets at least as long as the tick took before the next one.
     */
    int64_t end = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    k->next_ns += (missed + 1) * SPK_UFRAME_NS;
    k->next_ns = MAX(k->next_ns, end + MAX(end - start, (int64_t)1000));
    timer_mod(s->spk_timer, k->next_ns);
}

/*
 * The device armed the speaker endpoint again: the time since the last
 * packet is what the guest takes to handle one. A real ESP32-P4 takes a
 * few microseconds, as do QEMU natively (8 us) or in a desktop browser
 * (40 to 50 us): within a microframe, the stream goes at full rate. A
 * slower guest (QEMU in a phone's browser: hundreds of microseconds) gets
 * packets ever further apart, by the cube of how much slower than a
 * microframe it is: fed one per microframe, its usb_audio task took all of
 * core 0 and the boot stopped before the network was up. Its sound is late
 * and choppy, but it runs. A sample counts for at most twice the average
 * plus a microframe, so that a pause of the browser does not hold a fast
 * guest.
 */
static void spk_rearmed(Esp32P4UsbOtgState *s)
{
    Speaker *k = &s->spk;

    if (!k->streaming || !k->given_ns) {
        return;
    }
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t t = MIN(now - k->given_ns, 2 * k->busy_ns + SPK_UFRAME_NS);
    k->busy_ns += (t - k->busy_ns) / 8;
    k->hold_ns = 0;
    if (k->busy_ns > SPK_UFRAME_NS) {
        double slow = (double)k->busy_ns / SPK_UFRAME_NS;
        k->hold_ns = k->given_ns +
                     (int64_t)MIN(SPK_UFRAME_NS * slow * slow * slow,
                                  (double)NANOSECONDS_PER_SECOND);
    }
    k->given_ns = 0;
}

/* ---------------- host main loop (1 ms) ---------------- */

static void host_detach(Esp32P4UsbOtgState *s, const char *why)
{
    if (s->hstate >= HOST_ENUM) {
        otg_log("device disconnected (%s)", why);
    }
    s->hstate = HOST_OFF;
    s->phase = CT_IDLE;
    s->nhid = 0;
    s->spk.streaming = false;
    timer_del(s->spk_timer);
    s->input.speaker = false;
    s->input.connected = false;
    s->input.generation++;
}

static void host_tick(void *opaque)
{
    Esp32P4UsbOtgState *s = opaque;
    bool connected = !(REG(s, DCTL) & DCTL_SFTDISCON) && (REG(s, GAHBCFG) & 1);

    s->frame++;
    if (REG(s, GINTMSK) & GINT_SOF) {
        s->gintsts |= GINT_SOF;
    }
    if (!connected && s->hstate != HOST_OFF) {
        host_detach(s, "soft disconnect");
    }
    switch (s->hstate) {
    case HOST_OFF:
        if (connected) {
            s->hstate = HOST_ATTACH;
            s->wait_ms = 100;
        }
        break;
    case HOST_ATTACH:
        if (--s->wait_ms <= 0) {
            s->gintsts |= GINT_USBRST;
            s->hstate = HOST_RESET;
            s->wait_ms = 10;
        }
        break;
    case HOST_RESET:
        if (--s->wait_ms <= 0) {
            s->gintsts |= GINT_ENUMDNE;     /* DSTS reports high speed */
            s->hstate = HOST_ENUM;
            s->step = 0;
            s->wait_ms = 20;
            otg_log("device attached, high speed: enumerating");
        }
        break;
    case HOST_ENUM:
        if (s->wait_ms > 0) {
            s->wait_ms--;
            break;
        }
        /*
         * One transfer phase per millisecond, and a pause between control
         * transfers, as a real host leaves the device's task time to
         * process the previous completion before the next SETUP.
         */
        if (s->phase == CT_IDLE) {
            if (s->ctl_failed && s->step <= ENUM_ESSENTIAL_STEPS) {
                otg_log("enumeration failed at step %d", s->step - 1);
                s->hstate = HOST_RUNNING;
                break;
            }
            if (!enum_next(s)) {
                enum_finish(s);
                s->hstate = HOST_RUNNING;
                break;
            }
        }
        if (ctl_step(s)) {
            s->wait_ms = 2;
        }
        break;
    case HOST_RUNNING:
        for (int k = 0; k < s->nhid; k++) {
            HidIface *h = &s->hid[k];
            if (h->ep && ep_in_ready(s, h->ep)) {
                uint8_t rep[64];
                int n = ep_in_take(s, h->ep, rep, sizeof(rep));
                hid_report(s, h, rep, n);
            }
        }
        break;
    }
    otg_update_irq(s);
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
}

/* ---------------- MMIO ---------------- */

static uint64_t otg_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4UsbOtgState *s = opaque;

    switch (addr) {
    case GOTGCTL:
        return REG(s, addr) | (1u << 16) | (1u << 18) | (1u << 19);
    case GRSTCTL:
        return (REG(s, addr) & ~(GRSTCTL_CSRST | GRSTCTL_RXFFLSH |
                                 GRSTCTL_TXFFLSH)) | GRSTCTL_AHBIDL | GRSTCTL_DONE;
    case GINTSTS:
        return otg_gintsts(s);
    case GSNPSID:
        return 0x4f54400a;
    case GHWCFG1:
        return 0;
    case GHWCFG2:
        return 0x215fffd0;
    case GHWCFG3:
        return 0x03805eb5;
    case GHWCFG4:
        return 0xdff1a030;
    case DSTS:
        return (s->frame & 0x3fff) << 8;   /* enumerated speed: high */
    case DAINT:
        otg_update_irq(s);
        return REG(s, DAINT);
    default:
        return addr < REGS_SIZE ? s->regs[addr / 4] : 0;
    }
}

static void otg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Esp32P4UsbOtgState *s = opaque;

    if (addr >= REGS_SIZE) {
        return;                 /* data FIFOs: unused in DMA mode */
    }
    if (addr >= DIEP(0) && addr < DIEP(NUM_EP)) {
        int n = (addr - DIEP(0)) / 0x20;
        hwaddr r = (addr - DIEP(0)) % 0x20;
        if (r == EP_CTL) {
            uint32_t ctl = REG(s, addr);
            if (val & CTL_SNAK) {
                ctl |= CTL_NAKSTS;
                REG(s, DIEP(n) + EP_INT) |= IINT_INEPNE;
            }
            if (val & CTL_CNAK) {
                ctl &= ~CTL_NAKSTS;
            }
            ctl = (ctl & (CTL_NAKSTS | CTL_EPENA)) | (val & ~(CTL_WO | CTL_EPDIS | CTL_NAKSTS));
            if (val & CTL_EPDIS) {
                ctl &= ~CTL_EPENA;
                REG(s, DIEP(n) + EP_INT) |= INT_EPDISD;
            }
            REG(s, addr) = ctl;
        } else if (r == EP_INT) {
            REG(s, addr) &= ~val;
        } else {
            REG(s, addr) = val;
        }
        otg_update_irq(s);
        return;
    }
    if (addr >= DOEP(0) && addr < DOEP(NUM_EP)) {
        int n = (addr - DOEP(0)) / 0x20;
        hwaddr r = (addr - DOEP(0)) % 0x20;
        if (r == EP_CTL) {
            uint32_t ctl = REG(s, addr);
            if (val & CTL_SNAK) {
                ctl |= CTL_NAKSTS;
            }
            if (val & CTL_CNAK) {
                ctl &= ~CTL_NAKSTS;
            }
            ctl = (ctl & (CTL_NAKSTS | CTL_EPENA)) | (val & ~(CTL_WO | CTL_EPDIS | CTL_NAKSTS));
            if (val & CTL_EPDIS) {
                ctl &= ~CTL_EPENA;
                REG(s, DOEP(n) + EP_INT) |= INT_EPDISD;
            }
            if (n == s->spk.ep && (ctl & CTL_EPENA)) {
                spk_rearmed(s);
            }
            REG(s, addr) = ctl;
        } else if (r == EP_INT) {
            REG(s, addr) &= ~val;
        } else {
            REG(s, addr) = val;
        }
        otg_update_irq(s);
        return;
    }
    switch (addr) {
    case GRSTCTL:
        if (val & GRSTCTL_CSRST) {
            uint32_t keep_dctl = REG(s, DCTL);
            memset(s->regs, 0, sizeof(s->regs));
            REG(s, DCTL) = keep_dctl;
            s->gintsts = 0;
        }
        REG(s, addr) = val & ~(GRSTCTL_CSRST | GRSTCTL_RXFFLSH | GRSTCTL_TXFFLSH);
        break;
    case GINTSTS:
        s->gintsts &= ~(val & GINT_W1C);
        break;
    case DCTL:
        /* SGINAK/CGINAK/SGONAK/CGONAK are write-only commands */
        if (val & DCTL_SGONAK) {
            s->gonak = true;
        }
        if (val & DCTL_CGONAK) {
            s->gonak = false;
        }
        REG(s, addr) = val & ~(DCTL_SGONAK | DCTL_CGONAK | (3u << 7));
        break;
    case DAINT:
        break;
    default:
        s->regs[addr / 4] = val;
    }
    otg_update_irq(s);
}

static const MemoryRegionOps otg_ops = {
    .read = otg_read,
    .write = otg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void otg_reset(DeviceState *dev)
{
    Esp32P4UsbOtgState *s = ESP32P4_USB_OTG(dev);

    memset(s->regs, 0, sizeof(s->regs));
    REG(s, DCTL) = DCTL_SFTDISCON;
    s->gintsts = 0;
    host_detach(s, "reset");
    memset(&s->input, 0, sizeof(s->input));
    s->input.x = s->input.y = 16384;
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
}

static void otg_init(Object *obj)
{
    Esp32P4UsbOtgState *s = ESP32P4_USB_OTG(obj);

    memory_region_init_io(&s->mmio, obj, &otg_ops, s, TYPE_ESP32P4_USB_OTG,
                          OTG_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, host_tick, s);
    s->spk_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spk_tick, s);
    usb_otg_singleton = s;
}

static void otg_realize(DeviceState *dev, Error **errp)
{
    Esp32P4UsbOtgState *s = ESP32P4_USB_OTG(dev);
    s->sound = spk_make_sound();
}

static const Property otg_properties[] = {
    DEFINE_PROP_BOOL("beep", Esp32P4UsbOtgState, beep, true),
};

static void otg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = otg_realize;
    device_class_set_legacy_reset(dc, otg_reset);
    device_class_set_props(dc, otg_properties);
}

static const TypeInfo otg_info = {
    .name = TYPE_ESP32P4_USB_OTG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32P4UsbOtgState),
    .instance_init = otg_init,
    .class_init = otg_class_init,
};

static void otg_register_types(void)
{
    type_register_static(&otg_info);
}

type_init(otg_register_types)
