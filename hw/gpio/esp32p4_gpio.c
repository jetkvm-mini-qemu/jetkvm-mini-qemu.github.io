/*
 * ESP32-P4 GPIO
 *
 * All 57 pads in two 32-bit banks: output/enable (with W1TS/W1TC), input,
 * per-pin configuration (PINn) with edge and level interrupts to the CPU,
 * and interrupt status. The IO_MUX region and the strapping register come
 * from the parent model.
 *
 * Board models connect to the pads through named GPIO lines:
 *  - "pin-in"[n]: drives the pad level from outside (e.g. a push button);
 *    a pad nobody drives reads its pull-up state, as before,
 *  - "pin-out"[n]: follows the output value of the pad (e.g. a display's
 *    data/command line).
 *
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co. Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/gpio/esp32p4_gpio.h"

#define R_OUT           0x04
#define R_OUT_W1TS      0x08
#define R_OUT_W1TC      0x0c
#define R_OUT1          0x10
#define R_OUT1_W1TS     0x14
#define R_OUT1_W1TC     0x18
#define R_ENABLE        0x20
#define R_ENABLE_W1TS   0x24
#define R_ENABLE_W1TC   0x28
#define R_ENABLE1       0x2c
#define R_ENABLE1_W1TS  0x30
#define R_ENABLE1_W1TC  0x34
#define R_STRAP         0x38
#define R_IN            0x3c
#define R_IN1           0x40
#define R_STATUS        0x44
#define R_STATUS_W1TS   0x48
#define R_STATUS_W1TC   0x4c
#define R_STATUS1       0x50
#define R_STATUS1_W1TS  0x54
#define R_STATUS1_W1TC  0x58
#define R_INTR_0        0x5c    /* core 0 interrupt, pins 0..31 */
#define R_INTR1_0       0x60    /* core 0 interrupt, pins 32.. */
#define R_INTR_1        0x64    /* core 1 */
#define R_INTR1_1       0x68
#define R_PIN(n)        (0x74 + 4 * (n))

#define PIN_INT_TYPE(v) (((v) >> 7) & 7)
#define PIN_INT_ENA(v)  (((v) >> 13) & 0x1f)
#define INT_ENA_CORE0   (1u << 0)
#define INT_ENA_CORE1   (1u << 2)

enum { INT_NONE, INT_RISING, INT_FALLING, INT_ANY, INT_LOW, INT_HIGH };

static bool p4_bit(const uint32_t *v, int n)
{
    return (v[n / 32] >> (n % 32)) & 1;
}

static void p4_setbit(uint32_t *v, int n, bool on)
{
    if (on) {
        v[n / 32] |= 1u << (n % 32);
    } else {
        v[n / 32] &= ~(1u << (n % 32));
    }
}

/* GPIO matrix: FUNCn_OUT_SEL_CFG, the signal a pad outputs */
#define R_FUNC_OUT_SEL(n)   (0x558 + 4 * (n))
#define OUT_SEL_GPIO        0x100       /* the GPIO_OUT register bit */

/* Pad level: driven by the output, by a board model, or the pull-up */
static bool p4_level(ESP32P4GPIOState *s, int n)
{
    Esp32GpioState *b = ESP32_GPIO(s);
    uint32_t sel = s->regs[R_FUNC_OUT_SEL(n) / 4] & 0x1ff;

    /* A pad given to a peripheral's bidirectional line (e.g. SDIO DAT1,
     * which the card pulls low to interrupt) reads what the board drives. */
    if (p4_bit(s->ext_driven, n) && sel != OUT_SEL_GPIO) {
        return p4_bit(s->ext_level, n);
    }
    if (p4_bit(s->enable, n)) {
        return p4_bit(s->out, n);
    }
    if (p4_bit(s->ext_driven, n)) {
        return p4_bit(s->ext_level, n);
    }
    return n < 32 && ((b->gpio_pullup >> n) & 1);
}

static uint32_t p4_intr(ESP32P4GPIOState *s, int bank, uint32_t ena_bit)
{
    uint32_t v = 0;
    for (int i = 0; i < 32 && bank * 32 + i < ESP32P4_GPIO_PINS; i++) {
        if (PIN_INT_ENA(s->pin[bank * 32 + i]) & ena_bit) {
            v |= 1u << i;
        }
    }
    return s->status[bank] & v;
}

/*
 * The interrupt line goes to the interrupt matrix of both cores, and a pin
 * interrupts the core(s) its INT_ENA bits name: raise the line for either
 * core (ESP-IDF enables the core that installed the GPIO ISR service).
 */
static void p4_update_irq(ESP32P4GPIOState *s)
{
    const uint32_t ena = INT_ENA_CORE0 | INT_ENA_CORE1;
    bool level = p4_intr(s, 0, ena) || p4_intr(s, 1, ena);
    qemu_set_irq(ESP32_GPIO(s)->irq, level);
}

/* Re-evaluate pad levels: interrupts on edges and levels, output lines */
static void p4_evaluate(ESP32P4GPIOState *s)
{
    for (int n = 0; n < ESP32P4_GPIO_PINS; n++) {
        bool lvl = p4_level(s, n), old = p4_bit(s->last_level, n);
        int type = PIN_INT_TYPE(s->pin[n]);
        bool hit = false;

        switch (type) {
        case INT_RISING:  hit = lvl && !old; break;
        case INT_FALLING: hit = !lvl && old; break;
        case INT_ANY:     hit = lvl != old; break;
        case INT_LOW:     hit = !lvl; break;
        case INT_HIGH:    hit = lvl; break;
        }
        if (hit) {
            p4_setbit(s->status, n, true);
        }
        p4_setbit(s->last_level, n, lvl);

        bool out = p4_bit(s->out, n);
        if (out != p4_bit(s->last_out, n)) {
            p4_setbit(s->last_out, n, out);
            qemu_set_irq(s->pin_out[n], out);
        }
    }
    p4_update_irq(s);
}

static void p4_set_input(void *opaque, int n, int level)
{
    ESP32P4GPIOState *s = opaque;

    p4_setbit(s->ext_driven, n, true);
    p4_setbit(s->ext_level, n, level);
    p4_evaluate(s);
}

static uint32_t p4_in(ESP32P4GPIOState *s, int bank)
{
    uint32_t v = 0;
    for (int i = 0; i < 32 && bank * 32 + i < ESP32P4_GPIO_PINS; i++) {
        if (p4_level(s, bank * 32 + i)) {
            v |= 1u << i;
        }
    }
    return v;
}

static uint64_t p4_gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    ESP32P4GPIOState *s = opaque;

    switch (addr) {
    case R_OUT:     return s->out[0];
    case R_OUT1:    return s->out[1];
    case R_ENABLE:  return s->enable[0];
    case R_ENABLE1: return s->enable[1];
    case R_STRAP:   return ESP32_GPIO(s)->strap_mode;
    case R_IN:      return p4_in(s, 0);
    case R_IN1:     return p4_in(s, 1);
    case R_STATUS:  return s->status[0];
    case R_STATUS1: return s->status[1];
    case R_INTR_0:  return p4_intr(s, 0, INT_ENA_CORE0);
    case R_INTR1_0: return p4_intr(s, 1, INT_ENA_CORE0);
    case R_INTR_1:  return p4_intr(s, 0, INT_ENA_CORE1);
    case R_INTR1_1: return p4_intr(s, 1, INT_ENA_CORE1);
    }
    if (addr >= R_PIN(0) && addr < R_PIN(ESP32P4_GPIO_PINS)) {
        return s->pin[(addr - R_PIN(0)) / 4];
    }
    return addr < sizeof(s->regs) ? s->regs[addr / 4] : 0;
}

static void p4_gpio_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    ESP32P4GPIOState *s = opaque;
    uint32_t v = val;

    switch (addr) {
    case R_OUT:          s->out[0] = v; break;
    case R_OUT_W1TS:     s->out[0] |= v; break;
    case R_OUT_W1TC:     s->out[0] &= ~v; break;
    case R_OUT1:         s->out[1] = v; break;
    case R_OUT1_W1TS:    s->out[1] |= v; break;
    case R_OUT1_W1TC:    s->out[1] &= ~v; break;
    case R_ENABLE:       s->enable[0] = v; break;
    case R_ENABLE_W1TS:  s->enable[0] |= v; break;
    case R_ENABLE_W1TC:  s->enable[0] &= ~v; break;
    case R_ENABLE1:      s->enable[1] = v; break;
    case R_ENABLE1_W1TS: s->enable[1] |= v; break;
    case R_ENABLE1_W1TC: s->enable[1] &= ~v; break;
    case R_STATUS:       s->status[0] = v; break;
    case R_STATUS_W1TS:  s->status[0] |= v; break;
    case R_STATUS_W1TC:  s->status[0] &= ~v; break;
    case R_STATUS1:      s->status[1] = v; break;
    case R_STATUS1_W1TS: s->status[1] |= v; break;
    case R_STATUS1_W1TC: s->status[1] &= ~v; break;
    case R_IN: case R_IN1: case R_INTR_0: case R_INTR1_0:
    case R_INTR_1: case R_INTR1_1: case R_STRAP:
        return;
    default:
        if (addr >= R_PIN(0) && addr < R_PIN(ESP32P4_GPIO_PINS)) {
            int n = (addr - R_PIN(0)) / 4;
            s->pin[n] = v;
            /* a newly configured edge interrupt starts from the pad level */
            p4_setbit(s->last_level, n, p4_level(s, n));
        } else if (addr < sizeof(s->regs)) {
            s->regs[addr / 4] = v;
        }
        break;
    }
    /* keep the parent's 32-bit view for anything that still reads it */
    ESP32_GPIO(s)->gpio_out = s->out[0];
    ESP32_GPIO(s)->gpio_enable = s->enable[0];
    p4_evaluate(s);
}

static const MemoryRegionOps p4_gpio_ops = {
    .read = p4_gpio_read,
    .write = p4_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void esp32p4_gpio_reset_hold(Object *obj, ResetType type)
{
    ESP32P4GPIOState *s = ESP32P4_GPIO(obj);

    memset(s->out, 0, sizeof(s->out));
    memset(s->enable, 0, sizeof(s->enable));
    memset(s->status, 0, sizeof(s->status));
    memset(s->pin, 0, sizeof(s->pin));
    memset(s->regs, 0, sizeof(s->regs));
    for (int n = 0; n < ESP32P4_GPIO_PINS; n++) {
        s->regs[R_FUNC_OUT_SEL(n) / 4] = OUT_SEL_GPIO;  /* reset value */
    }
    /* externally driven levels and the last output values persist */
    for (int n = 0; n < ESP32P4_GPIO_PINS; n++) {
        p4_setbit(s->last_level, n, p4_level(s, n));
    }
}

static void esp32p4_gpio_init(Object *obj)
{
    ESP32P4GPIOState *s = ESP32P4_GPIO(obj);
    Esp32GpioState *b = ESP32_GPIO(obj);

    object_property_set_int(obj, "strap_mode", ESP32P4_STRAP_MODE_FLASH_BOOT, &error_fatal);
    b->strap_offset = 0x38;
    b->num_gpios = 32;

    /* MMIO region 2: the P4 GPIO matrix registers (region 0 is the
     * parent's 32-pin subset, region 1 the IO_MUX) */
    memory_region_init_io(&s->iomem, obj, &p4_gpio_ops, s, TYPE_ESP32P4_GPIO,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_in_named(DEVICE(obj), p4_set_input, "pin-in",
                            ESP32P4_GPIO_PINS);
    qdev_init_gpio_out_named(DEVICE(obj), s->pin_out, "pin-out",
                             ESP32P4_GPIO_PINS);
}

static void esp32p4_gpio_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    rc->phases.hold = esp32p4_gpio_reset_hold;
}

static const TypeInfo esp32p4_gpio_info = {
    .name = TYPE_ESP32P4_GPIO,
    .parent = TYPE_ESP32C3_GPIO,
    .instance_size = sizeof(ESP32P4GPIOState),
    .instance_init = esp32p4_gpio_init,
    .class_init = esp32p4_gpio_class_init,
    .class_size = sizeof(ESP32P4GPIOClass),
};

static void esp32p4_gpio_register_types(void)
{
    type_register_static(&esp32p4_gpio_info);
}

type_init(esp32p4_gpio_register_types)
