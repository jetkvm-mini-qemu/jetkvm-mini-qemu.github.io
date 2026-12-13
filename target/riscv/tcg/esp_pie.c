/*
 * Espressif ESP32-P4 "PIE" SIMD extension (Xespv 2.2): the subset that
 * ESP-IDF itself and its components use.
 *
 * Implemented: the 128-bit loads and stores of the Q registers (post-
 * incremented address register), the 16-bit multiply-accumulate into XACC
 * (with a parallel load), the XACC shift/saturate, zero, store and load,
 * the CFG/SAR/SAR_BYTES/FFT_BIT_WIDTH moves, and the QACC and UA_STATE
 * stores and loads that FreeRTOS uses to save and restore the unit.
 * That covers the Opus encoder's kernels and the context switch code in
 * the JetKVM Mini firmware.
 *
 * Encodings were taken from Espressif's binutils (assembler output for
 * every operand value). Base address and destination registers are 4-bit
 * fields naming x8..x15 and x24..x31. Loads and stores use the address as
 * given (the kernels slide over 16-bit samples, so it is not always 16-byte
 * aligned). The unit is off after reset: as on the chip, a PIE instruction
 * then raises an illegal instruction exception with the PIE reason (bit 2)
 * in the EXT_ILL CSR, so that FreeRTOS turns it on and saves the previous
 * owner's registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "esp_cpu.h"
#include "esp_pie.h"

enum {
    PIE_VLD_128_IP,
    PIE_VST_128_IP,
    PIE_VMULAS_S16_XACC,
    PIE_VMULAS_S16_XACC_LD_IP,
    PIE_SRS_S_XACC,
    PIE_ZERO_XACC,
    PIE_MOVX_R_CFG,
    PIE_MOVX_W_CFG,
    PIE_MOVX_R_SAR,
    PIE_MOVX_W_SAR,
    PIE_MOVX_R_SAR_BYTES,
    PIE_MOVX_W_SAR_BYTES,
    PIE_MOVX_R_FFT_BIT_WIDTH,
    PIE_MOVX_W_FFT_BIT_WIDTH,
    PIE_ST_QACC_L_L_128_IP,
    PIE_ST_QACC_L_H_128_IP,
    PIE_ST_QACC_H_L_128_IP,
    PIE_ST_QACC_H_H_128_IP,
    PIE_LD_QACC_L_L_128_IP,
    PIE_LD_QACC_L_H_128_IP,
    PIE_LD_QACC_H_L_128_IP,
    PIE_LD_QACC_H_H_128_IP,
    PIE_ST_UA_STATE_IP,
    PIE_LD_UA_STATE_IP,
    PIE_ST_U_XACC_IP,
    PIE_LD_XACC_IP,
};

typedef struct PieInsn {
    uint32_t match, mask;
    int id;
    const char *name;
} PieInsn;

static const PieInsn pie_insns[] = {
    { 0x0310001f, 0x83f8607f, PIE_VLD_128_IP, "esp.vld.128.ip" },
    { 0x8310001f, 0x83f8607f, PIE_VST_128_IP, "esp.vst.128.ip" },
    { 0x02a3a01b, 0x03ffffff, PIE_VMULAS_S16_XACC, "esp.vmulas.s16.xacc" },
    { 0x00e0601f, 0x03e060ff, PIE_VMULAS_S16_XACC_LD_IP, "esp.vmulas.s16.xacc.ld.ip" },
    { 0x9cf0201b, 0xfff8787f, PIE_SRS_S_XACC, "esp.srs.s.xacc" },
    { 0x0000001b, 0xffffffff, PIE_ZERO_XACC, "esp.zero.xacc" },
    { 0x8080201b, 0xfffff87f, PIE_MOVX_R_CFG, "esp.movx.r.cfg" },
    { 0x9080201b, 0xfff87fff, PIE_MOVX_W_CFG, "esp.movx.w.cfg" },
    { 0x80c0201b, 0xfffff87f, PIE_MOVX_R_SAR, "esp.movx.r.sar" },
    { 0x90c0201b, 0xfff87fff, PIE_MOVX_W_SAR, "esp.movx.w.sar" },
    { 0x88c0201b, 0xfffff87f, PIE_MOVX_R_SAR_BYTES, "esp.movx.r.sar.bytes" },
    { 0x98c0201b, 0xfff87fff, PIE_MOVX_W_SAR_BYTES, "esp.movx.w.sar.bytes" },
    { 0x8480201b, 0xfffff87f, PIE_MOVX_R_FFT_BIT_WIDTH, "esp.movx.r.fft.bit.width" },
    { 0x9480201b, 0xfff87fff, PIE_MOVX_W_FFT_BIT_WIDTH, "esp.movx.w.fft.bit.width" },
    { 0x1010001f, 0xfb1861ff, PIE_ST_QACC_L_L_128_IP, "esp.st.qacc.l.l.128.ip" },
    { 0x1000001f, 0xfb1861ff, PIE_ST_QACC_L_H_128_IP, "esp.st.qacc.l.h.128.ip" },
    { 0x1810001f, 0xfb1861ff, PIE_ST_QACC_H_L_128_IP, "esp.st.qacc.h.l.128.ip" },
    { 0x1800001f, 0xfb1861ff, PIE_ST_QACC_H_H_128_IP, "esp.st.qacc.h.h.128.ip" },
    { 0x0010001f, 0xfb1861ff, PIE_LD_QACC_L_L_128_IP, "esp.ld.qacc.l.l.128.ip" },
    { 0x0000001f, 0xfb1861ff, PIE_LD_QACC_L_H_128_IP, "esp.ld.qacc.l.h.128.ip" },
    { 0x0810001f, 0xfb1861ff, PIE_LD_QACC_H_L_128_IP, "esp.ld.qacc.h.l.128.ip" },
    { 0x0800001f, 0xfb1861ff, PIE_LD_QACC_H_H_128_IP, "esp.ld.qacc.h.h.128.ip" },
    { 0x1010011f, 0xf31863ff, PIE_ST_UA_STATE_IP, "esp.st.ua.state.ip" },
    { 0x0010011f, 0xf31863ff, PIE_LD_UA_STATE_IP, "esp.ld.ua.state.ip" },
    { 0x0010019f, 0xf31863ff, PIE_ST_U_XACC_IP, "esp.st.u.xacc.ip" },
    { 0x0010031f, 0xe31867ff, PIE_LD_XACC_IP, "esp.ld.xacc.ip" },
};

static const PieInsn *pie_find(uint32_t insn)
{
    for (size_t i = 0; i < ARRAY_SIZE(pie_insns); i++) {
        if ((insn & pie_insns[i].mask) == pie_insns[i].match) {
            return &pie_insns[i];
        }
    }
    return NULL;
}

bool esp_pie_match(uint32_t insn)
{
    return pie_find(insn) != NULL;
}

/* Operand fields */
static uint32_t bits(uint32_t insn, const int *pos, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        v |= ((insn >> pos[i]) & 1) << i;
    }
    return v;
}

static int32_t sbits(uint32_t insn, const int *pos, int n)
{
    return sextract32(bits(insn, pos, n), 0, n);
}

/* x8..x15, x24..x31: low three bits, then bit 4 of the register number */
static int pie_rs(uint32_t insn)
{
    return 8 | extract32(insn, 15, 3) | (extract32(insn, 18, 1) << 4);
}

static int pie_rd(uint32_t insn)
{
    return 8 | extract32(insn, 7, 3) | (extract32(insn, 10, 1) << 4);
}

static void pie_ld128(CPURISCVState *env, target_ulong a, uint8_t *dst,
                      uintptr_t ra)
{
    stq_le_p(dst, cpu_ldq_le_data_ra(env, a, ra));
    stq_le_p(dst + 8, cpu_ldq_le_data_ra(env, a + 8, ra));
}

static void pie_st128(CPURISCVState *env, target_ulong a, const uint8_t *src,
                      uintptr_t ra)
{
    cpu_stq_le_data_ra(env, a, ldq_le_p(src), ra);
    cpu_stq_le_data_ra(env, a + 8, ldq_le_p(src + 8), ra);
}

/* XACC is a 40-bit signed accumulator */
static int64_t xacc_wrap(int64_t v)
{
    return sextract64(v, 0, 40);
}

static void pie_mac_s16(EspPieState *p, int qx, int qy)
{
    int64_t sum = 0;
    for (int i = 0; i < 8; i++) {
        sum += (int64_t)(int16_t)lduw_le_p(&p->q[qx][2 * i]) *
               (int16_t)lduw_le_p(&p->q[qy][2 * i]);
    }
    p->xacc = xacc_wrap(p->xacc + sum);
}

void HELPER(esp_pie)(CPURISCVState *env, uint32_t insn)
{
    RISCVCPU *rcpu = env_archcpu(env);
    EspRISCVCPU *cpu = container_of(rcpu, EspRISCVCPU, parent_obj);
    EspPieState *p = &cpu->pie;
    const PieInsn *d = pie_find(insn);
    uintptr_t ra = GETPC();

    if (!d) {
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, ra);
    }
    if (!(cpu->pie_state & 3)) {
        /* off: FreeRTOS turns it on lazily, from this reason */
        cpu->ext_ill |= ESP_PIE_EXT_ILL_RSN;
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, ra);
    }

    static const int imm_v[] = { 7, 8, 9, 26, 27, 28, 29, 30 };
    static const int imm_mac[] = { 8, 9, 19, 20 };
    static const int imm_qacc[] = { 9, 10, 11, 12, 21, 22, 23, 26 };
    static const int imm_ua[] = { 10, 11, 12, 21, 22, 23, 26, 27 };
    static const int imm_ldx[] = { 11, 12, 21, 22, 23, 26, 27, 28 };
    const int qu = extract32(insn, 10, 3);
    const int qx = extract32(insn, 29, 3), qy = extract32(insn, 26, 3);
    const int rs = pie_rs(insn), rd = pie_rd(insn);
    target_ulong a = env->gpr[rs];
    int32_t inc = 0;

    switch (d->id) {
    case PIE_VLD_128_IP:
        pie_ld128(env, a, p->q[qu], ra);
        inc = sbits(insn, imm_v, 8) * 16;
        break;
    case PIE_VST_128_IP:
        pie_st128(env, a, p->q[qu], ra);
        inc = sbits(insn, imm_v, 8) * 16;
        break;
    case PIE_VMULAS_S16_XACC:
        pie_mac_s16(p, qx, qy);
        break;
    case PIE_VMULAS_S16_XACC_LD_IP: {
        uint8_t q[16];
        pie_ld128(env, a, q, ra);           /* fault before any change */
        pie_mac_s16(p, qx, qy);             /* with the old registers */
        memcpy(p->q[qu], q, 16);
        inc = sbits(insn, imm_mac, 4) * 16;
        break;
    }
    case PIE_SRS_S_XACC: {
        int sh = env->gpr[rs] & 0x3f;
        int64_t v = p->xacc;
        if (sh) {
            v = (v + ((int64_t)1 << (sh - 1))) >> sh;   /* round half up */
        }
        env->gpr[rd] = (int32_t)MIN(MAX(v, INT32_MIN), INT32_MAX);
        return;
    }
    case PIE_ZERO_XACC:
        p->xacc = 0;
        return;
    case PIE_MOVX_R_CFG:
        env->gpr[rd] = p->cfg;
        return;
    case PIE_MOVX_W_CFG:
        p->cfg = env->gpr[rs];
        return;
    case PIE_MOVX_R_SAR:
        env->gpr[rd] = p->sar;
        return;
    case PIE_MOVX_W_SAR:
        p->sar = env->gpr[rs] & 0x3f;
        return;
    case PIE_MOVX_R_SAR_BYTES:
        env->gpr[rd] = p->sar_bytes;
        return;
    case PIE_MOVX_W_SAR_BYTES:
        p->sar_bytes = env->gpr[rs] & 0xf;
        return;
    case PIE_MOVX_R_FFT_BIT_WIDTH:
        env->gpr[rd] = p->fft_bit_width;
        return;
    case PIE_MOVX_W_FFT_BIT_WIDTH:
        p->fft_bit_width = env->gpr[rs] & 0xf;
        return;
    case PIE_ST_QACC_L_L_128_IP: case PIE_ST_QACC_L_H_128_IP:
    case PIE_ST_QACC_H_L_128_IP: case PIE_ST_QACC_H_H_128_IP:
        pie_st128(env, a, p->qacc[d->id - PIE_ST_QACC_L_L_128_IP], ra);
        inc = sbits(insn, imm_qacc, 8) * 16;
        break;
    case PIE_LD_QACC_L_L_128_IP: case PIE_LD_QACC_L_H_128_IP:
    case PIE_LD_QACC_H_L_128_IP: case PIE_LD_QACC_H_H_128_IP:
        pie_ld128(env, a, p->qacc[d->id - PIE_LD_QACC_L_L_128_IP], ra);
        inc = sbits(insn, imm_qacc, 8) * 16;
        break;
    case PIE_ST_UA_STATE_IP:
        pie_st128(env, a, p->ua_state, ra);
        inc = sbits(insn, imm_ua, 8) * 16;
        break;
    case PIE_LD_UA_STATE_IP:
        pie_ld128(env, a, p->ua_state, ra);
        inc = sbits(insn, imm_ua, 8) * 16;
        break;
    case PIE_ST_U_XACC_IP:
        /* the 40 bits only: FreeRTOS keeps SAR state in the next bytes */
        cpu_stl_le_data_ra(env, a, (uint32_t)p->xacc, ra);
        cpu_stb_data_ra(env, a + 4, (uint8_t)(p->xacc >> 32), ra);
        inc = sbits(insn, imm_ua, 8) * 8;
        break;
    case PIE_LD_XACC_IP: {
        uint64_t lo = cpu_ldl_le_data_ra(env, a, ra);
        uint64_t hi = cpu_ldub_data_ra(env, a + 4, ra);
        p->xacc = xacc_wrap(lo | hi << 32);
        inc = sbits(insn, imm_ldx, 8) * 8;
        break;
    }
    default:
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, ra);
    }
    env->gpr[rs] = a + inc;
}
