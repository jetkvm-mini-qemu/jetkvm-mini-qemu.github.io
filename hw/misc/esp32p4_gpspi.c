/*
 * ESP32-P4 general-purpose SPI (GPSPI2/GPSPI3) master
 *
 * A transaction started with CMD.USR completes at once: CMD.USR and
 * CMD.UPDATE self-clear, DMA_INT_RAW.TRANS_DONE is set, and the interrupt
 * is raised while DMA_INT_ENA allows it.
 *
 * If a display controller is linked ("panel"), the bytes written by the
 * transaction (command phase, then MOSI data from the AXI-GDMA channel of
 * the SPI, or from the W0..W15 buffer without DMA) go to it with the level
 * of the "dc" input line (the data/command GPIO of an esp_lcd panel).
 *
 * Offsets from IDF soc/esp32p4/register/hw_ver3/soc/spi_reg.h.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/esp_gdma.h"
#include "hw/display/st7789.h"

#define TYPE_ESP32P4_GPSPI "esp32p4.gpspi"
OBJECT_DECLARE_SIMPLE_TYPE(ESP32P4GpspiState, ESP32P4_GPSPI)

#define GPSPI_IO_SIZE           0x1000
#define A_GPSPI_CMD             0x000
#define A_GPSPI_USER            0x010
#define A_GPSPI_USER2           0x018
#define A_GPSPI_MS_DLEN         0x01C
#define A_GPSPI_DMA_CONF        0x030
#define A_GPSPI_W0              0x098
#define GPSPI_USR_MOSI          (1u << 27)
#define GPSPI_USR_COMMAND       (1u << 31)
#define GPSPI_DMA_TX_ENA        (1u << 28)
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
    ESPGdmaState *gdma;
    St7789State *panel;
    uint32_t dma_periph;        /* GdmaPeripheral of this SPI */
    bool dc;
};

/* Send what the transaction writes to the linked panel */
static void gpspi_transfer(ESP32P4GpspiState *s)
{
    uint32_t user = s->regs[A_GPSPI_USER / 4];
    uint8_t cmd[2];
    int ncmd = 0;

    if (!s->panel) {
        return;
    }
    if (user & GPSPI_USR_COMMAND) {
        uint32_t u2 = s->regs[A_GPSPI_USER2 / 4];
        int bits = ((u2 >> 28) & 0xf) + 1;
        cmd[ncmd++] = u2 & 0xff;
        if (bits > 8) {
            cmd[ncmd++] = (u2 >> 8) & 0xff;
        }
        st7789_transfer(s->panel, s->dc, cmd, ncmd);
    }
    if (!(user & GPSPI_USR_MOSI)) {
        return;
    }
    uint32_t bytes = ((s->regs[A_GPSPI_MS_DLEN / 4] & 0x3ffff) + 1 + 7) / 8;
    g_autofree uint8_t *buf = g_malloc0(bytes);
    if (s->regs[A_GPSPI_DMA_CONF / 4] & GPSPI_DMA_TX_ENA) {
        uint32_t chan;
        if (!s->gdma ||
            !esp_gdma_get_channel_periph(s->gdma, s->dma_periph,
                                         ESP_GDMA_OUT_IDX, &chan) ||
            !esp_gdma_read_channel(s->gdma, chan, buf, bytes)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "esp32p4.gpspi: no DMA data for %u bytes\n", bytes);
            return;
        }
    } else {
        bytes = MIN(bytes, 64);
        memcpy(buf, &s->regs[A_GPSPI_W0 / 4], bytes);
    }
    st7789_transfer(s->panel, s->dc, buf, bytes);
}

static void gpspi_set_dc(void *opaque, int n, int level)
{
    ESP32P4GpspiState *s = opaque;
    s->dc = level;
}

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
            gpspi_transfer(s);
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
    qdev_init_gpio_in_named(DEVICE(obj), gpspi_set_dc, "dc", 1);
}

static const Property gpspi_properties[] = {
    DEFINE_PROP_LINK("gdma", ESP32P4GpspiState, gdma, TYPE_ESP_GDMA,
                     ESPGdmaState *),
    DEFINE_PROP_LINK("panel", ESP32P4GpspiState, panel, TYPE_ST7789,
                     St7789State *),
    DEFINE_PROP_UINT32("dma-periph", ESP32P4GpspiState, dma_periph, GDMA_SPI2),
};

static void gpspi_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    rc->phases.hold = gpspi_reset_hold;
    device_class_set_props(dc, gpspi_properties);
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
