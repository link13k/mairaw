/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: codec for Sony "compressed RAW" sensor data (TIFF compression 32767).
 *
 * Layout (public description, checked on real files): each row is a sequence of 16-byte blocks. A block holds
 * 16 pixels of the same CFA colour (every other pixel of a 32-pixel span; even blocks: even columns, odd blocks:
 * odd columns) as a 128-bit little-endian word:
 *   bits 0-10 max, 11-21 min, 22-25 index of the max, 26-29 index of the min, then 14 x 7-bit deltas for the
 *   other positions, in increasing index order. A pixel value is min + (delta << sh), sh chosen from max - min.
 *
 * The fields fill the 128 bits exactly, so coding the fields reproduces every byte: the codec is lossless by
 * construction, whatever the content. Pixel values are reconstructed only to build prediction contexts.
 *
 * Model (DERIVATIONS.md, section 8): min and range are predicted from the same-colour blocks on the left and two
 * rows above (median predictor); each delta is predicted in the pixel domain from the same-colour neighbours
 * (left, up, up-left, up-right: median predictor blended with the left / up-right mean) and mapped to the delta scale. Residuals are coded with an adaptive
 * binarisation (zero flag, sign, Elias-gamma exponent, first mantissa bit) and the binary range coder of rc.h,
 * with contexts from the local activity and the block's scale. The image is cut into 16 independent bands
 * (fixed number: the stream does not depend on the number of threads), coded in parallel. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include <string.h>
#include "plat.h"
#include "rc.h"
#include "craw.h"

#define NB 16
#define RA 4
#define RB 7

typedef struct { aprob z, s, e[14], m[14]; } sgm;   /* signed residual model */
typedef struct {
    sgm mn[8], rg[8], d[5][10];
    aprob ix[17][16], in[17][16];
} cmodel;

typedef struct { int mx, mn, imx, imn, d[14]; } blk;

static inline uint32_t getb(const uint8_t *p, int pos, int n) {
    uint32_t v = 0;
    for (int k = 0; k < n; k++) v |= (uint32_t)((p[(pos + k) >> 3] >> ((pos + k) & 7)) & 1) << k;
    return v;
}
static void blk_get(const uint8_t *p, blk *b) {
    uint64_t lo = 0, hi = 0;
    for (int i = 7; i >= 0; i--) { lo = (lo << 8) | p[i]; hi = (hi << 8) | p[8 + i]; }
    b->mx = (int)(lo & 0x7FF);
    b->mn = (int)((lo >> 11) & 0x7FF);
    b->imx = (int)((lo >> 22) & 15);
    b->imn = (int)((lo >> 26) & 15);
    for (int j = 0; j < 14; j++) {
        int pos = 30 + 7 * j;
        uint64_t v = pos >= 64 ? hi >> (pos - 64) : (lo >> pos) | (pos > 57 ? hi << (64 - pos) : 0);
        b->d[j] = (int)(v & 127);
    }
    (void)getb;
}
static void blk_put(uint8_t *p, const blk *b) {
    uint64_t lo = (uint64_t)(b->mx & 0x7FF) | ((uint64_t)(b->mn & 0x7FF) << 11) | ((uint64_t)(b->imx & 15) << 22) | ((uint64_t)(b->imn & 15) << 26);
    uint64_t hi = 0;
    for (int j = 0; j < 14; j++) {
        int pos = 30 + 7 * j;
        uint64_t v = (uint64_t)(b->d[j] & 127);
        if (pos >= 64) hi |= v << (pos - 64);
        else { lo |= v << pos; if (pos > 57) hi |= v >> (64 - pos); }
    }
    for (int i = 0; i < 8; i++) { p[i] = (uint8_t)(lo >> (8 * i)); p[8 + i] = (uint8_t)(hi >> (8 * i)); }
}

static inline int ilog2u(unsigned v) { int k = 0; while (v >>= 1) k++; return k; }
static inline int bucket(int a, int nmax) { int k = a <= 0 ? 0 : ilog2u((unsigned)a) + 1; return k < nmax ? k : nmax - 1; }
static inline int med3(int a, int b, int c) {
    int mx = a > b ? a : b, mn = a < b ? a : b;
    return c >= mx ? mn : c <= mn ? mx : a + b - c;
}

/* signed residual: encoder passes v, decoder gets it back */
static int code_s(rcoder *c, sgm *g, int v) {
    int enc = c->enc;
    unsigned a = enc ? (unsigned)(v < 0 ? -v : v) : 0;
    if (ap_code(c, &g->z, enc ? a == 0 : 0, RA, RB)) return 0;
    int neg = ap_code(c, &g->s, enc ? v < 0 : 0, RA, RB);
    int k = enc ? ilog2u(a) : 0, i;
    for (i = 0; i < 13; i++)
        if (!ap_code(c, &g->e[i], enc ? k > i : 0, RA, RB)) break;
    if (!enc) k = i;
    unsigned r = 1;
    for (int j = k - 1; j >= 0; j--) {
        int bit = enc ? (int)((a >> j) & 1) : 0;
        bit = j == k - 1 ? ap_code(c, &g->m[k], bit, RA, RB) : rc_bit(c, 32768, bit);
        r = (r << 1) | (unsigned)bit;
    }
    return neg ? -(int)r : (int)r;
}
static int code_idx(rcoder *c, aprob *t, int v) {   /* 4 bits, binary tree */
    int node = 1;
    for (int i = 3; i >= 0; i--) {
        int bit = ap_code(c, &t[node], c->enc ? (v >> i) & 1 : 0, RA, RB);
        node = (node << 1) | bit;
    }
    return node - 16;
}

/* codes (enc) or decodes rows [r0, r1) of the image; band = pointer to row r0 */
static int band_code(rcoder *c, uint8_t *band, int W, int r0, int r1, int ver) {
    int B = W / 16;
    cmodel *M = malloc(sizeof *M);
    uint16_t *rv = malloc(sizeof(uint16_t) * 3 * (size_t)W);
    int32_t *fm = malloc(sizeof(int32_t) * 3 * (size_t)B * 3);
    if (!M || !rv || !fm) { free(M); free(rv); free(fm); return -2; }
    int64_t perr[4][3];
    memset(perr, 0, sizeof perr);
    {   /* every adaptive probability starts at 1/2 */
        aprob *p = (aprob *)M;
        size_t n = sizeof *M / sizeof(aprob);
        for (size_t i = 0; i < n; i++) p[i] = AP_INIT;
    }
    for (int rr = r0; rr < r1; rr++) {
        int lr = rr - r0;                                  /* rows above the band are not used */
        uint16_t *cur = rv + (size_t)(lr % 3) * W, *up = rv + (size_t)((lr + 1) % 3) * W;
        int32_t *fc = fm + (size_t)(lr % 3) * B * 3, *fu = fm + (size_t)((lr + 1) % 3) * B * 3;
        int hu = lr >= 2, hd = lr >= 1 && ver >= 2;   /* version 1 streams (MaiRaw 0.3): same colour only */
        uint16_t *u1 = rv + (size_t)((lr + 2) % 3) * W;   /* row r - 1: the other CFA colours */
        uint8_t *row = band + (size_t)lr * W;
        for (int b = 0; b < B; b++) {
            blk k;
            if (c->enc) blk_get(row + 16 * b, &k);
            int hl = b >= 2;
            /* min */
            int mL = hl ? fc[3 * (b - 2)] : 0, mU = hu ? fu[3 * b] : mL, mUL = hu && hl ? fu[3 * (b - 2)] : mU;
            if (!hl) mL = mU;
            if (!hl && !hu) mL = mU = mUL = 0;
            int pmn = med3(mL, mU, mUL);
            int am = bucket((mL > mU ? mL - mU : mU - mL), 8);
            int e = code_s(c, &M->mn[am], c->enc ? k.mn - pmn : 0);
            if (!c->enc) k.mn = pmn + e;
            /* range */
            int gL = hl ? fc[3 * (b - 2) + 1] : 0, gU = hu ? fu[3 * b + 1] : gL, gUL = hu && hl ? fu[3 * (b - 2) + 1] : gU;
            if (!hl) gL = gU;
            if (!hl && !hu) gL = gU = gUL = 0;
            int prg = med3(gL, gU, gUL);
            int ag = bucket(prg, 8);
            e = code_s(c, &M->rg[ag], c->enc ? (k.mx - k.mn) - prg : 0);
            if (!c->enc) k.mx = k.mn + prg + e;
            int rg = k.mx - k.mn;
            int sh = 0;
            while (sh < 4 && rg >= (128 << sh)) sh++;
            /* positions of max and min */
            int cx = hl ? fc[3 * (b - 2) + 2] : 16;
            int ix = code_idx(c, M->ix[cx], c->enc ? k.imx : 0);
            if (!c->enc) k.imx = ix;
            int in = code_idx(c, M->in[k.imx], c->enc ? k.imn : 0);
            if (!c->enc) k.imn = in;
            fc[3 * b] = k.mn; fc[3 * b + 1] = rg; fc[3 * b + 2] = k.imx;
            /* pixels */
            int col0 = (b >> 1) * 32 + (b & 1);
            int mxv = k.mx > 2047 ? 2047 : k.mx < 0 ? 0 : k.mx, mnv = k.mn < 0 ? 0 : k.mn > 2047 ? 2047 : k.mn;
            cur[col0 + 2 * k.imx] = (uint16_t)mxv;
            cur[col0 + 2 * k.imn] = (uint16_t)mnv;
            int j = 0;
            for (int i = 0; i < 16; i++) {
                if (i == k.imx || i == k.imn) continue;
                int col = col0 + 2 * i;
                int left = col >= 2 ? cur[col - 2] : (hu ? up[col] : mnv);
                int u = hu ? up[col] : left, ul = hu && col >= 2 ? up[col - 2] : u;
                int ur = hu && col + 2 < W ? up[col + 2] : u;
                int p1 = (2 * med3(left, u, ul) + left + ur + 2) >> 2, p2 = p1, p3 = p1;
                if (hd) {
                    int dl = col >= 1 ? u1[col - 1] : u1[col + 1], dr = col + 1 < W ? u1[col + 1] : u1[col - 1];
                    p2 = (dl + dr + 1) >> 1;                               /* diagonal pair (same colour for greens) */
                    if (col >= 2) { p3 = left + u1[col] - u1[col - 2]; p3 = p3 < 0 ? 0 : p3 > 2047 ? 2047 : p3; }
                }
                int64_t *E = perr[((rr & 1) << 1) | (b & 1)];          /* running error per CFA position */
                int64_t w1 = ((int64_t)1 << 40) / ((E[0] + 64) * (E[0] + 64)), w2 = ((int64_t)1 << 40) / ((E[1] + 64) * (E[1] + 64)),
                        w3 = ((int64_t)1 << 40) / ((E[2] + 64) * (E[2] + 64)), ws = w1 + w2 + w3;
                int pred = ver >= 2 ? (int)((w1 * p1 + w2 * p2 + w3 * p3 + ws / 2) / ws) : p1;
                if (pred < mnv) pred = mnv;
                if (pred > mxv) pred = mxv;
                int dh = (pred - mnv + ((1 << sh) >> 1)) >> sh;
                if (dh > 127) dh = 127;
                int act = (left > ul ? left - ul : ul - left) + (u > ul ? u - ul : ul - u);
                int64_t em = E[0] < E[1] ? E[0] : E[1];
                em = em < E[2] ? em : E[2];
                int ctx = bucket((act + (ver >= 2 ? (int)(em >> 8) : 0)) >> sh, 10);
                if (j < 14) {
                    e = code_s(c, &M->d[sh][ctx], c->enc ? k.d[j] - dh : 0);
                    if (!c->enc) k.d[j] = dh + e;
                    int v = mnv + (k.d[j] << sh);
                    cur[col] = (uint16_t)(v > 2047 ? 2047 : v < 0 ? 0 : v);
                    int vv = cur[col];
                    E[0] += (p1 > vv ? p1 - vv : vv - p1) * 16 - (E[0] >> 5);
                    E[1] += (p2 > vv ? p2 - vv : vv - p2) * 16 - (E[1] >> 5);
                    E[2] += (p3 > vv ? p3 - vv : vv - p3) * 16 - (E[2] >> 5);
                    j++;
                } else cur[col] = (uint16_t)pred;              /* max and min at the same index: 15 positions */
            }
            if (!c->enc) {
                if (k.mn < 0 || k.mn > 2047 || k.mx < 0 || k.mx > 2047) c->err = 1;
                for (int q = 0; q < 14; q++) if (k.d[q] < 0 || k.d[q] > 127) c->err = 1;
                if (c->err) break;
                blk_put(row + 16 * b, &k);
            }
        }
        if (c->err) break;
    }
    free(M); free(rv); free(fm);
    return c->err ? -1 : 0;
}

typedef struct {
    const uint8_t *src; uint8_t *img; int W, H;
    uint8_t *buf[NB]; int64_t len[NB], cap[NB];
    const uint8_t *in[NB];
    int r[NB];
    int ver;
} cjob;
static int band_r0(int H, int i) { return (int)(((int64_t)H * i / NB) & ~1); }

static void enc_band(void *arg, int i) {
    cjob *J = arg;
    int r0 = band_r0(J->H, i), r1 = i == NB - 1 ? J->H : band_r0(J->H, i + 1);
    size_t bytes = (size_t)(r1 - r0) * J->W;
    J->cap[i] = (int64_t)bytes + bytes / 8 + 4096;
    J->buf[i] = malloc((size_t)J->cap[i]);
    uint8_t *chk = malloc(bytes ? bytes : 1);
    if (!J->buf[i] || !chk) { free(chk); J->r[i] = -2; return; }
    rcoder c;
    rc_enc_init(&c, J->buf[i], (size_t)J->cap[i]);
    if (band_code(&c, (uint8_t *)J->src + (size_t)r0 * J->W, J->W, r0, r1, 2) || c.err) { free(chk); J->r[i] = -1; return; }
    J->len[i] = (int64_t)rc_enc_flush(&c);
    if (c.err) { free(chk); J->r[i] = -1; return; }
    /* verification: decode the band and compare */
    rcoder d;
    rc_dec_init(&d, J->buf[i], (size_t)J->len[i]);
    J->r[i] = band_code(&d, chk, J->W, r0, r1, 2) || memcmp(chk, J->src + (size_t)r0 * J->W, bytes) ? -7 : 0;
    free(chk);
}

int64_t craw_encode(const uint8_t *src, int W, int H, uint8_t *out, int64_t cap, int nthreads) {
    if (W <= 0 || H < 2 * NB || W % 32) return -1;
    rc_tables();
    cjob *J = calloc(1, sizeof *J);
    if (!J) return -2;
    J->src = src; J->W = W; J->H = H;
    a2_parallel(NB, nthreads > 0 ? nthreads : 1, enc_band, J);
    int64_t pos = 2 + 4 * NB, r = 0;
    for (int i = 0; i < NB && !r; i++) { if (J->r[i]) r = J->r[i]; else pos += J->len[i]; }
    if (!r && pos > cap) r = -1;
    if (!r) {
        out[0] = 2; out[1] = NB;
        int64_t p = 2 + 4 * NB;
        for (int i = 0; i < NB; i++) {
            for (int k = 0; k < 4; k++) out[2 + 4 * i + k] = (uint8_t)(J->len[i] >> (8 * k));
            memcpy(out + p, J->buf[i], (size_t)J->len[i]);
            p += J->len[i];
        }
        r = p;
    }
    for (int i = 0; i < NB; i++) free(J->buf[i]);
    free(J);
    return r;
}

static void dec_band(void *arg, int i) {
    cjob *J = arg;
    int r0 = band_r0(J->H, i), r1 = i == NB - 1 ? J->H : band_r0(J->H, i + 1);
    rcoder d;
    rc_dec_init(&d, J->in[i], (size_t)J->len[i]);
    J->r[i] = band_code(&d, J->img + (size_t)r0 * J->W, J->W, r0, r1, J->ver);
}

int craw_decode(const uint8_t *in, int64_t n, uint8_t *dst, int W, int H, int nthreads) {
    if (W <= 0 || H < 2 * NB || W % 32 || n < 2 + 4 * NB || (in[0] != 1 && in[0] != 2) || in[1] != NB) return -3;
    rc_tables();
    cjob *J = calloc(1, sizeof *J);
    if (!J) return -2;
    J->img = dst; J->W = W; J->H = H; J->ver = in[0];
    int64_t p = 2 + 4 * NB;
    int r = 0;
    for (int i = 0; i < NB; i++) {
        int64_t l = 0;
        for (int k = 0; k < 4; k++) l |= (int64_t)in[2 + 4 * i + k] << (8 * k);
        if (l > n - p) { r = -3; break; }
        J->in[i] = in + p; J->len[i] = l;
        p += l;
    }
    if (!r) {
        a2_parallel(NB, nthreads > 0 ? nthreads : 1, dec_band, J);
        for (int i = 0; i < NB; i++) if (J->r[i]) r = -4;
    }
    free(J);
    return r;
}
