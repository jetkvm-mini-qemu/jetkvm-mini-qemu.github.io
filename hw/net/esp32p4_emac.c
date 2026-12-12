/*
 * ESP32-P4 Ethernet MAC (Synopsys DesignWare GMAC 3.x) with an IP101 PHY.
 *
 * Model of what the ESP-IDF "esp32" EMAC driver uses: MAC and DMA register
 * files, the MDIO (GMII address/data) interface to an IP101GRI PHY at
 * address 1 with the link up at 100 Mbit/s full duplex, and the DMA engine
 * with chained (or ring) enhanced descriptors. Frames go to and come from a
 * QEMU network backend (e.g. -nic user).
 *
 * The MAC does not filter: every frame goes to the driver, whose stack
 * filters. The received frame length includes a 4-byte (zero) CRC, as on
 * the hardware.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "net/net.h"
#include "net/eth.h"
#include "system/dma.h"
#include "system/address-spaces.h"
#include "qom/object.h"

#define TYPE_ESP32P4_EMAC "esp32p4.emac"
OBJECT_DECLARE_SIMPLE_TYPE(Esp32P4EmacState, ESP32P4_EMAC)

#define EMAC_MMIO_SIZE      0x2000
#define DMA_OFF             0x1000

/* MAC registers */
#define MAC_CONFIG          0x000
#define MAC_GMII_ADDR       0x010
#define   GMII_BUSY         (1u << 0)
#define   GMII_WRITE        (1u << 1)
#define MAC_GMII_DATA       0x014
#define MAC_VERSION         0x020
#define MAC_DEBUG           0x024

/* DMA registers (offsets from DMA_OFF) */
#define DMA_BUS_MODE        0x00
#define   BUS_SWR           (1u << 0)
#define   BUS_ATDS          (1u << 7)
#define DMA_TX_POLL         0x04
#define DMA_RX_POLL         0x08
#define DMA_RX_LIST         0x0c
#define DMA_TX_LIST         0x10
#define DMA_STATUS          0x14
#define   ST_TI             (1u << 0)
#define   ST_TU             (1u << 2)
#define   ST_RI             (1u << 6)
#define   ST_RU             (1u << 7)
#define   ST_AIS            (1u << 15)
#define   ST_NIS            (1u << 16)
#define   ST_NORMAL         (ST_TI | ST_TU | ST_RI | (1u << 14))
#define   ST_W1C            0x0001ffffu
#define DMA_OP_MODE         0x18
#define   OP_SR             (1u << 1)
#define   OP_ST             (1u << 13)
#define   OP_FTF            (1u << 20)
#define DMA_INT_EN          0x1c
#define DMA_CUR_TX_DESC     0x48
#define DMA_CUR_RX_DESC     0x4c
#define DMA_CUR_TX_BUF      0x50
#define DMA_CUR_RX_BUF      0x54

/* Descriptor bits */
#define DES0_OWN            (1u << 31)
#define TDES0_IC            (1u << 30)
#define TDES0_LS            (1u << 29)
#define TDES0_FS            (1u << 28)
#define TDES0_TER           (1u << 21)
#define TDES0_TCH           (1u << 20)
#define RDES0_FS            (1u << 9)
#define RDES0_LS            (1u << 8)
#define RDES1_RER           (1u << 15)
#define RDES1_RCH           (1u << 14)

#define PHY_ADDR            1
#define MAX_FRAME           2048

struct Esp32P4EmacState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    NICState *nic;
    NICConf conf;

    uint32_t mac[0x800 / 4];
    uint32_t dma[0x100 / 4];
    uint32_t cur_tx, cur_rx;

    /* IP101 PHY */
    uint16_t phy[32];
    uint16_t phy_page;
};

/* ---------- IP101 PHY ---------- */

static void phy_reset(Esp32P4EmacState *s)
{
    memset(s->phy, 0, sizeof(s->phy));
    s->phy[0] = 0x3100;             /* BMCR: 100M, AN enable, full duplex */
    s->phy[1] = 0x786d;             /* BMSR: caps, AN complete, link up */
    s->phy[2] = 0x0243;             /* PHYID1: OUI 0x90C3 */
    s->phy[3] = 0x0c54;             /* PHYID2: model 5, revision 4 */
    s->phy[4] = 0x01e1;             /* ANAR */
    s->phy[5] = 0x45e1;             /* ANLPAR: partner 10/100 HD/FD, ACK */
    s->phy[6] = 0x0001;             /* ANER */
    s->phy_page = 16;
}

static uint16_t phy_read(Esp32P4EmacState *s, int reg)
{
    switch (reg) {
    case 0x14:                      /* page control */
        return s->phy_page;
    case 0x1e:                      /* page 16: MDI/MDIX control and status */
        return s->phy_page == 16 ? 0x0106 : 0;   /* link up, 100M full */
    case 0x11:                      /* interrupt status (clear on read) */
        return 0;
    default:
        return s->phy[reg & 31];
    }
}

static void phy_write(Esp32P4EmacState *s, int reg, uint16_t val)
{
    switch (reg) {
    case 0:
        if (val & 0x8000) {         /* reset, self-clearing */
            phy_reset(s);
            return;
        }
        s->phy[0] = val & ~0x0200;  /* AN restart is self-clearing */
        break;
    case 1: case 2: case 3: case 5: case 6:
        break;                      /* read-only */
    case 0x14:
        s->phy_page = val & 0x1f;
        break;
    default:
        s->phy[reg & 31] = val;
    }
}

/* ---------- interrupts ---------- */

static void emac_update_irq(Esp32P4EmacState *s)
{
    uint32_t st = s->dma[DMA_STATUS / 4] & ~(ST_NIS | ST_AIS);
    if (st & ST_NORMAL) {
        st |= ST_NIS;
    }
    if (st & ~ST_NORMAL & 0x7ffe) {
        st |= ST_AIS;
    }
    s->dma[DMA_STATUS / 4] = (s->dma[DMA_STATUS / 4] & ~ST_W1C) | st;
    qemu_set_irq(s->irq, !!(st & s->dma[DMA_INT_EN / 4] & ST_W1C));
}

static uint32_t desc_next(Esp32P4EmacState *s, uint32_t addr, uint32_t d[4],
                          bool chained, bool end_ring, uint32_t base)
{
    uint32_t bus = s->dma[DMA_BUS_MODE / 4];
    uint32_t size = (bus & BUS_ATDS) ? 32 : 16;
    uint32_t skip = ((bus >> 2) & 0x1f) * 4;

    if (chained) {
        return d[3];
    }
    return end_ring ? base : addr + size + skip;
}

/* ---------- transmit ---------- */

static void emac_transmit(Esp32P4EmacState *s)
{
    uint8_t frame[MAX_FRAME];
    size_t len = 0;
    int guard = 0;

    if (!(s->dma[DMA_OP_MODE / 4] & OP_ST)) {
        return;
    }
    while (guard++ < 1024) {
        uint32_t d[4];
        uint32_t addr = s->cur_tx;

        dma_memory_read(&address_space_memory, addr, d, sizeof(d),
                        MEMTXATTRS_UNSPECIFIED);
        if (!(d[0] & DES0_OWN)) {
            s->dma[DMA_STATUS / 4] |= ST_TU;    /* suspended: no descriptor */
            break;
        }
        bool chained = d[0] & TDES0_TCH;
        uint32_t n1 = d[1] & 0x1fff, n2 = (d[1] >> 16) & 0x1fff;
        if (d[0] & TDES0_FS) {
            len = 0;
        }
        if (n1 && len + n1 <= MAX_FRAME) {
            dma_memory_read(&address_space_memory, d[2], frame + len, n1,
                            MEMTXATTRS_UNSPECIFIED);
            len += n1;
        }
        if (!chained && n2 && len + n2 <= MAX_FRAME) {
            dma_memory_read(&address_space_memory, d[3], frame + len, n2,
                            MEMTXATTRS_UNSPECIFIED);
            len += n2;
        }
        bool last = d[0] & TDES0_LS;
        if (last && len) {
            qemu_send_packet(qemu_get_queue(s->nic), frame, len);
            len = 0;
        }
        d[0] &= ~DES0_OWN;
        dma_memory_write(&address_space_memory, addr, &d[0], 4,
                         MEMTXATTRS_UNSPECIFIED);
        if (last && (d[0] & TDES0_IC)) {
            s->dma[DMA_STATUS / 4] |= ST_TI;
        }
        s->cur_tx = desc_next(s, addr, d, chained, d[0] & TDES0_TER,
                              s->dma[DMA_TX_LIST / 4]);
    }
    emac_update_irq(s);
}

/* ---------- receive ---------- */

static bool emac_can_receive(NetClientState *nc)
{
    Esp32P4EmacState *s = qemu_get_nic_opaque(nc);
    return (s->dma[DMA_OP_MODE / 4] & OP_SR) && s->cur_rx;
}

static ssize_t emac_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Esp32P4EmacState *s = qemu_get_nic_opaque(nc);
    uint8_t frame[MAX_FRAME + 4];
    size_t len = MIN(size, MAX_FRAME), done = 0;
    bool first = true;
    int guard = 0;

    memcpy(frame, buf, len);
    memset(frame + len, 0, 4);      /* CRC, counted in the frame length */
    len += 4;
    if (len < 64) {                 /* minimum frame, as received on a wire */
        memset(frame + len, 0, 64 - len);
        len = 64;
    }

    while (done < len && guard++ < 64) {
        uint32_t d[4];
        uint32_t addr = s->cur_rx;

        dma_memory_read(&address_space_memory, addr, d, sizeof(d),
                        MEMTXATTRS_UNSPECIFIED);
        if (!(d[0] & DES0_OWN)) {
            /* no buffer: the frame is lost (overflow on the hardware) */
            s->dma[DMA_STATUS / 4] |= ST_RU;
            emac_update_irq(s);
            return size;
        }
        bool chained = d[1] & RDES1_RCH;
        uint32_t n1 = d[1] & 0x1fff, n2 = chained ? 0 : (d[1] >> 16) & 0x1fff;
        uint32_t c1 = MIN(n1, len - done);
        dma_memory_write(&address_space_memory, d[2], frame + done, c1,
                         MEMTXATTRS_UNSPECIFIED);
        done += c1;
        if (done < len && n2) {
            uint32_t c2 = MIN(n2, len - done);
            dma_memory_write(&address_space_memory, d[3], frame + done, c2,
                             MEMTXATTRS_UNSPECIFIED);
            done += c2;
        }
        uint32_t st = (first ? RDES0_FS : 0);
        if (done >= len) {
            st |= RDES0_LS | ((uint32_t)len << 16);
        }
        first = false;
        dma_memory_write(&address_space_memory, addr, &st, 4,
                         MEMTXATTRS_UNSPECIFIED);
        s->cur_rx = desc_next(s, addr, d, chained, d[1] & RDES1_RER,
                              s->dma[DMA_RX_LIST / 4]);
    }
    s->dma[DMA_STATUS / 4] |= ST_RI;
    emac_update_irq(s);
    return size;
}

/* ---------- MMIO ---------- */

static void emac_soft_reset(Esp32P4EmacState *s)
{
    memset(s->dma, 0, sizeof(s->dma));
    s->dma[DMA_BUS_MODE / 4] = 0x00020100;
    s->cur_tx = s->cur_rx = 0;
    qemu_set_irq(s->irq, 0);
}

static uint64_t emac_read32(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4EmacState *s = opaque;

    if (addr >= DMA_OFF) {
        hwaddr r = addr - DMA_OFF;
        switch (r) {
        case DMA_CUR_TX_DESC:
            return s->cur_tx;
        case DMA_CUR_RX_DESC:
            return s->cur_rx;
        case DMA_STATUS: {
            /* receive process running (waiting), transmit suspended/stopped */
            uint32_t v = s->dma[r / 4];
            if (s->dma[DMA_OP_MODE / 4] & OP_SR) {
                v |= 3u << 17;
            }
            if (s->dma[DMA_OP_MODE / 4] & OP_ST) {
                v |= 6u << 20;
            }
            return v;
        }
        default:
            return r < sizeof(s->dma) ? s->dma[r / 4] : 0;
        }
    }
    switch (addr) {
    case MAC_VERSION:
        return 0x1037;
    case MAC_DEBUG:
        return 0;                   /* MAC idle */
    default:
        return addr < sizeof(s->mac) ? s->mac[addr / 4] : 0;
    }
}

static void emac_write32(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Esp32P4EmacState *s = opaque;

    if (addr >= DMA_OFF) {
        hwaddr r = addr - DMA_OFF;
        switch (r) {
        case DMA_BUS_MODE:
            if (val & BUS_SWR) {
                emac_soft_reset(s);     /* completes at once */
                return;
            }
            s->dma[r / 4] = val;
            return;
        case DMA_TX_POLL:
            emac_transmit(s);
            return;
        case DMA_RX_POLL:
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
            return;
        case DMA_RX_LIST:
            s->dma[r / 4] = val;
            s->cur_rx = val;
            return;
        case DMA_TX_LIST:
            s->dma[r / 4] = val;
            s->cur_tx = val;
            return;
        case DMA_STATUS:
            s->dma[r / 4] &= ~(val & ST_W1C);
            emac_update_irq(s);
            return;
        case DMA_OP_MODE: {
            uint32_t old = s->dma[r / 4];
            s->dma[r / 4] = val & ~OP_FTF;  /* TX FIFO flush done at once */
            if ((val & OP_ST) && !(old & OP_ST)) {
                emac_transmit(s);
            }
            if ((val & OP_SR) && !(old & OP_SR)) {
                qemu_flush_queued_packets(qemu_get_queue(s->nic));
            }
            return;
        }
        case DMA_INT_EN:
            s->dma[r / 4] = val;
            emac_update_irq(s);
            return;
        default:
            if (r < sizeof(s->dma)) {
                s->dma[r / 4] = val;
            }
            return;
        }
    }
    switch (addr) {
    case MAC_GMII_ADDR: {
        int pa = (val >> 11) & 0x1f, reg = (val >> 6) & 0x1f;
        if (val & GMII_BUSY) {
            if (val & GMII_WRITE) {
                if (pa == PHY_ADDR) {
                    phy_write(s, reg, s->mac[MAC_GMII_DATA / 4] & 0xffff);
                }
            } else {
                s->mac[MAC_GMII_DATA / 4] = pa == PHY_ADDR ? phy_read(s, reg)
                                                           : 0xffff;
            }
        }
        s->mac[addr / 4] = val & ~GMII_BUSY;    /* MDIO completes at once */
        return;
    }
    default:
        if (addr < sizeof(s->mac)) {
            s->mac[addr / 4] = val;
        }
    }
}

/*
 * Drivers access e.g. the MAC address registers 16 bits at a time: merge a
 * narrow write into the stored register value, then apply it as a 32-bit
 * write (QEMU would otherwise zero the other bytes).
 */
static uint32_t emac_stored(Esp32P4EmacState *s, hwaddr a)
{
    if (a >= DMA_OFF) {
        return a - DMA_OFF < sizeof(s->dma) ? s->dma[(a - DMA_OFF) / 4] : 0;
    }
    return a < sizeof(s->mac) ? s->mac[a / 4] : 0;
}

static uint64_t emac_read(void *opaque, hwaddr addr, unsigned size)
{
    unsigned shift = (addr & 3) * 8;
    uint64_t v = emac_read32(opaque, addr & ~3, 4) >> shift;
    return size == 4 ? v : v & ((1u << (size * 8)) - 1);
}

static void emac_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Esp32P4EmacState *s = opaque;
    hwaddr a = addr & ~3;

    if (size < 4) {
        unsigned shift = (addr & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;
        val = (emac_stored(s, a) & ~mask) | ((val << shift) & mask);
    }
    emac_write32(opaque, a, val, 4);
}

static const MemoryRegionOps emac_ops = {
    .read = emac_read,
    .write = emac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* drivers read e.g. the MAC address with 16-bit accesses */
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static NetClientInfo emac_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = emac_can_receive,
    .receive = emac_receive,
};

static void emac_reset(DeviceState *dev)
{
    Esp32P4EmacState *s = ESP32P4_EMAC(dev);

    memset(s->mac, 0, sizeof(s->mac));
    s->mac[MAC_CONFIG / 4] = 0x00008000;
    emac_soft_reset(s);
    phy_reset(s);
}

static void emac_realize(DeviceState *dev, Error **errp)
{
    Esp32P4EmacState *s = ESP32P4_EMAC(dev);

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&emac_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static void emac_init(Object *obj)
{
    Esp32P4EmacState *s = ESP32P4_EMAC(obj);

    memory_region_init_io(&s->mmio, obj, &emac_ops, s, TYPE_ESP32P4_EMAC,
                          EMAC_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property emac_properties[] = {
    DEFINE_NIC_PROPERTIES(Esp32P4EmacState, conf),
};

static void emac_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = emac_realize;
    device_class_set_legacy_reset(dc, emac_reset);
    device_class_set_props(dc, emac_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo emac_info = {
    .name = TYPE_ESP32P4_EMAC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32P4EmacState),
    .instance_init = emac_init,
    .class_init = emac_class_init,
};

static void emac_register_types(void)
{
    type_register_static(&emac_info);
}

type_init(emac_register_types)
