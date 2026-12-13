/*
 * ESP32-P4 camera path, functional model: MIPI-CSI host + bridge, ISP and
 * the DesignWare AXI DMA (DW-GDMA) that moves the bridge output to memory.
 *
 * There is no MIPI link: a frame clock produces a fixed image (a generated
 * test card, or a PPM file given with the "image" property) in the bridge's
 * output format, YUV420 packed O_UYY_E_VYY (line 0: U Y Y ..., line 1:
 * V Y Y ...), and pushes it through the DW-GDMA linked list exactly as the
 * hardware's handshake would: one block (frame) per link list item, item
 * write-back with the valid bit cleared, block-done interrupt.
 * Each frame also raises the ISP "IDI frame" interrupt (int_raw bit 28),
 * which drivers use as the CSI frame-end marker.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "qom/object.h"
#include "ui/vgafont.h"
#include "hw/usb/esp32p4_usb_otg.h"

#define TYPE_ESP32P4_CAMERA "esp32p4.camera"
OBJECT_DECLARE_SIMPLE_TYPE(Esp32P4CameraState, ESP32P4_CAMERA)

#define DW_CHANNELS             4
/* DW-GDMA common registers */
#define DMAC_CFG0               0x010
#define DMAC_CHEN0              0x018
#define DMAC_CHEN1              0x01c
#define DMAC_INTSTATUS0         0x030
#define DMAC_RESET0             0x058
/* DW-GDMA channel registers, channel n at 0x100 * (n + 1) */
#define CH_BASE(n)              (0x100 * ((n) + 1))
#define CH_SAR0                 0x00
#define CH_DAR0                 0x08
#define CH_BLOCK_TS0            0x10
#define CH_CTL0                 0x18
#define CH_CTL1                 0x1c
#define CH_LLP0                 0x28
#define CH_LLP1                 0x2c
#define CH_STATUS0              0x30
#define CH_INTSTATUS_ENA0       0x80
#define CH_INTSTATUS0           0x88
#define CH_INTSIGNAL_ENA0       0x90
#define CH_INTCLEAR0            0x98

#define CTL1_IOC_BLKTFR         (1u << 26)
#define CTL1_LLI_LAST           (1u << 30)
#define CTL1_LLI_VALID          (1u << 31)
#define CH_EV_BLOCK_TFR_DONE    (1u << 0)
#define CH_EV_DMA_TFR_DONE      (1u << 1)

#define ISP_INT_RAW             0x64
#define ISP_INT_ST              0x68
#define ISP_INT_ENA             0x6c
#define ISP_INT_CLR             0x70
#define ISP_IDI_FRAME_INT       (1u << 28)

#define CSI_HOST_PHY_STOPSTATE  0x4c

struct Esp32P4CameraState {
    SysBusDevice parent_obj;

    MemoryRegion dma_mr, isp_mr, host_mr, brg_mr;
    qemu_irq dma_irq, isp_irq;
    QEMUTimer *frame_timer;

    uint32_t dma[0x500 / 4];
    uint32_t isp[0x400 / 4];
    uint32_t host[0x800 / 4];
    uint32_t brg[0x800 / 4];
    uint32_t chen;              /* enabled channels */
    uint32_t isp_int_raw;

    /* Image */
    char *image_path;
    uint8_t *file_rgb;          /* loaded PPM, file_w * file_h * 3 */
    uint32_t file_w, file_h;
    uint32_t width, height;     /* current frame size */
    uint32_t frame_ms;
    uint8_t *rgb;               /* width * height * 3: composed frame */
    uint8_t *base;              /* static background of rgb */
    uint32_t last_generation;   /* USB input state drawn */
    uint8_t *packed;            /* O_UYY_E_VYY */
    size_t packed_len;
    int64_t last_second;
    uint64_t frames;
    uint64_t starved;
};

/* ---------- image ---------- */

static bool cam_load_ppm(Esp32P4CameraState *s)
{
    g_autofree char *data = NULL;
    gsize len;
    unsigned w, h, maxv;
    int off = 0;

    if (!g_file_get_contents(s->image_path, &data, &len, NULL)) {
        error_report("esp32p4.camera: cannot read %s", s->image_path);
        return false;
    }
    if (sscanf(data, "P6 %u %u %u%n", &w, &h, &maxv, &off) != 3 ||
        maxv != 255 || !w || !h || w > 16384 || h > 16384 || (gsize)off + 1 + (gsize)w * h * 3 > len) {
        error_report("esp32p4.camera: %s is not a binary 8-bit PPM (P6)",
                     s->image_path);
        return false;
    }
    s->file_w = w;
    s->file_h = h;
    s->file_rgb = g_memdup2(data + off + 1, (gsize)w * h * 3);
    return true;
}

static void put_text(Esp32P4CameraState *s, int x0, int y0, int scale,
                     const char *txt, uint8_t r, uint8_t g, uint8_t b)
{
    for (int c = 0; txt[c]; c++) {
        const uint8_t *glyph = vgafont16 + (uint8_t)txt[c] * 16;
        for (int gy = 0; gy < 16; gy++) {
            for (int gx = 0; gx < 8; gx++) {
                if (!(glyph[gy] & (0x80 >> gx))) {
                    continue;
                }
                for (int sy = 0; sy < scale; sy++) {
                    for (int sx = 0; sx < scale; sx++) {
                        int x = x0 + (c * 8 + gx) * scale + sx;
                        int y = y0 + gy * scale + sy;
                        if (x >= 0 && y >= 0 && x < (int)s->width &&
                            y < (int)s->height) {
                            uint8_t *p = s->rgb + (y * s->width + x) * 3;
                            p[0] = r; p[1] = g; p[2] = b;
                        }
                    }
                }
            }
        }
    }
}

static void fill_rect(Esp32P4CameraState *s, int x0, int y0, int w, int h,
                      uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = MAX(y0, 0); y < MIN(y0 + h, (int)s->height); y++) {
        for (int x = MAX(x0, 0); x < MIN(x0 + w, (int)s->width); x++) {
            uint8_t *p = s->rgb + (y * s->width + x) * 3;
            p[0] = r; p[1] = g; p[2] = b;
        }
    }
}

/*
 * Picture layout (test card): colour bars, title, then the lower part is a
 * text box showing what the USB host received from the device's keyboard,
 * and a status line. A red square follows the pointer. With an image file,
 * the box, status line and pointer are drawn over the image.
 * Edges are on 16-pixel boundaries so that flat areas encode as cheap
 * predicted macroblocks in the H.264 model.
 */
#define BG_R 24
#define BG_G 32
#define BG_B 48

static int card_bar_h(Esp32P4CameraState *s)   { return (s->height / 6) & ~15; }
static int box_top(Esp32P4CameraState *s)      { return (s->height * 2 / 5) & ~15; }
static int status_top(Esp32P4CameraState *s)   { return (s->height - 48) & ~15; }

/* Static background: test card, or the scaled image */
static void cam_draw_base(Esp32P4CameraState *s)
{
    int W = s->width, H = s->height;

    if (s->file_rgb) {
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                uint32_t fx = (uint64_t)x * s->file_w / W;
                uint32_t fy = (uint64_t)y * s->file_h / H;
                memcpy(s->rgb + ((size_t)y * W + x) * 3,
                       s->file_rgb + ((size_t)fy * s->file_w + fx) * 3, 3);
            }
        }
        return;
    }
    static const uint8_t bars[8][3] = {
        {192, 192, 192}, {192, 192, 0}, {0, 192, 192}, {0, 192, 0},
        {192, 0, 192}, {192, 0, 0}, {0, 0, 192}, {16, 16, 16},
    };
    int bar_h = card_bar_h(s);
    char line[96];

    fill_rect(s, 0, 0, W, H, BG_R, BG_G, BG_B);
    for (int i = 0; i < 8; i++) {
        int x0 = (W * i / 8) & ~15, x1 = (W * (i + 1) / 8) & ~15;
        if (i == 7) {
            x1 = W;
        }
        fill_rect(s, x0, 0, x1 - x0, bar_h, bars[i][0], bars[i][1], bars[i][2]);
    }
    const char *title = "JetKVM Mini on QEMU";
    int scale = MAX(1, MIN(3, W / (int)(strlen(title) * 8 + 4)));
    int ty = bar_h + 16;
    put_text(s, (W - (int)strlen(title) * 8 * scale) / 2, ty, scale, title,
             240, 240, 240);
    snprintf(line, sizeof(line), "emulated HDMI input %ux%u", s->width,
             s->height);
    put_text(s, (W - (int)strlen(line) * 8) / 2, ty + 16 * scale + 8, 1,
             line, 160, 200, 255);
}

/* Dynamic parts: text box, status line, pointer */
static void cam_draw_overlay(Esp32P4CameraState *s)
{
    const Esp32P4UsbInput *in = esp32p4_usb_host_get_input();
    int W = s->width;
    int bx = 32, by = box_top(s), bw = W - 64, bh = status_top(s) - 16 - by;
    char line[128];

    /* text box: border, background, then the last lines that fit */
    fill_rect(s, bx, by, bw, bh, 160, 200, 255);
    fill_rect(s, bx + 2, by + 2, bw - 4, bh - 4, 12, 16, 24);
    put_text(s, bx + 12, by + 8, 1, "USB keyboard input:", 160, 200, 255);
    if (in) {
        int cols = MAX(1, (bw - 24) / 16), rows = MAX(1, (bh - 40) / 32);
        int nl = 1, col = 0;
        /* count wrapped lines to know which ones to show */
        for (uint32_t i = 0; i < in->text_len; i++) {
            if (in->text[i] == '\n' || ++col > cols) {
                nl++;
                col = in->text[i] == '\n' ? 0 : 1;
            }
        }
        int first = MAX(0, nl - rows), cur = 0;
        int x = 0, y = 0;
        col = 0;
        char ch[2] = { 0, 0 };
        for (uint32_t i = 0; i <= in->text_len; i++) {
            bool end = i == in->text_len;
            char c = end ? 0 : in->text[i];
            if (c == '\n' || (!end && col >= cols)) {
                cur++;
                col = 0;
                if (c == '\n') {
                    continue;
                }
            }
            x = bx + 12 + col * 16;
            y = by + 32 + (cur - first) * 32;
            if (end) {
                break;
            }
            if (cur >= first) {
                ch[0] = c;
                put_text(s, x, y, 2, ch, 255, 255, 255);
            }
            col++;
        }
        if (cur >= first) {
            fill_rect(s, x + 2, y + 28, 12, 3, 255, 220, 120);  /* caret */
        }
    }

    /* status line */
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    fill_rect(s, 0, status_top(s), W, 48, BG_R, BG_G, BG_B);
    snprintf(line, sizeof(line), "%02d:%02d:%02d  frame %" PRIu64 "  USB: %s",
             tm.tm_hour, tm.tm_min, tm.tm_sec, s->frames,
             !in ? "not modelled" :
             !in->connected ? "waiting for the device" :
             in->speaker ? "keyboard + mouse + speaker (beep every second)"
                         : "keyboard + mouse connected");
    put_text(s, 32, status_top(s) + 16, 1, line, 255, 220, 120);

    /* pointer: a red square centred on the absolute position */
    if (in && in->connected) {
        int px = (int64_t)in->x * (s->width - 1) / 32767;
        int py = (int64_t)in->y * (s->height - 1) / 32767;
        uint8_t g = in->buttons ? 160 : 0;   /* turns orange while pressed */
        fill_rect(s, px - 8, py - 8, 16, 16, 255, g, 0);
    }
}

/* RGB -> BT.601 limited-range YCbCr, packed O_UYY_E_VYY */
static void cam_pack(Esp32P4CameraState *s)
{
    uint32_t W = s->width, H = s->height, ll = W * 3 / 2;

    for (uint32_t y = 0; y < H; y += 2) {
        uint8_t *l0 = s->packed + y * ll, *l1 = l0 + ll;
        for (uint32_t x = 0; x < W; x += 2) {
            int su = 0, sv = 0;
            for (int dy = 0; dy < 2; dy++) {
                for (int dx = 0; dx < 2; dx++) {
                    const uint8_t *p = s->rgb + ((y + dy) * W + x + dx) * 3;
                    int r = p[0], g = p[1], b = p[2];
                    int Y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
                    su += ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                    sv += ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                    (dy ? l1 : l0)[(x / 2) * 3 + 1 + dx] = Y;
                }
            }
            l0[(x / 2) * 3] = (su + 2) / 4;
            l1[(x / 2) * 3] = (sv + 2) / 4;
        }
    }
}

static void cam_prepare(Esp32P4CameraState *s, uint32_t w, uint32_t h)
{
    const Esp32P4UsbInput *in = esp32p4_usb_host_get_input();
    bool redraw = false;

    if (w != s->width || h != s->height || !s->rgb) {
        g_free(s->rgb);
        g_free(s->base);
        g_free(s->packed);
        s->width = w;
        s->height = h;
        s->rgb = g_malloc0((size_t)w * h * 3);
        s->packed_len = (size_t)w * h * 3 / 2;
        s->packed = g_malloc(s->packed_len);
        cam_draw_base(s);
        s->base = g_memdup2(s->rgb, (size_t)w * h * 3);
        redraw = true;
    }
    int64_t sec = time(NULL);
    if (sec != s->last_second) {
        s->last_second = sec;
        redraw = true;
    }
    if (in && in->generation != s->last_generation) {
        s->last_generation = in->generation;
        redraw = true;
    }
    if (redraw) {
        memcpy(s->rgb, s->base, (size_t)w * h * 3);
        cam_draw_overlay(s);
        cam_pack(s);
    }
}

/* ---------- DW-GDMA ---------- */

static uint32_t *ch_reg(Esp32P4CameraState *s, int ch, uint32_t off)
{
    return &s->dma[(CH_BASE(ch) + off) / 4];
}

static void cam_update_irq(Esp32P4CameraState *s)
{
    uint32_t summary = 0;
    for (int ch = 0; ch < DW_CHANNELS; ch++) {
        if (*ch_reg(s, ch, CH_INTSTATUS0) & *ch_reg(s, ch, CH_INTSIGNAL_ENA0)) {
            summary |= 1u << ch;
        }
    }
    s->dma[DMAC_INTSTATUS0 / 4] = summary;
    qemu_set_irq(s->dma_irq, summary != 0);
    qemu_set_irq(s->isp_irq, !!(s->isp_int_raw & s->isp[ISP_INT_ENA / 4]));
}

static void ch_raise(Esp32P4CameraState *s, int ch, uint32_t ev)
{
    if (*ch_reg(s, ch, CH_INTSTATUS_ENA0) & ev) {
        *ch_reg(s, ch, CH_INTSTATUS0) |= ev;
    }
}

/* Transfer one frame on channel ch. Returns false when the current link
 * list item is not valid yet (the channel waits, as the hardware stalls). */
static bool cam_dma_frame(Esp32P4CameraState *s, int ch)
{
    uint32_t lli_addr = *ch_reg(s, ch, CH_LLP0) & ~0x3fu;
    uint32_t lli[16];

    if (!lli_addr) {
        return false;
    }
    dma_memory_read(&address_space_memory, lli_addr, lli, sizeof(lli),
                    MEMTXATTRS_UNSPECIFIED);
    uint32_t ctl_hi = lli[9];
    if (!(ctl_hi & CTL1_LLI_VALID)) {
        return false;
    }
    uint32_t dar = lli[2];
    uint32_t items = lli[4] + 1;
    uint32_t width = 1u << ((lli[8] >> 11) & 7);    /* DST_TR_WIDTH */
    size_t bytes = MIN((size_t)items * width, s->packed_len);

    dma_memory_write(&address_space_memory, dar, s->packed, bytes,
                     MEMTXATTRS_UNSPECIFIED);
    /* write back: valid cleared, status = transferred items */
    lli[9] = ctl_hi & ~CTL1_LLI_VALID;
    lli[12] = items;
    dma_memory_write(&address_space_memory, lli_addr + 9 * 4, &lli[9], 4,
                     MEMTXATTRS_UNSPECIFIED);
    dma_memory_write(&address_space_memory, lli_addr + 12 * 4, &lli[12], 4,
                     MEMTXATTRS_UNSPECIFIED);
    *ch_reg(s, ch, CH_STATUS0) = items;

    if (ctl_hi & CTL1_IOC_BLKTFR) {
        ch_raise(s, ch, CH_EV_BLOCK_TFR_DONE);
    }
    if ((ctl_hi & CTL1_LLI_LAST) || !(lli[6] & ~0x3fu)) {
        ch_raise(s, ch, CH_EV_DMA_TFR_DONE);
        s->chen &= ~(1u << ch);
    } else {
        *ch_reg(s, ch, CH_LLP0) = lli[6] & ~0x3fu;
    }
    return true;
}

static void cam_frame_tick(void *opaque)
{
    Esp32P4CameraState *s = opaque;

    for (int ch = 0; ch < DW_CHANNELS; ch++) {
        if (!(s->chen & (1u << ch))) {
            continue;
        }
        /* Frame size from the CSI bridge: FRAME_CFG vadr = lines,
         * hadr = 64-bit words per line (12 bpp output). */
        uint32_t cfg = s->brg[0x14 / 4];
        uint32_t h = cfg & 0xfff, w = ((cfg >> 12) & 0xfff) * 8 * 2 / 3;
        /* 4:2:0 works on 2x2 pixel blocks; at most a 4K frame */
        w &= ~1u;
        h &= ~1u;
        if (w < 16 || h < 16 || w > 3840 || h > 2160) {
            continue;
        }
        cam_prepare(s, w, h);
        if (cam_dma_frame(s, ch)) {
            s->frames++;
        } else {
            s->starved++;
        }
    }
    if (s->chen) {
        s->isp_int_raw |= ISP_IDI_FRAME_INT;
    }
    cam_update_irq(s);
    timer_mod(s->frame_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              s->frame_ms);
}

/* ---------- MMIO ---------- */

static uint64_t cam_dma_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4CameraState *s = opaque;

    switch (addr) {
    case DMAC_CHEN0:
        return s->chen;
    case DMAC_CHEN1:
    case DMAC_RESET0:
        return 0;       /* abort / reset complete at once */
    default:
        return addr < sizeof(s->dma) ? s->dma[addr / 4] : 0;
    }
}

static void cam_dma_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    Esp32P4CameraState *s = opaque;

    if (addr == DMAC_CHEN0) {
        /* bits [n] enable, [8 + n] write enable */
        for (int ch = 0; ch < DW_CHANNELS; ch++) {
            if (val & (0x100u << ch)) {
                if (val & (1u << ch)) {
                    s->chen |= 1u << ch;
                } else {
                    s->chen &= ~(1u << ch);
                }
            }
        }
        return;
    }
    if (addr == DMAC_CHEN1 || addr == DMAC_RESET0) {
        if (addr == DMAC_CHEN1) {   /* abort */
            for (int ch = 0; ch < DW_CHANNELS; ch++) {
                if ((val & (0x101u << ch)) == (0x101u << ch)) {
                    s->chen &= ~(1u << ch);
                }
            }
        }
        return;
    }
    if (addr >= CH_BASE(0) && addr < CH_BASE(DW_CHANNELS)) {
        uint32_t off = (addr - CH_BASE(0)) & 0xff;
        int ch = (addr - CH_BASE(0)) / 0x100;
        if (off == CH_INTCLEAR0) {
            *ch_reg(s, ch, CH_INTSTATUS0) &= ~val;
            cam_update_irq(s);
            return;
        }
        if (off == CH_INTSTATUS0) {
            return;
        }
        s->dma[addr / 4] = val;
        if (off == CH_INTSTATUS_ENA0 || off == CH_INTSIGNAL_ENA0) {
            cam_update_irq(s);
        }
        return;
    }
    if (addr < sizeof(s->dma)) {
        s->dma[addr / 4] = val;
    }
}

static uint64_t cam_isp_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4CameraState *s = opaque;

    switch (addr) {
    case ISP_INT_RAW:
        return s->isp_int_raw;
    case ISP_INT_ST:
        return s->isp_int_raw & s->isp[ISP_INT_ENA / 4];
    default:
        return addr < sizeof(s->isp) ? s->isp[addr / 4] : 0;
    }
}

static void cam_isp_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    Esp32P4CameraState *s = opaque;

    switch (addr) {
    case ISP_INT_CLR:
        s->isp_int_raw &= ~val;
        cam_update_irq(s);
        break;
    case ISP_INT_RAW:
    case ISP_INT_ST:
        break;
    default:
        if (addr < sizeof(s->isp)) {
            s->isp[addr / 4] = val;
        }
        if (addr == ISP_INT_ENA) {
            cam_update_irq(s);
        }
    }
}

static uint64_t cam_host_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4CameraState *s = opaque;

    if (addr == CSI_HOST_PHY_STOPSTATE) {
        return (1u << 16) | 3;      /* clock and data lanes 0/1 in stop state */
    }
    return addr < sizeof(s->host) ? s->host[addr / 4] : 0;
}

static void cam_host_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Esp32P4CameraState *s = opaque;
    if (addr < sizeof(s->host)) {
        s->host[addr / 4] = val;
    }
}

static uint64_t cam_brg_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4CameraState *s = opaque;
    return addr < sizeof(s->brg) ? s->brg[addr / 4] : 0;
}

static void cam_brg_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    Esp32P4CameraState *s = opaque;
    if (addr < sizeof(s->brg)) {
        s->brg[addr / 4] = val;
    }
}

#define CAM_OPS(name) \
    static const MemoryRegionOps name##_ops = { \
        .read = name##_read, .write = name##_write, \
        .endianness = DEVICE_LITTLE_ENDIAN, \
        .valid = { .min_access_size = 4, .max_access_size = 4 }, \
    }
CAM_OPS(cam_dma);
CAM_OPS(cam_isp);
CAM_OPS(cam_host);
CAM_OPS(cam_brg);

static void cam_reset(DeviceState *dev)
{
    Esp32P4CameraState *s = ESP32P4_CAMERA(dev);

    memset(s->dma, 0, sizeof(s->dma));
    memset(s->isp, 0, sizeof(s->isp));
    memset(s->host, 0, sizeof(s->host));
    memset(s->brg, 0, sizeof(s->brg));
    s->chen = 0;
    s->isp_int_raw = 0;
    timer_mod(s->frame_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              s->frame_ms);
}

static void cam_realize(DeviceState *dev, Error **errp)
{
    Esp32P4CameraState *s = ESP32P4_CAMERA(dev);

    if (s->image_path && !cam_load_ppm(s)) {
        error_setg(errp, "esp32p4.camera: cannot use image %s", s->image_path);
        return;
    }
    if (!s->frame_ms) {
        s->frame_ms = 33;
    }
}

static void cam_init(Object *obj)
{
    Esp32P4CameraState *s = ESP32P4_CAMERA(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->dma_mr, obj, &cam_dma_ops, s,
                          "esp32p4.dw_gdma", 0x1000);
    memory_region_init_io(&s->isp_mr, obj, &cam_isp_ops, s,
                          "esp32p4.isp", 0x1000);
    memory_region_init_io(&s->host_mr, obj, &cam_host_ops, s,
                          "esp32p4.csi_host", 0x800);
    memory_region_init_io(&s->brg_mr, obj, &cam_brg_ops, s,
                          "esp32p4.csi_bridge", 0x800);
    sysbus_init_mmio(sbd, &s->dma_mr);
    sysbus_init_mmio(sbd, &s->isp_mr);
    sysbus_init_mmio(sbd, &s->host_mr);
    sysbus_init_mmio(sbd, &s->brg_mr);
    sysbus_init_irq(sbd, &s->dma_irq);
    sysbus_init_irq(sbd, &s->isp_irq);
    s->frame_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, cam_frame_tick, s);
}

static const Property cam_properties[] = {
    DEFINE_PROP_STRING("image", Esp32P4CameraState, image_path),
    DEFINE_PROP_UINT32("frame-ms", Esp32P4CameraState, frame_ms, 33),
};

static void cam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = cam_realize;
    device_class_set_legacy_reset(dc, cam_reset);
    device_class_set_props(dc, cam_properties);
}

static const TypeInfo cam_info = {
    .name = TYPE_ESP32P4_CAMERA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32P4CameraState),
    .instance_init = cam_init,
    .class_init = cam_class_init,
};

static void cam_register_types(void)
{
    type_register_static(&cam_info);
}

type_init(cam_register_types)
