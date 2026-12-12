/*
 * Toshiba TC358743 HDMI-to-MIPI-CSI2 bridge, I2C control interface only.
 *
 * Presents a locked HDMI source of a fixed mode (properties width, height,
 * fps). Register access follows the chip: a 16-bit big-endian register
 * address, then data bytes with auto-increment. Registers keep what the
 * driver writes, except the status/timing detector registers, which report
 * the emulated source. The video itself is produced by the CSI model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"

#define TYPE_TC358743 "tc358743"
OBJECT_DECLARE_SIMPLE_TYPE(TC358743State, TC358743)

#define TC_CHIPID           0x0000
#define TC_SYS_STATUS       0x8520
#define TC_VI_STATUS1       0x8522
#define TC_DE_WIDTH_H_LO    0x8582
#define TC_DE_WIDTH_H_HI    0x8583
#define TC_DE_WIDTH_V_LO    0x8588
#define TC_DE_WIDTH_V_HI    0x8589
#define TC_H_SIZE_LO        0x858a
#define TC_H_SIZE_HI        0x858b
#define TC_V_SIZE_LO        0x858c
#define TC_V_SIZE_HI        0x858d
#define TC_FV_CNT_LO        0x85a1
#define TC_FV_CNT_HI        0x85a2

/* SYNC | HDMI | PHY_SCDT | PHY_PLL | TMDS | DDC5V */
#define TC_SYS_STATUS_LOCKED 0x9f

struct TC358743State {
    I2CSlave parent_obj;

    uint8_t regs[0x10000];
    uint16_t addr;
    uint8_t addr_bytes;

    uint32_t width;
    uint32_t height;
    uint32_t fps;
    bool connected;
};

static uint16_t tc_htotal(TC358743State *s)
{
    /* CEA-like blanking: enough for the driver's frame >= active check */
    return s->width + (s->width >= 1920 ? 280 : 370);
}

static uint16_t tc_vtotal(TC358743State *s)
{
    return s->height + (s->height >= 1080 ? 45 : 30);
}

static uint8_t tc_read(TC358743State *s, uint16_t reg)
{
    uint16_t fv = s->fps ? (10000 + s->fps / 2) / s->fps : 0; /* 0.1 ms */
    uint16_t vsize = tc_vtotal(s) * 2;                         /* half lines */

    if (!s->connected && reg >= 0x8500 && reg < 0x8600) {
        return reg == TC_SYS_STATUS ? 0 : s->regs[reg];
    }
    switch (reg) {
    case TC_CHIPID:
    case TC_CHIPID + 1:
        return 0x00;                    /* chip id 0x00, revision 0x00 */
    case TC_SYS_STATUS:
        return TC_SYS_STATUS_LOCKED;
    case TC_VI_STATUS1:
        return 0x00;                    /* progressive, 8 bit */
    case TC_DE_WIDTH_H_LO:
        return s->width & 0xff;
    case TC_DE_WIDTH_H_HI:
        return (s->width >> 8) & 0x1f;
    case TC_DE_WIDTH_V_LO:
        return s->height & 0xff;
    case TC_DE_WIDTH_V_HI:
        return (s->height >> 8) & 0x1f;
    case TC_H_SIZE_LO:
        return tc_htotal(s) & 0xff;
    case TC_H_SIZE_HI:
        return (tc_htotal(s) >> 8) & 0x1f;
    case TC_V_SIZE_LO:
        return vsize & 0xff;
    case TC_V_SIZE_HI:
        return (vsize >> 8) & 0x3f;
    case TC_FV_CNT_LO:
        return fv & 0xff;
    case TC_FV_CNT_HI:
        return (fv >> 8) & 0x03;
    default:
        return s->regs[reg];
    }
}

static int tc_event(I2CSlave *i2c, enum i2c_event event)
{
    TC358743State *s = TC358743(i2c);

    if (event == I2C_START_SEND) {
        s->addr_bytes = 0;
    }
    return 0;
}

static int tc_send(I2CSlave *i2c, uint8_t data)
{
    TC358743State *s = TC358743(i2c);

    if (s->addr_bytes < 2) {
        s->addr = (s->addr << 8) | data;
        s->addr_bytes++;
        return 0;
    }
    s->regs[s->addr++] = data;
    return 0;
}

static uint8_t tc_recv(I2CSlave *i2c)
{
    TC358743State *s = TC358743(i2c);

    return tc_read(s, s->addr++);
}

static void tc_reset(DeviceState *dev)
{
    TC358743State *s = TC358743(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->addr = 0;
    s->addr_bytes = 0;
}

static const Property tc_properties[] = {
    DEFINE_PROP_UINT32("width", TC358743State, width, 1280),
    DEFINE_PROP_UINT32("height", TC358743State, height, 720),
    DEFINE_PROP_UINT32("fps", TC358743State, fps, 60),
    DEFINE_PROP_BOOL("connected", TC358743State, connected, true),
};

static void tc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = tc_event;
    k->send = tc_send;
    k->recv = tc_recv;
    device_class_set_legacy_reset(dc, tc_reset);
    device_class_set_props(dc, tc_properties);
}

static const TypeInfo tc_info = {
    .name = TYPE_TC358743,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(TC358743State),
    .class_init = tc_class_init,
};

static void tc_register_types(void)
{
    type_register_static(&tc_info);
}

type_init(tc_register_types)
