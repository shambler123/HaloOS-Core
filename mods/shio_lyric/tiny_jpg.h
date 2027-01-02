/* SPDX-License-Identifier: MIT
 *
 * tiny_jpg.h — Zero-malloc streaming Baseline JPEG (SOF0) -> 104x104 RGB565 cover decoder
 * Supports 1-comp Grayscale and 3-comp YCbCr (4:4:4, 4:2:2, 4:2:0), DRI restart markers,
 * and center-square box-filtered downsampling for images up to 2048x2048.
 */
#ifndef TINY_JPG_H
#define TINY_JPG_H

#include <signal.h>
#include <stdint.h>
#include <string.h>

#define TJ_MAX_DIM  2048
#define TJ_COV_SZ   104

static volatile sig_atomic_t *g_tj_stop = NULL;

typedef struct {
    uint8_t  bits[16];
    uint8_t  vals[256];
    int32_t  maxcode[17];
    int32_t  valptr[17];
    uint16_t mincode[17];
    int      valid;
} tj_huff_t;

typedef struct {
    uint8_t id;
    uint8_t hs, vs;
    uint8_t qt_id;
    uint8_t dc_id, ac_id;
    int32_t dc_pred;
} tj_comp_t;

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         pos;
    uint32_t       bitbuf;
    int            bitcnt;
    int            eof;
    int            eof_pad;

    int            w, h;
    int            ncomp;
    int            max_h, max_v;
    int            rst_int;
    uint16_t       qt[4][64];
    int            qt_ok[4];
    tj_huff_t      hdc[4];
    tj_huff_t      hac[4];
    tj_comp_t      comp[3];
    int            scan_idx[3];
    int            scan_n;

    uint32_t       acc_r[TJ_COV_SZ * TJ_COV_SZ];
    uint32_t       acc_g[TJ_COV_SZ * TJ_COV_SZ];
    uint32_t       acc_b[TJ_COV_SZ * TJ_COV_SZ];
    uint32_t       acc_n[TJ_COV_SZ * TJ_COV_SZ];
    uint8_t        mcu_y[4][64];
    uint8_t        mcu_cb[4][64];
    uint8_t        mcu_cr[4][64];
} tj_dec_t;

static tj_dec_t g_tj;

static const uint8_t TJ_ZZ[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static inline uint8_t tj_clamp8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static void tj_build_huff(tj_huff_t *h) {
    int code = 0, p = 0;
    for (int l = 1; l <= 16; l++) {
        const int cnt = (int)h->bits[l - 1];
        if (cnt > 0) {
            h->valptr[l] = p;
            h->mincode[l] = (uint16_t)code;
            code += cnt;
            h->maxcode[l] = code - 1;
            p += cnt;
        } else {
            h->maxcode[l] = -1;
            h->valptr[l] = 0;
            h->mincode[l] = 0;
        }
        code <<= 1;
    }
    h->valid = 1;
}

static int tj_next_byte(tj_dec_t *d) {
    if (d->pos >= d->len) { d->eof = 1; return 0; }
    uint8_t b = d->buf[d->pos++];
    if (b == 0xFFu) {
        while (d->pos < d->len && d->buf[d->pos] == 0xFFu) d->pos++;
        if (d->pos >= d->len) { d->eof = 1; return 0; }
        uint8_t nxt = d->buf[d->pos++];
        if (nxt == 0x00u) return 0xFF;
        /* Marker inside entropy stream: rewind and signal pad zeros */
        d->pos -= 2u;
        d->eof = 1;
        return 0;
    }
    return (int)b;
}

static inline void tj_fill_bits(tj_dec_t *d, int n) {
    while (d->bitcnt < n) {
        int b = 0;
        if (d->eof) {
            if (d->eof_pad < 16) d->eof_pad++;
        } else {
            b = tj_next_byte(d);
        }
        d->bitbuf = (d->bitbuf << 8) | (uint32_t)(b & 0xFF);
        d->bitcnt += 8;
    }
}

static inline int tj_get_bits(tj_dec_t *d, int n) {
    if (n <= 0) return 0;
    tj_fill_bits(d, n);
    d->bitcnt -= n;
    return (int)((d->bitbuf >> d->bitcnt) & ((1u << n) - 1u));
}

static inline int tj_extend(int v, int n) {
    return (n > 0 && v < (1 << (n - 1))) ? (v - (1 << n) + 1) : v;
}

static int tj_decode_sym(tj_dec_t *d, const tj_huff_t *h) {
    if (!h->valid || d->eof_pad > 4) return -1;
    int code = 0;
    for (int l = 1; l <= 16; l++) {
        tj_fill_bits(d, 1);
        if (d->eof_pad > 4) return -1;
        d->bitcnt -= 1;
        code = (code << 1) | (int)((d->bitbuf >> d->bitcnt) & 1u);
        if (code <= h->maxcode[l]) {
            const int idx = h->valptr[l] + (code - (int)h->mincode[l]);
            return (idx >= 0 && idx < 256) ? (int)h->vals[idx] : -1;
        }
    }
    return -1;
}

/* Fast integer Loeffler 8x8 IDCT (scaled by 2^12) */
static void tj_idct_block(const int32_t in[64], uint8_t out[64]) {
    int32_t tmp[64];
    for (int i = 0; i < 8; i++) {
        const int32_t s0 = in[i + 0],  s1 = in[i + 8],  s2 = in[i + 16], s3 = in[i + 24];
        const int32_t s4 = in[i + 32], s5 = in[i + 40], s6 = in[i + 48], s7 = in[i + 56];
        if ((s1 | s2 | s3 | s4 | s5 | s6 | s7) == 0) {
            const int32_t dc = s0 * 4;
            tmp[i + 0] = tmp[i + 8] = tmp[i + 16] = tmp[i + 24] = dc;
            tmp[i + 32] = tmp[i + 40] = tmp[i + 48] = tmp[i + 56] = dc;
            continue;
        }
        int32_t p1 = (s2 + s6) * 2217;
        int32_t t2 = p1 + s6 * (-7567);
        int32_t t3 = p1 + s2 * 3135;
        int32_t t0 = (s0 + s4) * 4096;
        int32_t t1 = (s0 - s4) * 4096;
        int32_t x0 = t0 + t3 + 512;
        int32_t x3 = t0 - t3 + 512;
        int32_t x1 = t1 + t2 + 512;
        int32_t x2 = t1 - t2 + 512;

        t0 = s7; t1 = s5; t2 = s3; t3 = s1;
        p1 = t0 + t3;
        int32_t p2 = t1 + t2;
        int32_t p3 = t0 + t2;
        int32_t p4 = t1 + t3;
        int32_t p5 = (p3 + p4) * 4816;
        t0 *= 1223; t1 *= 8410; t2 *= 12586; t3 *= 6149;
        p1 *= (-3685); p2 *= (-10497); p3 *= (-8034); p4 *= (-1597);
        p3 += p5; p4 += p5;
        t0 += p1 + p3; t1 += p2 + p4; t2 += p2 + p3; t3 += p1 + p4;

        tmp[i + 0]  = (x0 + t3) >> 10;
        tmp[i + 56] = (x0 - t3) >> 10;
        tmp[i + 8]  = (x1 + t2) >> 10;
        tmp[i + 48] = (x1 - t2) >> 10;
        tmp[i + 16] = (x2 + t1) >> 10;
        tmp[i + 40] = (x2 - t1) >> 10;
        tmp[i + 24] = (x3 + t0) >> 10;
        tmp[i + 32] = (x3 - t0) >> 10;
    }

    for (int i = 0; i < 64; i += 8) {
        const int32_t s0 = tmp[i + 0], s1 = tmp[i + 1], s2 = tmp[i + 2], s3 = tmp[i + 3];
        const int32_t s4 = tmp[i + 4], s5 = tmp[i + 5], s6 = tmp[i + 6], s7 = tmp[i + 7];
        if ((s1 | s2 | s3 | s4 | s5 | s6 | s7) == 0) {
            const uint8_t dc = tj_clamp8(((s0 + 16) >> 5) + 128);
            out[i + 0] = out[i + 1] = out[i + 2] = out[i + 3] = dc;
            out[i + 4] = out[i + 5] = out[i + 6] = out[i + 7] = dc;
            continue;
        }
        int32_t p1 = (s2 + s6) * 2217;
        int32_t t2 = p1 + s6 * (-7567);
        int32_t t3 = p1 + s2 * 3135;
        int32_t t0 = (s0 + s4) * 4096;
        int32_t t1 = (s0 - s4) * 4096;
        int32_t x0 = t0 + t3 + 65536;
        int32_t x3 = t0 - t3 + 65536;
        int32_t x1 = t1 + t2 + 65536;
        int32_t x2 = t1 - t2 + 65536;

        t0 = s7; t1 = s5; t2 = s3; t3 = s1;
        p1 = t0 + t3;
        int32_t p2 = t1 + t2;
        int32_t p3 = t0 + t2;
        int32_t p4 = t1 + t3;
        int32_t p5 = (p3 + p4) * 4816;
        t0 *= 1223; t1 *= 8410; t2 *= 12586; t3 *= 6149;
        p1 *= (-3685); p2 *= (-10497); p3 *= (-8034); p4 *= (-1597);
        p3 += p5; p4 += p5;
        t0 += p1 + p3; t1 += p2 + p4; t2 += p2 + p3; t3 += p1 + p4;

        out[i + 0] = tj_clamp8(((x0 + t3) >> 17) + 128);
        out[i + 7] = tj_clamp8(((x0 - t3) >> 17) + 128);
        out[i + 1] = tj_clamp8(((x1 + t2) >> 17) + 128);
        out[i + 6] = tj_clamp8(((x1 - t2) >> 17) + 128);
        out[i + 2] = tj_clamp8(((x2 + t1) >> 17) + 128);
        out[i + 5] = tj_clamp8(((x2 - t1) >> 17) + 128);
        out[i + 3] = tj_clamp8(((x3 + t0) >> 17) + 128);
        out[i + 4] = tj_clamp8(((x3 - t0) >> 17) + 128);
    }
}

static int tj_decode_block(tj_dec_t *d, tj_comp_t *c, uint8_t out[64]) {
    int32_t coef[64];
    memset(coef, 0, sizeof(coef));
    const uint16_t *qt = d->qt[c->qt_id & 3u];
    const int s = tj_decode_sym(d, &d->hdc[c->dc_id & 3u]);
    if (s < 0 || s > 11) return 0;
    const int diff = tj_extend(tj_get_bits(d, s), s);
    if (d->eof_pad > 4) return 0;
    c->dc_pred += diff;
    if (c->dc_pred < -32768) c->dc_pred = -32768;
    else if (c->dc_pred > 32767) c->dc_pred = 32767;
    coef[0] = c->dc_pred * (int32_t)qt[0];

    int k = 1;
    while (k < 64) {
        const int rs = tj_decode_sym(d, &d->hac[c->ac_id & 3u]);
        if (rs < 0) return 0;
        if (rs == 0) break;
        const int run = rs >> 4;
        const int sz  = rs & 0x0F;
        if (sz == 0) {
            if (run == 15) { k += 16; continue; }
            break;
        }
        if (sz > 10) return 0;
        k += run;
        if (k >= 64) break;
        const int val = tj_extend(tj_get_bits(d, sz), sz);
        if (d->eof_pad > 4) return 0;
        coef[TJ_ZZ[k]] = val * (int32_t)qt[k];
        k++;
    }
    tj_idct_block(coef, out);
    return 1;
}

static inline uint8_t tj_sample_plane(const uint8_t blk[4][64], int hs, int vs, int max_h, int max_v, int lx, int ly) {
    const int sx = (hs == max_h) ? lx : (lx >> 1);
    const int sy = (vs == max_v) ? ly : (ly >> 1);
    const int bi = (sy >> 3) * hs + (sx >> 3);
    return blk[bi & 3][((sy & 7) << 3) | (sx & 7)];
}

static int tj_decode_to_rgb565_104(const uint8_t *jpg, size_t len, uint8_t out_rgb565[TJ_COV_SZ * TJ_COV_SZ * 2]) {
    if (!jpg || len < 32u || jpg[0] != 0xFFu || jpg[1] != 0xD8u) return 0;
    tj_dec_t *d = &g_tj;
    memset(d, 0, sizeof(*d));
    d->buf = jpg;
    d->len = len;
    d->pos = 2u;

    int found_sos = 0;
    while (d->pos + 4u <= d->len) {
        while (d->pos < d->len && d->buf[d->pos] != 0xFFu) d->pos++;
        while (d->pos < d->len && d->buf[d->pos] == 0xFFu) d->pos++;
        if (d->pos >= d->len) break;
        const uint8_t m = d->buf[d->pos++];
        if (m == 0xD9u) break;
        if (m == 0x01u || (m >= 0xD0u && m <= 0xD7u)) continue;
        if (d->pos + 2u > d->len) break;
        const size_t seg_len = ((size_t)d->buf[d->pos] << 8) | (size_t)d->buf[d->pos + 1u];
        if (seg_len < 2u || d->pos + seg_len > d->len) return 0;
        const uint8_t *p = d->buf + d->pos + 2u;
        const size_t plen = seg_len - 2u;
        d->pos += seg_len;

        if (m == 0xDBu) { /* DQT */
            size_t q = 0;
            while (q < plen) {
                const uint8_t pq_tq = p[q++];
                const int pq = pq_tq >> 4, tq = pq_tq & 0x0F;
                if (pq != 0 || tq > 3 || q + 64u > plen) return 0;
                for (int i = 0; i < 64; i++) d->qt[tq][i] = p[q++];
                d->qt_ok[tq] = 1;
            }
        } else if (m == 0xC4u) { /* DHT */
            size_t q = 0;
            while (q + 17u <= plen) {
                const uint8_t tc_th = p[q++];
                const int tc = tc_th >> 4, th = tc_th & 0x0F;
                if (tc > 1 || th > 3) return 0;
                tj_huff_t *h = tc ? &d->hac[th] : &d->hdc[th];
                int total = 0;
                for (int i = 0; i < 16; i++) { h->bits[i] = p[q++]; total += h->bits[i]; }
                if (total > 256 || q + (size_t)total > plen) return 0;
                memcpy(h->vals, p + q, (size_t)total);
                q += (size_t)total;
                tj_build_huff(h);
            }
        } else if (m == 0xDDu) { /* DRI */
            if (plen >= 2u) d->rst_int = ((int)p[0] << 8) | (int)p[1];
        } else if (m == 0xC0u) { /* SOF0 Baseline only */
            if (plen < 6u || p[0] != 8u) return 0;
            d->h = ((int)p[1] << 8) | (int)p[2];
            d->w = ((int)p[3] << 8) | (int)p[4];
            d->ncomp = p[5];
            if (d->w < 8 || d->h < 8 || d->w > TJ_MAX_DIM || d->h > TJ_MAX_DIM) return 0;
            if ((d->ncomp != 1 && d->ncomp != 3) || plen < (size_t)(6 + d->ncomp * 3)) return 0;
            d->max_h = 1; d->max_v = 1;
            for (int i = 0; i < d->ncomp; i++) {
                d->comp[i].id = p[6 + i * 3];
                d->comp[i].hs = p[7 + i * 3] >> 4;
                d->comp[i].vs = p[7 + i * 3] & 0x0F;
                d->comp[i].qt_id = p[8 + i * 3];
                if (d->comp[i].hs < 1 || d->comp[i].hs > 2 || d->comp[i].vs < 1 || d->comp[i].vs > 2) return 0;
                if (d->comp[i].qt_id > 3) return 0;
                if (d->comp[i].hs > d->max_h) d->max_h = d->comp[i].hs;
                if (d->comp[i].vs > d->max_v) d->max_v = d->comp[i].vs;
            }
        } else if (m == 0xC2u) { /* Progressive not supported */
            return 0;
        } else if (m == 0xDAu) { /* SOS */
            if (d->w <= 0 || plen < 1u) return 0;
            d->scan_n = p[0];
            if (d->scan_n != d->ncomp || plen < (size_t)(1 + d->scan_n * 2 + 3)) return 0;
            for (int i = 0; i < d->scan_n; i++) {
                const uint8_t cid = p[1 + i * 2];
                const uint8_t td_ta = p[2 + i * 2];
                int ci = -1;
                for (int j = 0; j < d->ncomp; j++) {
                    if (d->comp[j].id == cid) { ci = j; break; }
                }
                if (ci < 0) return 0;
                d->comp[ci].dc_id = td_ta >> 4;
                d->comp[ci].ac_id = td_ta & 0x0F;
                if (d->comp[ci].dc_id > 3 || d->comp[ci].ac_id > 3) return 0;
                if (!d->qt_ok[d->comp[ci].qt_id]) return 0;
                d->scan_idx[i] = ci;
            }
            found_sos = 1;
            break;
        }
    }
    if (!found_sos) return 0;

    const int mcu_w = d->max_h * 8;
    const int mcu_h = d->max_v * 8;
    const int mcus_x = (d->w + mcu_w - 1) / mcu_w;
    const int mcus_y = (d->h + mcu_h - 1) / mcu_h;
    const int side = (d->w < d->h) ? d->w : d->h;
    const int crop_x0 = (d->w - side) / 2;
    const int crop_y0 = (d->h - side) / 2;
    int rst_left = d->rst_int;

    for (int my = 0; my < mcus_y; my++) {
        if (g_tj_stop && *g_tj_stop) return 0;
        for (int mx = 0; mx < mcus_x; mx++) {
            for (int si = 0; si < d->scan_n; si++) {
                const int ci = d->scan_idx[si];
                tj_comp_t *c = &d->comp[ci];
                uint8_t (*dst)[64] = (ci == 0) ? d->mcu_y : ((ci == 1) ? d->mcu_cb : d->mcu_cr);
                const int nb = (int)c->hs * (int)c->vs;
                for (int b = 0; b < nb; b++) {
                    if (!tj_decode_block(d, c, dst[b])) return 0;
                }
            }

            const int base_x = mx * mcu_w;
            const int base_y = my * mcu_h;
            if (base_x + mcu_w > crop_x0 && base_x < crop_x0 + side &&
                base_y + mcu_h > crop_y0 && base_y < crop_y0 + side) {
                for (int ly = 0; ly < mcu_h; ly++) {
                    const int py = base_y + ly;
                    if (py < crop_y0 || py >= crop_y0 + side || py >= d->h) continue;
                    const int dy0 = ((py - crop_y0) * TJ_COV_SZ) / side;
                    int dy1 = ((py - crop_y0 + 1) * TJ_COV_SZ) / side;
                    if (dy1 <= dy0) dy1 = dy0 + 1;
                    if (dy1 > TJ_COV_SZ) dy1 = TJ_COV_SZ;
                    for (int lx = 0; lx < mcu_w; lx++) {
                        const int px = base_x + lx;
                        if (px < crop_x0 || px >= crop_x0 + side || px >= d->w) continue;
                        const int dx0 = ((px - crop_x0) * TJ_COV_SZ) / side;
                        int dx1 = ((px - crop_x0 + 1) * TJ_COV_SZ) / side;
                        if (dx1 <= dx0) dx1 = dx0 + 1;
                        if (dx1 > TJ_COV_SZ) dx1 = TJ_COV_SZ;

                        const int yv = (int)tj_sample_plane(d->mcu_y, d->comp[0].hs, d->comp[0].vs, d->max_h, d->max_v, lx, ly);
                        uint8_t rv, gv, bv;
                        if (d->ncomp == 1) {
                            rv = gv = bv = (uint8_t)yv;
                        } else {
                            const int cb = (int)tj_sample_plane(d->mcu_cb, d->comp[1].hs, d->comp[1].vs, d->max_h, d->max_v, lx, ly) - 128;
                            const int cr = (int)tj_sample_plane(d->mcu_cr, d->comp[2].hs, d->comp[2].vs, d->max_h, d->max_v, lx, ly) - 128;
                            rv = tj_clamp8(yv + ((91881 * cr + 32768) >> 16));
                            gv = tj_clamp8(yv - ((22554 * cb + 46802 * cr + 32768) >> 16));
                            bv = tj_clamp8(yv + ((116130 * cb + 32768) >> 16));
                        }
                        for (int dy = dy0; dy < dy1; dy++) {
                            const int row = dy * TJ_COV_SZ;
                            for (int dx = dx0; dx < dx1; dx++) {
                                const int idx = row + dx;
                                d->acc_r[idx] += rv;
                                d->acc_g[idx] += gv;
                                d->acc_b[idx] += bv;
                                d->acc_n[idx] += 1u;
                            }
                        }
                    }
                }
            }

            if (d->rst_int > 0 && --rst_left == 0) {
                rst_left = d->rst_int;
                d->bitbuf = 0u;
                d->bitcnt = 0;
                d->eof = 0;
                d->eof_pad = 0;
                d->comp[0].dc_pred = 0;
                d->comp[1].dc_pred = 0;
                d->comp[2].dc_pred = 0;
                while (d->pos + 1u < d->len && d->buf[d->pos] != 0xFFu) d->pos++;
                while (d->pos + 1u < d->len && d->buf[d->pos] == 0xFFu) d->pos++;
                if (d->pos < d->len && d->buf[d->pos] >= 0xD0u && d->buf[d->pos] <= 0xD7u) d->pos++;
            }
        }
    }

    for (int i = 0; i < TJ_COV_SZ * TJ_COV_SZ; i++) {
        const uint32_t n = d->acc_n[i];
        const uint32_t r = n ? (d->acc_r[i] / n) : 0u;
        const uint32_t g = n ? (d->acc_g[i] / n) : 0u;
        const uint32_t b = n ? (d->acc_b[i] / n) : 0u;
        const uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        out_rgb565[i * 2] = (uint8_t)(v & 0xFFu);
        out_rgb565[i * 2 + 1] = (uint8_t)(v >> 8);
    }
    return 1;
}

#endif /* TINY_JPG_H */
