/*
 * ESP32-P4 SD/MMC host controller (Synopsys DesignWare MSHC with IDMAC).
 *
 * Two slots, each optionally with a card model (esp32p4_sdmmc_attach()).
 * A command written with CMD.start_cmd completes at once: the card's
 * response (or a response timeout for an empty slot or a command the card
 * does not answer), then for data commands the transfer of BYTCNT bytes
 * through the IDMAC descriptor chain (DBADDR, chained descriptors with the
 * OWN bit cleared on completion), IDSTS RI/TI+NI and RINTSTS DTO, as the
 * ESP-IDF SD host driver expects. "Update clock registers only" commands
 * just complete. Each slot's SDIO interrupt (RINTSTS bit 16 + slot) follows
 * the card's interrupt line.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "system/dma.h"
#include "system/address-spaces.h"
#include "hw/sd/esp32p4_sdmmc.h"

#define R_CTRL      0x00
#define   CTRL_RESETS       0x7u        /* controller, FIFO, DMA reset */
#define   CTRL_INT_ENABLE   (1u << 4)
#define R_CMDARG    0x28
#define R_CMD       0x2c
#define   CMD_START         (1u << 31)
#define   CMD_UPDATE_CLK    (1u << 21)
#define   CMD_RESP_EXPECT   (1u << 6)
#define   CMD_RESP_LONG     (1u << 7)
#define   CMD_DATA          (1u << 9)
#define   CMD_WRITE         (1u << 10)
#define R_BYTCNT    0x20
#define R_INTMASK   0x24
#define R_RESP0     0x30
#define R_MINTSTS   0x40
#define R_RINTSTS   0x44
#define   INT_CD            (1u << 2)
#define   INT_DTO           (1u << 3)
#define   INT_RTO           (1u << 8)
#define   INT_DRTO          (1u << 9)
#define   INT_SDIO(n)       (1u << (16 + (n)))
#define R_STATUS    0x48
#define R_CDETECT   0x50
#define R_VERID     0x6c
#define R_BMOD      0x80
#define   BMOD_SWR          (1u << 0)
#define R_PLDMND    0x84
#define R_DBADDR    0x88
#define R_IDSTS     0x8c
#define   IDSTS_TI          (1u << 0)
#define   IDSTS_RI          (1u << 1)
#define   IDSTS_DU          (1u << 4)
#define   IDSTS_NIS         (1u << 8)
#define   IDSTS_AIS         (1u << 9)
#define R_IDINTEN   0x90
#define R_DSCADDR   0x94

#define DES0_OWN    (1u << 31)
#define DES0_LD     (1u << 2)
#define DES0_CH     (1u << 4)
#define DES0_ER     (1u << 5)

struct Esp32P4SdmmcState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t regs[0x1000 / 4];
    Esp32P4SdmmcCard card[ESP32P4_SDMMC_SLOTS];
    bool card_irq[ESP32P4_SDMMC_SLOTS];
};

#define REG(s, r) ((s)->regs[(r) / 4])

static void sdmmc_update_irq(Esp32P4SdmmcState *s)
{
    for (int n = 0; n < ESP32P4_SDMMC_SLOTS; n++) {
        if (s->card_irq[n]) {
            REG(s, R_RINTSTS) |= INT_SDIO(n);   /* level: back after a clear */
        }
    }
    bool level = ((REG(s, R_CTRL) & CTRL_INT_ENABLE) &&
                  (REG(s, R_RINTSTS) & REG(s, R_INTMASK))) ||
                 (REG(s, R_IDSTS) & REG(s, R_IDINTEN) & 0x3ff);
    qemu_set_irq(s->irq, level);
}

void esp32p4_sdmmc_attach(Esp32P4SdmmcState *s, int slot,
                          const Esp32P4SdmmcCard *card)
{
    s->card[slot] = *card;
}

void esp32p4_sdmmc_set_card_irq(Esp32P4SdmmcState *s, int slot, bool level)
{
    s->card_irq[slot] = level;
    sdmmc_update_irq(s);
}

/* Move BYTCNT bytes between the card and the IDMAC descriptor buffers */
static void sdmmc_dma(Esp32P4SdmmcState *s, Esp32P4SdmmcCard *card, bool write)
{
    uint32_t left = REG(s, R_BYTCNT);
    uint32_t addr = REG(s, R_DBADDR);
    int guard = 0;

    while (left && addr && guard++ < 4096) {
        uint32_t d[4];
        dma_memory_read(&address_space_memory, addr, d, sizeof(d),
                        MEMTXATTRS_UNSPECIFIED);
        if (!(d[0] & DES0_OWN)) {
            break;
        }
        uint32_t n = MIN(d[1] & 0x1fff, left);
        g_autofree uint8_t *buf = g_malloc0(n ? n : 1);
        /* the card fills or takes it; a card without data phase reads 0 */
        if (n) {
            if (write) {
                dma_memory_read(&address_space_memory, d[2], buf, n,
                                MEMTXATTRS_UNSPECIFIED);
                if (card->write) {
                    card->write(card->opaque, buf, n);
                }
            } else {
                if (card->read) {
                    card->read(card->opaque, buf, n);
                }
                dma_memory_write(&address_space_memory, d[2], buf, n,
                                 MEMTXATTRS_UNSPECIFIED);
            }
        }
        left -= n;
        d[0] &= ~DES0_OWN;
        dma_memory_write(&address_space_memory, addr, &d[0], 4,
                         MEMTXATTRS_UNSPECIFIED);
        REG(s, R_DSCADDR) = addr;
        if (d[0] & DES0_LD) {
            break;
        }
        addr = (d[0] & DES0_ER) ? REG(s, R_DBADDR) : d[3];
    }
    if (left) {
        qemu_log_mask(LOG_GUEST_ERROR, "esp32p4.sdmmc: %u of %u bytes not "
                      "transferred (descriptors)\n", left, REG(s, R_BYTCNT));
        REG(s, R_IDSTS) |= IDSTS_DU | IDSTS_AIS;
        return;
    }
    REG(s, R_IDSTS) |= (write ? IDSTS_TI : IDSTS_RI) | IDSTS_NIS;
}

static void sdmmc_command(Esp32P4SdmmcState *s, uint32_t cmd)
{
    int slot = (cmd >> 16) & 0x1f;
    uint8_t idx = cmd & 0x3f;
    Esp32P4SdmmcCard *card = slot < ESP32P4_SDMMC_SLOTS ? &s->card[slot] : NULL;
    uint32_t resp[4] = { 0 };
    bool answered = card && card->command &&
                    card->command(card->opaque, idx, REG(s, R_CMDARG), resp);

    if (!(cmd & CMD_RESP_EXPECT)) {
        answered = true;                    /* nothing to time out */
    }
    if (!answered) {
        REG(s, R_RINTSTS) |= INT_RTO | INT_CD;
        return;
    }
    REG(s, R_RESP0) = resp[0];
    if (cmd & CMD_RESP_LONG) {
        REG(s, R_RESP0 + 4) = resp[1];
        REG(s, R_RESP0 + 8) = resp[2];
        REG(s, R_RESP0 + 12) = resp[3];
    }
    REG(s, R_RINTSTS) |= INT_CD;
    if (cmd & CMD_DATA) {
        if (!card || !card->command) {
            REG(s, R_RINTSTS) |= INT_DRTO;
            return;
        }
        sdmmc_dma(s, card, cmd & CMD_WRITE);
        REG(s, R_RINTSTS) |= INT_DTO;
    }
}

static uint64_t sdmmc_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4SdmmcState *s = opaque;

    switch (addr) {
    case R_MINTSTS:
        return (REG(s, R_CTRL) & CTRL_INT_ENABLE) ?
               REG(s, R_RINTSTS) & REG(s, R_INTMASK) : 0;
    case R_STATUS:
        /* FIFO empty, card present (DAT3), state machines idle */
        return (1u << 2) | (1u << 8);
    case R_CDETECT:
        return 0;                   /* card detect: present (active low) */
    case R_VERID:
        return 0x5342270a;
    default:
        return addr < sizeof(s->regs) ? s->regs[addr / 4] : 0;
    }
}

static void sdmmc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Esp32P4SdmmcState *s = opaque;
    uint32_t v = val;

    switch (addr) {
    case R_CTRL:
        REG(s, addr) = v & ~CTRL_RESETS;        /* resets complete at once */
        break;
    case R_CMD:
        if ((v & CMD_START) && !(v & CMD_UPDATE_CLK)) {
            sdmmc_command(s, v);
        }
        REG(s, addr) = v & ~CMD_START;
        break;
    case R_RINTSTS:
        REG(s, addr) &= ~v;
        break;
    case R_IDSTS:
        REG(s, addr) &= ~(v & 0x3ff);
        break;
    case R_BMOD:
        REG(s, addr) = v & ~BMOD_SWR;
        break;
    case R_PLDMND:
    case R_MINTSTS:
        break;
    default:
        if (addr < sizeof(s->regs)) {
            s->regs[addr / 4] = v;
        }
    }
    sdmmc_update_irq(s);
}

static const MemoryRegionOps sdmmc_ops = {
    .read = sdmmc_read,
    .write = sdmmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sdmmc_reset(DeviceState *dev)
{
    Esp32P4SdmmcState *s = ESP32P4_SDMMC(dev);
    memset(s->regs, 0, sizeof(s->regs));
}

static void sdmmc_init(Object *obj)
{
    Esp32P4SdmmcState *s = ESP32P4_SDMMC(obj);

    memory_region_init_io(&s->mmio, obj, &sdmmc_ops, s, TYPE_ESP32P4_SDMMC,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void sdmmc_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), sdmmc_reset);
}

static const TypeInfo sdmmc_info = {
    .name = TYPE_ESP32P4_SDMMC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32P4SdmmcState),
    .instance_init = sdmmc_init,
    .class_init = sdmmc_class_init,
};

static void sdmmc_register_types(void)
{
    type_register_static(&sdmmc_info);
}

type_init(sdmmc_register_types)
