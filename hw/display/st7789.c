/*
 * Sitronix ST7789 display controller (240x240 panel) with the board's
 * push buttons beside it, as on the JetKVM Mini front.
 *
 * The SPI master hands each transaction to st7789_transfer() with the level
 * of the D/C line: low for a command byte, high for its parameters or
 * pixel data. Supported: SWRESET, SLPIN/SLPOUT, DISPOFF/DISPON, CASET,
 * RASET, MADCTL (MV/MX/MY address mapping into the 240x320 GRAM), COLMOD
 * (RGB565 and RGB666), RAMWR/RAMWRC. The panel shows GRAM rows 0..239.
 * The colour inversion setting is ignored: drivers enable it for IPS
 * panels, whose pixel data is the intended colour.
 *
 * Front panel I/O: if a chardev is given, the model sends the picture
 * as it changes (at most 10 times a second) and on connection:
 *     'F' width(u16 LE) height(u16 LE) then width*height RGB888 bytes
 * A frame the backend cannot take at once (a full buffer) is finished on
 * the next ticks before a new one starts: the client never sees a torn
 * frame.
 * and accepts button commands, one per line:
 *     "press <n>", "release <n>"      (n: index of the button)
 * Buttons are named GPIO outputs "button"[n], high when released (the
 * board's pull-ups), low while pressed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/display/st7789.h"
#include "chardev/char-fe.h"

#define GRAM_W      240
#define GRAM_H      320
#define PANEL_W     240
#define PANEL_H     240
#define MAX_BUTTONS 4
#define FRAME_BYTES (5 + PANEL_W * PANEL_H * 3)

struct St7789State {
    DeviceState parent_obj;

    CharFrontend chr;
    QEMUTimer *timer;
    qemu_irq button[MAX_BUTTONS];
    uint32_t nbuttons;

    uint8_t gram[GRAM_H][GRAM_W][3];
    uint8_t cmd;
    uint8_t params[8];
    int nparams;
    uint8_t madctl, colmod;
    uint16_t xs, xe, ys, ye, x, y;
    bool writing;
    uint8_t pixel[3];
    int pixel_bytes;
    bool sleeping, display_on;
    bool dirty;
    uint32_t frames_sent;
    uint8_t tx[FRAME_BYTES];        /* the frame being sent */
    uint32_t tx_off;                /* how much of it went out */
    char line[64];
    int line_len;
};

/* ---------------- controller ---------------- */

static void st7789_reset_state(St7789State *s)
{
    memset(s->gram, 0, sizeof(s->gram));
    s->cmd = 0;
    s->nparams = 0;
    s->madctl = 0;
    s->colmod = 0x66;
    s->xs = 0; s->xe = GRAM_W - 1;
    s->ys = 0; s->ye = GRAM_H - 1;
    s->writing = false;
    s->pixel_bytes = 0;
    s->sleeping = true;
    s->display_on = false;
    s->dirty = true;
}

static void st7789_put_pixel(St7789State *s, uint8_t r, uint8_t g, uint8_t b)
{
    /* logical (x, y) in the window -> GRAM (column, row) through MADCTL */
    bool my = s->madctl & 0x80, mx = s->madctl & 0x40, mv = s->madctl & 0x20;
    int col = mv ? s->y : s->x;
    int row = mv ? s->x : s->y;
    if (mx) {
        col = GRAM_W - 1 - col;
    }
    if (my) {
        row = GRAM_H - 1 - row;
    }
    if (col >= 0 && col < GRAM_W && row >= 0 && row < GRAM_H) {
        s->gram[row][col][0] = r;
        s->gram[row][col][1] = g;
        s->gram[row][col][2] = b;
        s->dirty = true;
    }
    if (++s->x > s->xe) {
        s->x = s->xs;
        if (++s->y > s->ye) {
            s->y = s->ys;
        }
    }
}

static void st7789_pixel_byte(St7789State *s, uint8_t v)
{
    bool rgb565 = (s->colmod & 7) == 5;

    s->pixel[s->pixel_bytes++] = v;
    if (rgb565 && s->pixel_bytes == 2) {
        uint16_t p = s->pixel[0] << 8 | s->pixel[1];
        uint8_t r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;
        st7789_put_pixel(s, r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2);
        s->pixel_bytes = 0;
    } else if (!rgb565 && s->pixel_bytes == 3) {
        st7789_put_pixel(s, s->pixel[0] & 0xfc, s->pixel[1] & 0xfc,
                         s->pixel[2] & 0xfc);
        s->pixel_bytes = 0;
    }
}

static void st7789_command(St7789State *s, uint8_t cmd)
{
    s->cmd = cmd;
    s->nparams = 0;
    s->writing = false;
    switch (cmd) {
    case 0x01:                                  /* SWRESET */
        st7789_reset_state(s);
        break;
    case 0x10: s->sleeping = true; s->dirty = true; break;      /* SLPIN */
    case 0x11: s->sleeping = false; s->dirty = true; break;     /* SLPOUT */
    case 0x28: s->display_on = false; s->dirty = true; break;   /* DISPOFF */
    case 0x29: s->display_on = true; s->dirty = true; break;    /* DISPON */
    case 0x2c:                                  /* RAMWR */
        s->x = s->xs;
        s->y = s->ys;
        s->pixel_bytes = 0;
        s->writing = true;
        break;
    case 0x3c:                                  /* RAMWRC */
        s->pixel_bytes = 0;
        s->writing = true;
        break;
    }
}

static void st7789_param(St7789State *s, uint8_t v)
{
    if (s->nparams < (int)sizeof(s->params)) {
        s->params[s->nparams] = v;
    }
    if (s->nparams <= (int)sizeof(s->params)) {
        s->nparams++;               /* saturates: long pixel runs as params */
    }
    const uint8_t *p = s->params;
    switch (s->cmd) {
    case 0x2a:                                  /* CASET */
        if (s->nparams == 4) {
            s->xs = p[0] << 8 | p[1];
            s->xe = p[2] << 8 | p[3];
        }
        break;
    case 0x2b:                                  /* RASET */
        if (s->nparams == 4) {
            s->ys = p[0] << 8 | p[1];
            s->ye = p[2] << 8 | p[3];
        }
        break;
    case 0x36:                                  /* MADCTL */
        s->madctl = v;
        break;
    case 0x3a:                                  /* COLMOD */
        s->colmod = v;
        break;
    }
}

void st7789_transfer(St7789State *s, bool dc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (!dc) {
            st7789_command(s, data[i]);
        } else if (s->writing) {
            st7789_pixel_byte(s, data[i]);
        } else {
            st7789_param(s, data[i]);
        }
    }
}

/* ---------------- front panel I/O ---------------- */

/* Send what is left of the frame in tx; true when it all went out */
static bool st7789_flush(St7789State *s)
{
    while (s->tx_off < FRAME_BYTES) {
        int n = qemu_chr_fe_write(&s->chr, s->tx + s->tx_off,
                                  FRAME_BYTES - s->tx_off);
        if (n <= 0) {
            return false;
        }
        s->tx_off += n;
    }
    return true;
}

static void st7789_send_frame(St7789State *s)
{
    uint8_t *msg = s->tx;
    bool lit = s->display_on && !s->sleeping;

    msg[0] = 'F';
    msg[1] = PANEL_W & 0xff; msg[2] = PANEL_W >> 8;
    msg[3] = PANEL_H & 0xff; msg[4] = PANEL_H >> 8;
    for (int row = 0; row < PANEL_H; row++) {
        uint8_t *dst = msg + 5 + row * PANEL_W * 3;
        if (lit) {
            memcpy(dst, s->gram[row], PANEL_W * 3);
        } else {
            memset(dst, 0, PANEL_W * 3);
        }
    }
    s->tx_off = 0;
    s->frames_sent++;
    st7789_flush(s);
}

static void st7789_tick(void *opaque)
{
    St7789State *s = opaque;

    if (qemu_chr_fe_backend_open(&s->chr) && st7789_flush(s) && s->dirty) {
        s->dirty = false;
        st7789_send_frame(s);
    }
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 100);
}

static void st7789_line(St7789State *s, const char *line)
{
    unsigned n;
    if (sscanf(line, "press %u", &n) == 1 && n < s->nbuttons) {
        qemu_set_irq(s->button[n], 0);
    } else if (sscanf(line, "release %u", &n) == 1 && n < s->nbuttons) {
        qemu_set_irq(s->button[n], 1);
    } else if (line[0]) {
        qemu_log_mask(LOG_GUEST_ERROR, "st7789: unknown command '%s'\n", line);
    }
}

static int st7789_can_receive(void *opaque)
{
    return 64;
}

static void st7789_receive(void *opaque, const uint8_t *buf, int size)
{
    St7789State *s = opaque;

    for (int i = 0; i < size; i++) {
        if (buf[i] == '\n' || buf[i] == '\r') {
            s->line[s->line_len] = 0;
            st7789_line(s, s->line);
            s->line_len = 0;
        } else if (s->line_len < (int)sizeof(s->line) - 1) {
            s->line[s->line_len++] = buf[i];
        }
    }
}

static void st7789_event(void *opaque, QEMUChrEvent event)
{
    St7789State *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        s->dirty = true;                /* a new client gets the picture */
        s->tx_off = FRAME_BYTES;        /* not the end of an older frame */
        s->line_len = 0;
    }
}

/* ---------------- device ---------------- */

static void st7789_reset(DeviceState *dev)
{
    St7789State *s = ST7789(dev);

    st7789_reset_state(s);
    for (uint32_t i = 0; i < s->nbuttons; i++) {
        qemu_set_irq(s->button[i], 1);  /* released: pulled up */
    }
}

static void st7789_realize(DeviceState *dev, Error **errp)
{
    St7789State *s = ST7789(dev);

    if (s->nbuttons > MAX_BUTTONS) {
        error_setg(errp, "st7789: at most %d buttons", MAX_BUTTONS);
        return;
    }
    qdev_init_gpio_out_named(dev, s->button, "button", s->nbuttons);
    s->tx_off = FRAME_BYTES;            /* nothing to send yet */
    qemu_chr_fe_set_handlers(&s->chr, st7789_can_receive, st7789_receive,
                             st7789_event, NULL, s, NULL, true);
    s->timer = timer_new_ms(QEMU_CLOCK_REALTIME, st7789_tick, s);
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 100);
}

static const Property st7789_properties[] = {
    DEFINE_PROP_CHR("chardev", St7789State, chr),
    DEFINE_PROP_UINT32("buttons", St7789State, nbuttons, 0),
};

static void st7789_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = st7789_realize;
    device_class_set_legacy_reset(dc, st7789_reset);
    device_class_set_props(dc, st7789_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo st7789_info = {
    .name = TYPE_ST7789,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(St7789State),
    .class_init = st7789_class_init,
};

static void st7789_register_types(void)
{
    type_register_static(&st7789_info);
}

type_init(st7789_register_types)
