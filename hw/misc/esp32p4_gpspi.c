/*
 * ESP32-P4 general-purpose SPI (GPSPI2/GPSPI3) completion stub
 *
 * No data leaves the device: a transaction started with CMD.USR completes
 * at once. CMD.USR and CMD.UPDATE self-clear, DMA_INT_RAW.TRANS_DONE is
 * set, and the interrupt is raised while DMA_INT_ENA allows it. That is
 * enough for the IDF SPI master driver's polled and interrupt-driven
 * transactions (e.g. an esp_lcd panel on a board without a display).
 *
 * Offsets from IDF soc/esp32p4/register/hw_ver3/soc/spi_reg.h.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"

#define TYPE_ESP32P4_GPSPI "esp32p4.gpspi"
OBJECT_DECLARE_SIMPLE_TYPE(ESP32P4GpspiState, ESP32P4_GPSPI)

#define GPSPI_IO_SIZE           0x1000
#define A_GPSPI_CMD             0x000
#define A_GPSPI_DMA_INT_ENA     0x034
#define A_GPSPI_DMA_INT_CLR     0x038
#define A_GPSPI_DMA_INT_RAW     0x03C
#define A_GPSPI_DMA_INT_ST      0x040
#define A_GPSPI_DMA_INT_SET     0x044

#define GPSPI_CMD_UPDATE        (1u << 23)
#define GPSPI_CMD_USR           (1u << 24)
#define GPSPI_TRANS_DONE        (1u << 12)

struct ESP32P4GpspiState {
    SysBusDevice parent;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[GPSPI_IO_SIZE / 4];
};

static void gpspi_update_irq(ESP32P4GpspiState *s)
{
    uint32_t st = s->regs[A_GPSPI_DMA_INT_RAW / 4] &
                  s->regs[A_GPSPI_DMA_INT_ENA / 4];
    qemu_set_irq(s->irq, st != 0);
}

static uint64_t gpspi_read(void *opaque, hwaddr addr, unsigned int size)
{
    ESP32P4GpspiState *s = ESP32P4_GPSPI(opaque);

    if (addr == A_GPSPI_DMA_INT_ST) {
        return s->regs[A_GPSPI_DMA_INT_RAW / 4] &
               s->regs[A_GPSPI_DMA_INT_ENA / 4];
    }
    return s->regs[addr / 4];
}

static void gpspi_write(void *opaque, hwaddr addr, uint64_t value,
                        unsigned int size)
{
    ESP32P4GpspiState *s = ESP32P4_GPSPI(opaque);
    uint32_t v = (uint32_t)value;

    switch (addr) {
    case A_GPSPI_CMD:
        if (v & GPSPI_CMD_USR) {
            s->regs[A_GPSPI_DMA_INT_RAW / 4] |= GPSPI_TRANS_DONE;
        }
        s->regs[A_GPSPI_CMD / 4] = v & ~(GPSPI_CMD_USR | GPSPI_CMD_UPDATE);
        break;
    case A_GPSPI_DMA_INT_CLR:
        s->regs[A_GPSPI_DMA_INT_RAW / 4] &= ~v;
        break;
    case A_GPSPI_DMA_INT_SET:
        s->regs[A_GPSPI_DMA_INT_RAW / 4] |= v;
        break;
    case A_GPSPI_DMA_INT_RAW:
    case A_GPSPI_DMA_INT_ST:
        break;
    default:
        s->regs[addr / 4] = v;
        break;
    }
    gpspi_update_irq(s);
}

static const MemoryRegionOps gpspi_ops = {
    .read = gpspi_read,
    .write = gpspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void gpspi_reset_hold(Object *obj, ResetType type)
{
    ESP32P4GpspiState *s = ESP32P4_GPSPI(obj);

    memset(s->regs, 0, sizeof(s->regs));
    qemu_set_irq(s->irq, 0);
}

static void gpspi_init(Object *obj)
{
    ESP32P4GpspiState *s = ESP32P4_GPSPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &gpspi_ops, s, TYPE_ESP32P4_GPSPI,
                          GPSPI_IO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static void gpspi_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = gpspi_reset_hold;
}

static const TypeInfo gpspi_info = {
    .name = TYPE_ESP32P4_GPSPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32P4GpspiState),
    .instance_init = gpspi_init,
    .class_init = gpspi_class_init,
};

static void gpspi_register_types(void)
{
    type_register_static(&gpspi_info);
}

type_init(gpspi_register_types)
