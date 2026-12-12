/*
 * ESP32-P4 PSRAM MSPI (SPI_MEM_S) controller emulation
 *
 * Provides the 64 MB cached PSRAM window at 0x48000000 and accepts the
 * 1024-entry MMU table programming that NuttX/IDF perform at boot. The
 * window is plain RAM — physical page remapping is treated as identity
 * (entry i always backs vaddr 0x48000000 + i*64KB), which is enough for
 * heap/XIP use. AXI FIFO status bits must read idle or software spins.
 *
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co. Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/misc/esp32p4_psram_mem.h"

#define A_P4_PSRAM_CMD                  0x000
#define A_P4_PSRAM_SMEM_AXI_ADDR_CTRL   0x178
#define A_P4_PSRAM_TIMING_CALI          0x180
#define A_P4_PSRAM_MMU_ITEM_CONTENT     0x37C
#define A_P4_PSRAM_MMU_ITEM_INDEX       0x380
#define A_P4_PSRAM_MMU_POWER_CTRL       0x384

#define P4_PSRAM_AXI_IDLE_BITS          0xFC000000
#define P4_PSRAM_TIMING_CLK_ENA         (1 << 0)
#define P4_PSRAM_MMU_MEM_FORCE_PU       (1 << 2)

static uint64_t esp32p4_psram_mem_read(void *opaque, hwaddr addr,
                                       unsigned int size)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(opaque);

    switch (addr) {
    case A_P4_PSRAM_CMD:
        return 0;

    case A_P4_PSRAM_SMEM_AXI_ADDR_CTRL:
        return P4_PSRAM_AXI_IDLE_BITS;

    case A_P4_PSRAM_TIMING_CALI:
        return P4_PSRAM_TIMING_CLK_ENA;

    case A_P4_PSRAM_MMU_ITEM_CONTENT:
        if (s->mmu_item_index < ESP32P4_MMU_ENTRY_COUNT) {
            return s->mmu_entries[s->mmu_item_index];
        }
        return 0;

    case A_P4_PSRAM_MMU_ITEM_INDEX:
        return s->mmu_item_index;

    case A_P4_PSRAM_MMU_POWER_CTRL:
        return s->mmu_power_ctrl;

    default:
        return 0;
    }
}

static void esp32p4_psram_mem_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned int size)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(opaque);

    switch (addr) {
    case A_P4_PSRAM_MMU_ITEM_INDEX:
        s->mmu_item_index = (uint32_t)value;
        break;

    case A_P4_PSRAM_MMU_ITEM_CONTENT:
        if (s->mmu_item_index < ESP32P4_MMU_ENTRY_COUNT) {
            s->mmu_entries[s->mmu_item_index] = (uint32_t)value;
        }
        break;

    case A_P4_PSRAM_MMU_POWER_CTRL:
        s->mmu_power_ctrl = (uint32_t)value;
        break;

    default:
        break;
    }
}

static const MemoryRegionOps esp32p4_psram_mem_ops = {
    .read = esp32p4_psram_mem_read,
    .write = esp32p4_psram_mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * PSRAM MSPI1 user-command port (offsets from IDF spi1_mem_s_reg.h).
 * A write of CMD.USR runs the transaction at once against the mode
 * registers or the PSRAM backing store, then clears USR.
 */
#define A_MSPI1_CMD         0x000
#define A_MSPI1_ADDR        0x004
#define A_MSPI1_USER2       0x020
#define A_MSPI1_MOSI_DLEN   0x024
#define A_MSPI1_MISO_DLEN   0x028
#define A_MSPI1_W0          0x058
#define MSPI1_W_BYTES       64
#define MSPI1_USR           (1u << 18)

#define AP_HEX_SYNC_READ    0x0000
#define AP_HEX_SYNC_WRITE   0x8080
#define AP_HEX_REG_READ     0x4040
#define AP_HEX_REG_WRITE    0xC0C0

static void mspi1_w_get(ESP32P4PsramMemState *s, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        out[i] = s->mspi1_regs[A_MSPI1_W0 / 4 + i / 4] >> (8 * (i % 4));
    }
}

static void mspi1_w_set(ESP32P4PsramMemState *s, const uint8_t *in, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t *w = &s->mspi1_regs[A_MSPI1_W0 / 4 + i / 4];
        unsigned shift = 8 * (i % 4);
        *w = (*w & ~(0xFFu << shift)) | ((uint32_t)in[i] << shift);
    }
}

static size_t mspi1_dlen_bytes(ESP32P4PsramMemState *s, hwaddr reg)
{
    size_t bits = (s->mspi1_regs[reg / 4] & 0x3FF) + 1;
    size_t bytes = (bits + 7) / 8;
    return bytes > MSPI1_W_BYTES ? MSPI1_W_BYTES : bytes;
}

static void mspi1_run(ESP32P4PsramMemState *s)
{
    uint16_t cmd = s->mspi1_regs[A_MSPI1_USER2 / 4] & 0xFFFF;
    uint32_t addr = s->mspi1_regs[A_MSPI1_ADDR / 4];
    uint8_t *ram = memory_region_get_ram_ptr(&s->psram);
    uint64_t ram_size = memory_region_size(&s->psram);
    uint8_t buf[MSPI1_W_BYTES];
    size_t n;

    switch (cmd) {
    case AP_HEX_REG_READ:
        n = mspi1_dlen_bytes(s, A_MSPI1_MISO_DLEN);
        for (size_t i = 0; i < n; i++) {
            buf[i] = s->mode_regs[(addr + i) % sizeof(s->mode_regs)];
        }
        mspi1_w_set(s, buf, n);
        break;
    case AP_HEX_REG_WRITE:
        n = mspi1_dlen_bytes(s, A_MSPI1_MOSI_DLEN);
        mspi1_w_get(s, buf, n);
        for (size_t i = 0; i < n; i++) {
            uint32_t mr = (addr + i) % sizeof(s->mode_regs);
            if (mr != 1 && mr != 2 && mr != 3) {   /* MR1..MR3 are read-only */
                s->mode_regs[mr] = buf[i];
            }
        }
        break;
    case AP_HEX_SYNC_READ:
        n = mspi1_dlen_bytes(s, A_MSPI1_MISO_DLEN);
        for (size_t i = 0; i < n; i++) {
            buf[i] = ram[(addr + i) % ram_size];
        }
        mspi1_w_set(s, buf, n);
        break;
    case AP_HEX_SYNC_WRITE:
        n = mspi1_dlen_bytes(s, A_MSPI1_MOSI_DLEN);
        mspi1_w_get(s, buf, n);
        for (size_t i = 0; i < n; i++) {
            ram[(addr + i) % ram_size] = buf[i];
        }
        break;
    default:
        break;
    }
}

static uint64_t esp32p4_psram_mspi1_read(void *opaque, hwaddr addr,
                                         unsigned int size)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(opaque);

    if (addr == 0x178) {    /* SMEM_AXI_ADDR_CTRL: FIFOs idle */
        return P4_PSRAM_AXI_IDLE_BITS;
    }
    return s->mspi1_regs[(addr & (ESP32P4_PSRAM_MEM_IO_SIZE - 1)) / 4];
}

static void esp32p4_psram_mspi1_write(void *opaque, hwaddr addr,
                                      uint64_t value, unsigned int size)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(opaque);

    addr &= ESP32P4_PSRAM_MEM_IO_SIZE - 1;
    if (addr == A_MSPI1_CMD && (value & MSPI1_USR)) {
        mspi1_run(s);
        value &= ~MSPI1_USR;
    }
    s->mspi1_regs[addr / 4] = (uint32_t)value;
}

static const MemoryRegionOps esp32p4_psram_mspi1_ops = {
    .read = esp32p4_psram_mspi1_read,
    .write = esp32p4_psram_mspi1_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void esp32p4_psram_mem_realize(DeviceState *dev, Error **errp)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(dev);

    memory_region_init_ram(&s->psram, OBJECT(dev), "esp32p4.psram",
                           ESP32P4_PSRAM_WINDOW_SIZE, &error_abort);
}

static void esp32p4_psram_mem_init(Object *obj)
{
    ESP32P4PsramMemState *s = ESP32P4_PSRAM_MEM(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &esp32p4_psram_mem_ops, s,
                          TYPE_ESP32P4_PSRAM_MEM, ESP32P4_PSRAM_MEM_IO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);

    memory_region_init_io(&s->mspi1_iomem, obj, &esp32p4_psram_mspi1_ops, s,
                          "esp32p4.psram_mspi1", ESP32P4_PSRAM_MEM_IO_SIZE);
    sysbus_init_mmio(sbd, &s->mspi1_iomem);

    s->mmu_power_ctrl = P4_PSRAM_MMU_MEM_FORCE_PU;

    /* An AP Memory 256 Mbit (32 MB) hex PSRAM, as on the JetKVM Mini:
     * MR1 vendor 0x0D (AP), MR2 density 0x7 with KGD pass (0b110). */
    s->mode_regs[1] = 0x0D;
    s->mode_regs[2] = (0x6 << 5) | (0x1 << 3) | 0x7;
}

static void esp32p4_psram_mem_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = esp32p4_psram_mem_realize;
}

static const TypeInfo esp32p4_psram_mem_info = {
    .name = TYPE_ESP32P4_PSRAM_MEM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESP32P4PsramMemState),
    .instance_init = esp32p4_psram_mem_init,
    .class_init = esp32p4_psram_mem_class_init,
};

static void esp32p4_psram_mem_register_types(void)
{
    type_register_static(&esp32p4_psram_mem_info);
}

type_init(esp32p4_psram_mem_register_types)
