/*
 * Espressif ESP32-P4 "PIE" SIMD extension: state and decoder entry.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TARGET_RISCV_ESP_PIE_H
#define TARGET_RISCV_ESP_PIE_H

/* EXT_ILL CSR (0x7f0) reason: a PIE instruction while the unit is off */
#define ESP_PIE_EXT_ILL_RSN     (1u << 2)

typedef struct EspPieState {
    uint8_t q[8][16];           /* Q0..Q7 */
    int64_t xacc;               /* 40-bit accumulator */
    uint8_t qacc[4][16];        /* QACC_L/H halves, saved and restored only */
    uint8_t ua_state[16];       /* unaligned-load state, saved and restored */
    uint32_t cfg, sar, sar_bytes, fft_bit_width;
} EspPieState;

/* Is this 32-bit instruction one of the implemented PIE instructions? */
bool esp_pie_match(uint32_t insn);

#endif
