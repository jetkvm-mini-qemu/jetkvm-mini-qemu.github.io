/*
 * ESP32-P4 USB OTG (device mode) with a built-in host: decoded HID input.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_USB_ESP32P4_USB_OTG_H
#define HW_USB_ESP32P4_USB_OTG_H

/* What the built-in USB host has received from the device's HID interfaces */
typedef struct Esp32P4UsbInput {
    bool connected;             /* enumerated, HID interfaces found */
    uint32_t generation;        /* changes on every update */
    uint32_t reports;           /* HID reports received */
    char text[1024];            /* characters typed (US layout) */
    uint32_t text_len;
    uint8_t modifiers;
    uint8_t keys[16];
    int nkeys;
    int32_t x, y;               /* pointer, 0..32767 */
    uint32_t buttons;
    bool speaker;               /* playing the test sound into USB audio */
} Esp32P4UsbInput;

/* NULL if the machine has no such controller */
const Esp32P4UsbInput *esp32p4_usb_host_get_input(void);

#endif
