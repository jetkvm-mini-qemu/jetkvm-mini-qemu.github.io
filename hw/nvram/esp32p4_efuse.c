/*
 * ESP32-P4 eFuse emulation
 *
 * The block read registers (BLK0..BLK10, 0x2C..0x178) and the control
 * registers up to EFUSE_RD_TIM_CONF (0x1EC) match the shared esp_efuse model,
 * verified against IDF components/soc/esp32p4/register/hw_ver3/soc/efuse_reg.h.
 * The write-timing registers above that are shifted by one word on the P4, but
 * they are configuration-only and never gate boot, so this stays a wrapper.
 *
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co. Ltd.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/nvram/esp32p4_efuse.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"

static void esp32p4_efuse_realize(DeviceState *dev, Error **errp)
{
    ESP32P4EfuseClass *p4_class = ESP32P4_EFUSE_GET_CLASS(dev);
    ESPEfuseState *s = ESP_EFUSE(dev);

    p4_class->parent_realize(dev, errp);

    if (s->blk == NULL) {
        assert(s->mirror != NULL);

        const uint32_t major = ESP32P4_EFUSE_WAFER_VERSION_MAJOR;
        uint32_t mac_sys_2 = 0;

        mac_sys_2 = FIELD_DP32(mac_sys_2, EFUSE_P4_RD_MAC_SYS_2,
                               WAFER_VER_MINOR,
                               ESP32P4_EFUSE_WAFER_VERSION_MINOR);
        mac_sys_2 = FIELD_DP32(mac_sys_2, EFUSE_P4_RD_MAC_SYS_2,
                               WAFER_VER_MAJOR_LO, major & 0x3);
        mac_sys_2 = FIELD_DP32(mac_sys_2, EFUSE_P4_RD_MAC_SYS_2,
                               WAFER_VER_MAJOR_HI, (major >> 2) & 0x1);

        s->efuses.blocks.rd_mac_spi_sys_2 = mac_sys_2;
        s->efuses_internal.blocks.rd_mac_spi_sys_2 = mac_sys_2;

        /* Factory MAC, stored most significant byte last */
        const uint8_t *m = ESP32P4_EFUSE(dev)->mac.a;
        const uint32_t mac0 = m[5] | m[4] << 8 | m[3] << 16 | (uint32_t)m[2] << 24;
        const uint32_t mac1 = m[1] | m[0] << 8;
        s->efuses.blocks.rd_mac_spi_sys_0 = mac0;
        s->efuses_internal.blocks.rd_mac_spi_sys_0 = mac0;
        s->efuses.blocks.rd_mac_spi_sys_1 |= mac1;
        s->efuses_internal.blocks.rd_mac_spi_sys_1 |= mac1;

        memcpy(s->mirror, &s->efuses.blocks, sizeof(ESPEfuseBlocks));
    }
}

/*
 * Factory (base) MAC used without an eFuse file. The default is QEMU's usual
 * NIC address; firmwares derive their interface MACs from it.
 */
static const Property esp32p4_efuse_properties[] = {
    DEFINE_PROP_MACADDR("mac", ESP32P4EfuseState, mac),
};

static void esp32p4_efuse_init(Object *obj)
{
    static const uint8_t def[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(ESP32P4_EFUSE(obj)->mac.a, def, 6);
}

static void esp32p4_efuse_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ESP32P4EfuseClass *p4_efuse = ESP32P4_EFUSE_CLASS(klass);

    device_class_set_props(dc, esp32p4_efuse_properties);

    device_class_set_parent_realize(dc, esp32p4_efuse_realize,
                                    &p4_efuse->parent_realize);
}

static const TypeInfo esp32p4_efuse_info = {
    .name = TYPE_ESP32P4_EFUSE,
    .parent = TYPE_ESP32C3_EFUSE,
    .instance_size = sizeof(ESP32P4EfuseState),
    .instance_init = esp32p4_efuse_init,
    .class_init = esp32p4_efuse_class_init,
    .class_size = sizeof(ESP32P4EfuseClass),
};

static void esp32p4_efuse_register_types(void)
{
    type_register_static(&esp32p4_efuse_info);
}

type_init(esp32p4_efuse_register_types)
