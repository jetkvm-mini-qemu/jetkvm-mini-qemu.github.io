/*
 * ESP32-P4 SD/MMC host controller (DesignWare MSHC): card interface.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_SD_ESP32P4_SDMMC_H
#define HW_SD_ESP32P4_SDMMC_H

#include "qom/object.h"

#define TYPE_ESP32P4_SDMMC "esp32p4.sdmmc"
OBJECT_DECLARE_SIMPLE_TYPE(Esp32P4SdmmcState, ESP32P4_SDMMC)

#define ESP32P4_SDMMC_SLOTS 2

/* A card on a slot: a model of an SD/SDIO device */
typedef struct Esp32P4SdmmcCard {
    /*
     * Run command @idx with argument @arg. Fill @resp (resp[0] for short
     * responses, resp[0..3] for long ones) and return true, or return
     * false for no response (the host reports a response timeout).
     */
    bool (*command)(void *opaque, uint8_t idx, uint32_t arg, uint32_t resp[4]);
    /* Data phase of the last command: card to host, then host to card */
    void (*read)(void *opaque, uint8_t *buf, size_t len);
    void (*write)(void *opaque, const uint8_t *buf, size_t len);
    void *opaque;
} Esp32P4SdmmcCard;

void esp32p4_sdmmc_attach(Esp32P4SdmmcState *s, int slot,
                          const Esp32P4SdmmcCard *card);
/* The card's interrupt line (SDIO DAT1), active high here */
void esp32p4_sdmmc_set_card_irq(Esp32P4SdmmcState *s, int slot, bool level);

#endif
