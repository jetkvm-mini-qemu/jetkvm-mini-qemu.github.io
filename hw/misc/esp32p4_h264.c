/*
 * ESP32-P4 H.264 encoder and its dedicated DMA, functional model.
 *
 * No real motion estimation or transform: the model produces a valid,
 * *lossless* H.264 baseline (CAVLC) slice for whatever YUV frame the input
 * DMA descriptor points at:
 *   - each macroblock that an Intra16x16 prediction (vertical, horizontal,
 *     DC) reproduces exactly is coded as I16x16 with no residual (~1 byte),
 *   - any other macroblock is coded as I_PCM (raw samples, 384 bytes),
 *   - in P frames unchanged macroblocks are skipped, changed ones are coded
 *     as above. Coded macroblocks use QP 0, where deblocking is a no-op.
 * So flat or simple images encode compactly; a static image costs a few
 * bytes per P frame.
 *
 * The driver (esp_h264 hw) writes SPS/PPS and the slice header itself; the
 * last unaligned bytes/bits of the slice header are handed over in
 * SLICE_HEADER_BYTE0/1 and SLICE_HEADER_REMAIN, which the hardware emits
 * before the macroblock layer at the bitstream DMA address.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "qom/object.h"

#define TYPE_ESP32P4_H264 "esp32p4.h264"
OBJECT_DECLARE_SIMPLE_TYPE(Esp32P4H264State, ESP32P4_H264)

/* Core registers */
#define R_SYS_CTRL              0x000
#define   SYS_CTRL_FRAME_START  (1u << 0)
#define   SYS_CTRL_RST_PULSE    (1u << 3)
#define R_GOP_CONF              0x004
#define R_A_SYS_MB_RES          0x008
#define R_A_RC_CONF0            0x018
#define R_RC_STATUS0            0x0a0   /* frame MAD sum */
#define R_RC_STATUS1            0x0a4   /* frame encoded bits */
#define R_RC_STATUS2            0x0a8   /* frame QP sum */
#define R_SLICE_HEADER_REMAIN   0x0ac
#define R_SLICE_HEADER_BYTELEN  0x0b0
#define R_SLICE_HEADER_BYTE0    0x0b8
#define R_SLICE_HEADER_BYTE1    0x0bc
#define R_INT_RAW               0x0c0
#define R_INT_ST                0x0c4
#define R_INT_ENA               0x0c8
#define R_INT_CLR               0x0cc
#define R_SYS_STATUS            0x0dc
#define R_FRAME_CODE_LENGTH     0x0e0
#define R_DATE                  0x0f0
#define R_A_ORI_CONF            0x0f4

#define INTR_FRAME_DONE         (1u << 2)
#define INTR_BS_OVERFLOW        (1u << 4)

/* DMA registers: out channels at 0x100 * n, in channels at 0x500 + 0x100 * n */
#define DMA_OUT_LINK_ADDR(n)    (0x020 + 0x100 * (n))
#define DMA_OUT_STATE(n)        (0x024 + 0x100 * (n))
#define DMA_IN_LINK_ADDR(n)     (0x520 + 0x100 * (n))
#define DMA_IN_STATE(n)         (0x524 + 0x100 * (n))
#define DMA_IN5_STATE           0xa28

#define MB_SKIP   0
#define MB_I16    1
#define MB_PCM    2

struct Esp32P4H264State {
    SysBusDevice parent_obj;

    MemoryRegion core_mr;
    MemoryRegion dma_mr;
    qemu_irq irq;
    QEMUTimer *done_timer;

    uint32_t core[0x400 / 4];
    uint32_t dma[0x1000 / 4];

    uint32_t int_raw;
    uint32_t frame_counter;
    uint32_t last_frame_num;
    bool last_intra;
    uint32_t coded_len;
    uint32_t rc_bits, rc_mad, rc_qpsum;

    /* Current and previous frame planes (padded to whole macroblocks) */
    uint8_t *y, *u, *v;         /* source */
    uint8_t *ry, *ru, *rv;      /* reconstruction (decoder reference) */
    uint32_t pw, ph;            /* padded luma size */
    bool rec_valid;

    uint32_t frames, bytes_total;
    bool inexact_reported;
};

/* ---------- bit writer ---------- */

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    uint32_t acc;
    int nbits;
    bool overflow;
} BitW;

static void bw_byte(BitW *b, uint8_t v)
{
    if (b->len < b->cap) {
        b->buf[b->len++] = v;
    } else {
        b->overflow = true;
    }
}

static void bw_put(BitW *b, uint32_t v, int n)
{
    while (n > 0) {
        int take = MIN(n, 8 - b->nbits);
        uint32_t bits = (v >> (n - take)) & ((1u << take) - 1);
        b->acc = (b->acc << take) | bits;
        b->nbits += take;
        n -= take;
        if (b->nbits == 8) {
            bw_byte(b, b->acc);
            b->acc = 0;
            b->nbits = 0;
        }
    }
}

static void bw_ue(BitW *b, uint32_t v)
{
    uint32_t x = v + 1;
    int len = 32 - __builtin_clz(x);
    bw_put(b, 0, len - 1);
    bw_put(b, x, len);
}

static void bw_se(BitW *b, int32_t v)
{
    bw_ue(b, v <= 0 ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1));
}

static void bw_align_zero(BitW *b)
{
    if (b->nbits) {
        bw_put(b, 0, 8 - b->nbits);
    }
}

static void bw_trailing(BitW *b)
{
    bw_put(b, 1, 1);
    bw_align_zero(b);
}

/* ---------- frame input ---------- */

static void h264_load_frame(Esp32P4H264State *s, uint32_t src, uint32_t w,
                            uint32_t h, uint32_t color_space)
{
    uint32_t pw = s->pw, ph = s->ph, cw = pw / 2;
    size_t line_len;
    g_autofree uint8_t *frame = NULL;

    /* 4: YUV420 packed O_UYY_E_VYY (line 0: U Y Y, line 1: V Y Y),
     * 3: YUV422 packed (Y U Y V), 5: GRAY; others are treated as GRAY. */
    if (color_space == 4) {
        line_len = (w + 1) / 2 * 3;     /* U Y Y per pixel pair */
    } else if (color_space == 3) {
        line_len = w * 2;
    } else {
        line_len = w;
    }
    /* the whole picture in one access: per-line or per-byte DMA reads
     * cost far more than the conversion */
    frame = g_malloc((size_t)h * line_len);
    dma_memory_read(&address_space_memory, src, frame, (size_t)h * line_len,
                    MEMTXATTRS_UNSPECIFIED);
    memset(s->u, 128, cw * (ph / 2));
    memset(s->v, 128, cw * (ph / 2));

    for (uint32_t row = 0; row < ph; row++) {
        uint32_t sr = MIN(row, h - 1);
        const uint8_t *line = frame + (size_t)sr * line_len;
        uint8_t *yl = s->y + row * pw;
        uint32_t full = MIN(pw, w);     /* columns inside the source */

        if (color_space == 4) {
            for (uint32_t x = 0; x < full; x++) {
                yl[x] = line[(x / 2) * 3 + 1 + (x & 1)];
            }
        } else if (color_space == 3) {
            for (uint32_t x = 0; x < full; x++) {
                yl[x] = line[x * 2];
            }
        } else {
            memcpy(yl, line, full);
        }
        if (full < pw) {
            memset(yl + full, yl[full - 1], pw - full);
        }
        if (row & 1) {
            continue;
        }
        /* chroma of the 2x2 block starting on this row */
        uint8_t *ul = s->u + (row / 2) * cw, *vl = s->v + (row / 2) * cw;
        if (color_space == 4) {
            /* row pairs: even line carries U, odd line V */
            const uint8_t *next = frame + (size_t)MIN(sr + 1, h - 1) * line_len;
            const uint8_t *ulin = (sr & 1) ? next : line;
            const uint8_t *vlin = (sr & 1) ? line : next;
            for (uint32_t cx = 0; cx < cw; cx++) {
                uint32_t i = (MIN(cx * 2, w - 2) / 2) * 3;
                ul[cx] = ulin[i];
                vl[cx] = vlin[i];
            }
        } else if (color_space == 3) {
            for (uint32_t cx = 0; cx < cw; cx++) {
                uint32_t i = (MIN(cx * 2, w - 2) / 2) * 4;
                ul[cx] = line[i + 1];
                vl[cx] = line[i + 3];
            }
        }
    }
}

/* ---------- prediction (H.264 8.3.3 / 8.3.4) from the reconstruction ---------- */

/*
 * ry/ru/rv hold the reconstructed picture, i.e. what the decoder has. All
 * predictions are taken from it, so the stream stays consistent even when a
 * macroblock had to be coded lossily for lack of space.
 */
static void pred_luma(Esp32P4H264State *s, int mbx, int mby, int mode,
                      uint8_t out[256])
{
    const int W = s->pw;        /* signed: negative offsets reach neighbours */
    const uint8_t *r = s->ry + mby * 16 * W + mbx * 16;
    bool top = mby > 0, left = mbx > 0;

    if (mode == 0) {
        for (int i = 0; i < 16; i++) {
            memcpy(out + i * 16, r - W, 16);
        }
    } else if (mode == 1) {
        for (int i = 0; i < 16; i++) {
            memset(out + i * 16, r[i * W - 1], 16);
        }
    } else {
        uint32_t sum = 0;
        for (int k = 0; k < 16; k++) {
            sum += (top ? r[k - W] : 0) + (left ? r[k * W - 1] : 0);
        }
        int dc = top && left ? (sum + 16) >> 5 :
                 (top || left) ? (sum + 8) >> 4 : 128;
        memset(out, dc, 256);
    }
}

static void pred_chroma(const uint8_t *r, int W, bool top, bool left, int mode,
                        uint8_t out[64])
{
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            int pred;
            if (mode == 2) {                 /* vertical */
                pred = r[j - W];
            } else if (mode == 1) {          /* horizontal */
                pred = r[i * W - 1];
            } else {                         /* DC, per 4x4 block */
                int xo = j & 4, yo = i & 4;
                int st = 0, sl = 0;
                for (int k = 0; k < 4; k++) {
                    if (top) {
                        st += r[xo + k - W];
                    }
                    if (left) {
                        sl += r[(yo + k) * W - 1];
                    }
                }
                bool diag = (xo == 0 && yo == 0) || (xo == 4 && yo == 4);
                if (diag) {
                    pred = top && left ? (st + sl + 4) >> 3 :
                           left ? (sl + 2) >> 2 : top ? (st + 2) >> 2 : 128;
                } else if (xo == 4) {        /* top-right block */
                    pred = top ? (st + 2) >> 2 : left ? (sl + 2) >> 2 : 128;
                } else {                     /* bottom-left block */
                    pred = left ? (sl + 2) >> 2 : top ? (st + 2) >> 2 : 128;
                }
            }
            out[i * 8 + j] = pred;
        }
    }
}

static uint32_t sad(const uint8_t *src, int stride, const uint8_t *pred, int n)
{
    uint32_t d = 0;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            d += abs(src[i * stride + j] - pred[i * n + j]);
        }
    }
    return d;
}

static void put_block(uint8_t *dst, int stride, const uint8_t *src, int n)
{
    for (int i = 0; i < n; i++) {
        memcpy(dst + i * stride, src + i * n, n);
    }
}

/* Does the reconstruction differ from the source in this macroblock? */
static bool mb_inexact(Esp32P4H264State *s, int mbx, int mby)
{
    uint32_t W = s->pw, CW = s->pw / 2;
    for (int i = 0; i < 16; i++) {
        size_t o = (mby * 16 + i) * W + mbx * 16;
        if (memcmp(s->y + o, s->ry + o, 16)) {
            return true;
        }
    }
    for (int i = 0; i < 8; i++) {
        size_t o = (mby * 8 + i) * CW + mbx * 8;
        if (memcmp(s->u + o, s->ru + o, 8) || memcmp(s->v + o, s->rv + o, 8)) {
            return true;
        }
    }
    return false;
}

/* coeff_token for TotalCoeff = 0, TrailingOnes = 0 */
static void put_coeff_token_zero(BitW *b, int nc)
{
    if (nc < 2) {
        bw_put(b, 1, 1);
    } else if (nc < 4) {
        bw_put(b, 3, 2);
    } else if (nc < 8) {
        bw_put(b, 15, 4);
    } else {
        bw_put(b, 3, 6);        /* 0000 11 */
    }
}

static void put_pcm(Esp32P4H264State *s, BitW *b, int mbx, int mby)
{
    uint32_t W = s->pw, CW = s->pw / 2;

    bw_align_zero(b);
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) {
            bw_byte(b, s->y[(mby * 16 + i) * W + mbx * 16 + j]);
        }
    }
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            bw_byte(b, s->u[(mby * 8 + i) * CW + mbx * 8 + j]);
        }
    }
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            bw_byte(b, s->v[(mby * 8 + i) * CW + mbx * 8 + j]);
        }
    }
}

/*
 * Encode the macroblock layer of one slice (whole picture) within budget
 * bytes of RBSP, updating the reconstruction. Returns the number of
 * macroblocks that remain inexact (coded lossily).
 */
static int h264_encode_slice(Esp32P4H264State *s, BitW *b, int mbw, int mbh,
                             bool intra, int slice_qp, size_t budget)
{
    g_autofree uint8_t *type = g_malloc0(mbw * mbh);
    const int W = s->pw, CW = s->pw / 2;
    int qp_pred = slice_qp;
    uint32_t skip_run = 0;
    int inexact = 0;

    for (int mby = 0; mby < mbh; mby++) {
        for (int mbx = 0; mbx < mbw; mbx++) {
            int idx = mby * mbw + mbx;
            bool top = mby > 0, left = mbx > 0;

            if (!intra && s->rec_valid && !mb_inexact(s, mbx, mby)) {
                type[idx] = MB_SKIP;            /* P_Skip, mv 0: copy */
                skip_run++;
                continue;
            }
            if (!intra) {
                bw_ue(b, skip_run);
                skip_run = 0;
            }

            const uint8_t *sy = s->y + mby * 16 * W + mbx * 16;
            const uint8_t *su = s->u + mby * 8 * CW + mbx * 8;
            const uint8_t *sv = s->v + mby * 8 * CW + mbx * 8;
            uint8_t py[256], pu[64], pv[64], by[256], bu[64], bv[64];
            int lm = -1, cm = -1;
            uint32_t lbest = UINT32_MAX, cbest = UINT32_MAX;

            for (int m = 0; m < 3; m++) {       /* 0 V, 1 H, 2 DC */
                if ((m == 0 && !top) || (m == 1 && !left)) {
                    continue;
                }
                pred_luma(s, mbx, mby, m, py);
                uint32_t d = sad(sy, W, py, 16);
                if (d < lbest) {
                    lbest = d; lm = m;
                    memcpy(by, py, sizeof(by));
                }
            }
            static const int corder[] = { 0, 2, 1 };   /* DC, V, H */
            for (int k = 0; k < 3; k++) {
                int m = corder[k];
                if ((m == 2 && !top) || (m == 1 && !left)) {
                    continue;
                }
                pred_chroma(s->ru + mby * 8 * CW + mbx * 8, CW, top, left, m, pu);
                pred_chroma(s->rv + mby * 8 * CW + mbx * 8, CW, top, left, m, pv);
                uint32_t d = sad(su, CW, pu, 8) + sad(sv, CW, pv, 8);
                if (d < cbest) {
                    cbest = d; cm = m;
                    memcpy(bu, pu, sizeof(bu));
                    memcpy(bv, pv, sizeof(bv));
                }
            }

            int base = intra ? 0 : 5;
            size_t reserve = 4 * (size_t)(mbw * mbh - idx);
            bool exact = lbest == 0 && cbest == 0;
            if (!exact && b->len + 400 + reserve <= budget) {
                type[idx] = MB_PCM;
                bw_ue(b, base + 25);
                put_pcm(s, b, mbx, mby);
                qp_pred = 0;            /* QP of an I_PCM macroblock */
                for (int i = 0; i < 16; i++) {
                    memcpy(s->ry + (mby * 16 + i) * W + mbx * 16, sy + i * W, 16);
                }
                for (int i = 0; i < 8; i++) {
                    memcpy(s->ru + (mby * 8 + i) * CW + mbx * 8, su + i * CW, 8);
                    memcpy(s->rv + (mby * 8 + i) * CW + mbx * 8, sv + i * CW, 8);
                }
                continue;
            }
            /* Intra16x16, no residual: exact, or the closest prediction */
            if (!exact) {
                inexact++;
            }
            type[idx] = MB_I16;
            bw_ue(b, base + 1 + lm);    /* I_16x16_<lm>_0_0 */
            bw_ue(b, cm);               /* intra_chroma_pred_mode */
            int d = -qp_pred;           /* go to QP 0 (wraps mod 52) */
            if (d < -26) {
                d += 52;
            }
            bw_se(b, d);
            qp_pred = 0;
            /* Intra16x16DCLevel: no coefficients. nC from neighbours'
             * total_coeff: 16 for I_PCM, 0 otherwise. */
            int na = left ? (type[idx - 1] == MB_PCM ? 16 : 0) : -1;
            int nb = top ? (type[idx - mbw] == MB_PCM ? 16 : 0) : -1;
            int nc = na >= 0 && nb >= 0 ? (na + nb + 1) >> 1 :
                     na >= 0 ? na : nb >= 0 ? nb : 0;
            put_coeff_token_zero(b, nc);
            put_block(s->ry + mby * 16 * W + mbx * 16, W, by, 16);
            put_block(s->ru + mby * 8 * CW + mbx * 8, CW, bu, 8);
            put_block(s->rv + mby * 8 * CW + mbx * 8, CW, bv, 8);
        }
    }
    if (!intra && skip_run) {
        bw_ue(b, skip_run);
    }
    return inexact;
}

/* Copy RBSP to the guest with emulation prevention bytes */
static uint32_t h264_write_out(uint32_t dst, uint32_t cap, const uint8_t *rbsp,
                               size_t len, int zeros, bool *overflow)
{
    g_autofree uint8_t *out = g_malloc(len + len / 2 + 16);
    size_t o = 0;

    for (size_t i = 0; i < len; i++) {
        if (zeros >= 2 && rbsp[i] <= 3) {
            out[o++] = 3;
            zeros = 0;
        }
        out[o++] = rbsp[i];
        zeros = rbsp[i] ? 0 : zeros + 1;
    }
    if (o > cap) {
        *overflow = true;
        return o;
    }
    dma_memory_write(&address_space_memory, dst, out, o, MEMTXATTRS_UNSPECIFIED);
    return o;
}

/*
 * Debug: JETKVM_H264_DUMP=<file> appends each frame as Annex-B. The driver
 * puts the NAL start (SPS for IDR, slice otherwise) shortly before the
 * bitstream buffer and writes the slice start code (placeholder ff ff ff ff)
 * only after the frame is done, so restore it here.
 */
static void h264_dump(uint32_t bs, uint32_t len, bool intra)
{
    static FILE *f;
    static bool tried;
    uint8_t buf[640];
    uint32_t back = sizeof(buf) - 16;

    if (!tried) {
        const char *path = getenv("JETKVM_H264_DUMP");
        tried = true;
        f = path ? fopen(path, "wb") : NULL;
    }
    if (!f) {
        return;
    }
    dma_memory_read(&address_space_memory, bs - back, buf, back,
                    MEMTXATTRS_UNSPECIFIED);
    int start = -1;
    for (int i = back - 5; i >= 0 && start < 0; i--) {
        if (intra && !memcmp(buf + i, "\x00\x00\x00\x01\x67", 5)) {
            start = i;
        }
        if (!intra && !memcmp(buf + i, "\xff\xff\xff\xff", 4) &&
            (buf[i + 4] & 0x1f) == 1) {
            start = i;
        }
    }
    if (start < 0) {
        return;
    }
    for (uint32_t i = start; i + 4 <= back; i++) {
        if (!memcmp(buf + i, "\xff\xff\xff\xff", 4) &&
            ((buf[i + 4] & 0x1f) == 1 || (buf[i + 4] & 0x1f) == 5)) {
            memcpy(buf + i, "\x00\x00\x00\x01", 4);
        }
    }
    fwrite(buf + start, 1, back - start, f);
    g_autofree uint8_t *data = g_malloc(len);
    dma_memory_read(&address_space_memory, bs, data, len,
                    MEMTXATTRS_UNSPECIFIED);
    fwrite(data, 1, len, f);
    fflush(f);
}

static void h264_update_irq(Esp32P4H264State *s)
{
    qemu_set_irq(s->irq, !!(s->int_raw & s->core[R_INT_ENA / 4]));
}

static void h264_encode_frame(Esp32P4H264State *s)
{
    uint32_t mbres = s->core[R_A_SYS_MB_RES / 4];
    int mbh = mbres & 0x7f, mbw = (mbres >> 7) & 0x7f;
    uint32_t gop = (s->core[R_GOP_CONF / 4] >> 1) & 0xff;
    int qp = s->core[R_A_RC_CONF0 / 4] & 0x3f;
    uint32_t cs = s->core[R_A_ORI_CONF / 4] & 7;
    bool intra = gop == 0 || (s->frame_counter % gop) == 0;
    uint32_t yuv_dsc[4], bs_dsc[4];

    s->last_frame_num = gop ? s->frame_counter % gop : 0;
    s->last_intra = intra;
    s->frame_counter++;

    dma_memory_read(&address_space_memory, s->dma[DMA_OUT_LINK_ADDR(0) / 4],
                    yuv_dsc, sizeof(yuv_dsc), MEMTXATTRS_UNSPECIFIED);
    dma_memory_read(&address_space_memory, s->dma[DMA_IN_LINK_ADDR(4) / 4],
                    bs_dsc, sizeof(bs_dsc), MEMTXATTRS_UNSPECIFIED);
    uint32_t src = yuv_dsc[2];
    uint32_t va = yuv_dsc[1] & 0x3fff, ha = (yuv_dsc[1] >> 14) & 0x7fff;
    uint32_t bs = bs_dsc[2];
    uint32_t bs_cap = ((bs_dsc[1] & 0x3fff) << 14) | (bs_dsc[0] & 0x3fff);

    if (!mbw || !mbh || ha < 2 || va < 2 || !src || !bs) {
        qemu_log_mask(LOG_GUEST_ERROR, "esp32p4.h264: bad setup mb=%dx%d "
                      "pic=%ux%u src=0x%x bs=0x%x\n", mbw, mbh, ha, va, src, bs);
        s->coded_len = 0;
        s->int_raw |= INTR_BS_OVERFLOW;
        return;
    }
    if (s->pw != mbw * 16u || s->ph != mbh * 16u) {
        size_t ys = mbw * 16 * mbh * 16, cs2 = ys / 4;
        g_free(s->y); g_free(s->u); g_free(s->v);
        g_free(s->ry); g_free(s->ru); g_free(s->rv);
        s->y = g_malloc(ys); s->ry = g_malloc0(ys);
        s->u = g_malloc(cs2); s->ru = g_malloc0(cs2);
        s->v = g_malloc(cs2); s->rv = g_malloc0(cs2);
        s->pw = mbw * 16;
        s->ph = mbh * 16;
        s->rec_valid = false;
    }
    h264_load_frame(s, src, MIN(ha, s->pw), MIN(va, s->ph), cs);

    size_t cap = (size_t)mbw * mbh * 400 + 64;
    g_autofree uint8_t *rbsp = g_malloc(cap);
    BitW b = { .buf = rbsp, .cap = cap };

    /* Slice header tail handed over by the driver */
    uint64_t hdr = ((uint64_t)s->core[R_SLICE_HEADER_BYTE1 / 4] << 32) |
                   s->core[R_SLICE_HEADER_BYTE0 / 4];
    int nbytes = s->core[R_SLICE_HEADER_BYTELEN / 4] & 0xf;
    uint32_t remain = s->core[R_SLICE_HEADER_REMAIN / 4];
    int rbits = remain & 7;
    for (int i = 0; i < nbytes && i < 8; i++) {
        bw_put(&b, (hdr >> (56 - 8 * i)) & 0xff, 8);
    }
    if (rbits) {
        bw_put(&b, ((remain >> 3) & 0xff) >> (8 - rbits), rbits);
    }

    /* Keep room for emulation prevention bytes and the trailing bits */
    size_t budget = bs_cap > 4096 ? bs_cap - bs_cap / 16 - 1024 : bs_cap / 2;
    int inexact = h264_encode_slice(s, &b, mbw, mbh, intra, qp, budget);
    bw_trailing(&b);
    if (inexact && !s->inexact_reported) {
        qemu_log_mask(LOG_UNIMP, "esp32p4.h264: picture too detailed for one "
                      "frame (%d macroblocks approximated), refining over the "
                      "next frames\n", inexact);
        s->inexact_reported = true;
    }

    /* zero run state from the two bytes before the bitstream buffer */
    uint8_t before[2] = { 0xff, 0xff };
    dma_memory_read(&address_space_memory, bs - 2, before, 2,
                    MEMTXATTRS_UNSPECIFIED);
    int zeros = before[1] ? 0 : (before[0] ? 1 : 2);
    bool overflow = b.overflow;
    uint32_t len = overflow ? cap : h264_write_out(bs, bs_cap, rbsp, b.len,
                                                   zeros, &overflow);

    s->coded_len = len;
    s->rc_bits = len * 8;
    s->rc_qpsum = qp * mbw * mbh;
    s->rc_mad = mbw * mbh;
    if (overflow) {
        qemu_log_mask(LOG_GUEST_ERROR, "esp32p4.h264: frame %u (%s) needs %u "
                      "bytes, buffer %u: overflow\n", s->frames,
                      intra ? "I" : "P", len, bs_cap);
        s->int_raw |= INTR_BS_OVERFLOW;
        s->rec_valid = false;
        return;
    }
    h264_dump(bs, len, intra);
    s->frames++;
    s->bytes_total += len;
    s->rec_valid = true;
    s->int_raw |= INTR_FRAME_DONE;
}

static void h264_done_cb(void *opaque)
{
    Esp32P4H264State *s = opaque;
    h264_encode_frame(s);
    h264_update_irq(s);
}

/* ---------- MMIO ---------- */

static uint64_t h264_core_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4H264State *s = opaque;

    switch (addr) {
    case R_SYS_CTRL:
        return s->core[addr / 4] & ~(SYS_CTRL_FRAME_START | 2u | SYS_CTRL_RST_PULSE);
    case R_INT_RAW:
        return s->int_raw;
    case R_INT_ST:
        return s->int_raw & s->core[R_INT_ENA / 4];
    case R_SYS_STATUS:
        return (s->last_frame_num & 0x1ff) | (s->last_intra ? 1u << 10 : 0);
    case R_FRAME_CODE_LENGTH:
        return s->coded_len & 0xffffff;
    case R_RC_STATUS0:
        return s->rc_mad & 0x1fffff;
    case R_RC_STATUS1:
        return s->rc_bits & 0x7ffffff;
    case R_RC_STATUS2:
        return s->rc_qpsum & 0x7ffff;
    case R_DATE:
        return 0x2302200;
    default:
        return addr < sizeof(s->core) ? s->core[addr / 4] : 0;
    }
}

static void h264_core_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    Esp32P4H264State *s = opaque;

    switch (addr) {
    case R_SYS_CTRL:
        if (val & SYS_CTRL_RST_PULSE) {
            s->frame_counter = 0;
            timer_del(s->done_timer);
        }
        if (val & SYS_CTRL_FRAME_START) {
            /* Complete a little later, as the hardware would */
            timer_mod(s->done_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500000);
        }
        s->core[addr / 4] = val & ~(SYS_CTRL_FRAME_START | 2u | SYS_CTRL_RST_PULSE);
        break;
    case R_INT_CLR:
        s->int_raw &= ~val;
        h264_update_irq(s);
        break;
    case R_INT_ENA:
        s->core[addr / 4] = val;
        h264_update_irq(s);
        break;
    case R_INT_RAW:
    case R_INT_ST:
        break;
    default:
        if (addr < sizeof(s->core)) {
            s->core[addr / 4] = val;
        }
    }
}

static uint64_t h264_dma_read(void *opaque, hwaddr addr, unsigned size)
{
    Esp32P4H264State *s = opaque;
    uint32_t v = addr < sizeof(s->dma) ? s->dma[addr / 4] : 0;

    for (int n = 0; n < 5; n++) {
        if (addr == DMA_OUT_STATE(n)) {
            return v | (1u << 24);      /* out_reset_avail */
        }
        if (addr == DMA_IN_STATE(n)) {
            return v | (1u << 23);      /* in_reset_avail */
        }
    }
    if (addr == DMA_IN5_STATE) {
        return v | (1u << 3);
    }
    return v;
}

static void h264_dma_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Esp32P4H264State *s = opaque;
    if (addr < sizeof(s->dma)) {
        s->dma[addr / 4] = val;
    }
}

static const MemoryRegionOps h264_core_ops = {
    .read = h264_core_read,
    .write = h264_core_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps h264_dma_ops = {
    .read = h264_dma_read,
    .write = h264_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void h264_reset(DeviceState *dev)
{
    Esp32P4H264State *s = ESP32P4_H264(dev);

    memset(s->core, 0, sizeof(s->core));
    memset(s->dma, 0, sizeof(s->dma));
    s->core[R_A_ORI_CONF / 4] = 4;
    s->int_raw = 0;
    s->frame_counter = 0;
    s->rec_valid = false;
}

static void h264_init(Object *obj)
{
    Esp32P4H264State *s = ESP32P4_H264(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->core_mr, obj, &h264_core_ops, s,
                          "esp32p4.h264", 0x1000);
    memory_region_init_io(&s->dma_mr, obj, &h264_dma_ops, s,
                          "esp32p4.h264_dma", 0x1000);
    sysbus_init_mmio(sbd, &s->core_mr);
    sysbus_init_mmio(sbd, &s->dma_mr);
    sysbus_init_irq(sbd, &s->irq);
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, h264_done_cb, s);
}

static void h264_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_legacy_reset(dc, h264_reset);
}

static const TypeInfo h264_info = {
    .name = TYPE_ESP32P4_H264,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32P4H264State),
    .instance_init = h264_init,
    .class_init = h264_class_init,
};

static void h264_register_types(void)
{
    type_register_static(&h264_info);
}

type_init(h264_register_types)
