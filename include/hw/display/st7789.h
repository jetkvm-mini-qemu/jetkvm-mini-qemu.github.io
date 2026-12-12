/*
 * Sitronix ST7789 display controller with front-panel buttons.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_ST7789_H
#define HW_DISPLAY_ST7789_H

#include "qom/object.h"

#define TYPE_ST7789 "st7789"
OBJECT_DECLARE_SIMPLE_TYPE(St7789State, ST7789)

/* One SPI transaction: dc low = command byte(s), high = parameters/pixels */
void st7789_transfer(St7789State *s, bool dc, const uint8_t *data, size_t len);

#endif
