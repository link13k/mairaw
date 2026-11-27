/* SPDX-License-Identifier: Apache-2.0 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, fseeko, pthreads */
#endif
/* MaiRaw: recompression sans perte des apercus JPEG (remplace Lepton), 100 % C, 100 % entier.
 *
 * 1. Analyse de l'en-tete (JPEG de base 8 bits, 1 ou 3 composantes, une seule passe entrelacee, sans DRI).
 * 2. Decodage Huffman -> coefficients DCT quantifies (int16, ordre naturel).
 * 3. Verification : re-encodage Huffman de reference (EOB/ZRL canoniques, bits de bourrage d'origine) compare
 *    octet par octet a l'original ; sinon refus (l'apercu reste alors dans le squelette).
 * 4. Modelisation contextuelle des coefficients (inspiree de Lepton) et codage arithmetique binaire, en bandes
 *    de lignes de MCU independantes codees en parallele :
 *    - nombre de coefficients non nuls de l'interieur 7x7 (contexte : voisins haut / gauche) ;
 *    - interieur 7x7 en zigzag : exposant unaire (contexte : position, non nuls restants, amplitude des memes
 *      coefficients des blocs haut, gauche, haut-gauche), signe, mantisse ;
 *    - bords (1re ligne et 1re colonne) : nombre de non nuls puis valeurs, contexte = prediction par continuite
 *      du bord avec le bloc voisin (forme de Lakhani, coefficients deja connus du bloc et du voisin) ;
 *    - DC : prediction par continuite avec les blocs haut et gauche, contexte = desaccord des deux predictions.
 * Restitution : decodage arithmetique des bandes en parallele, puis re-encodage Huffman exact.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "plat.h"
#include "rc.h"
#include "jpg.h"
#include "logist.h"

/* ------------------------------------------------------------------ tables */
static const uint8_t ZZ[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
                               28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54,
                               47, 55, 62, 63};
static uint8_t Z77[49];       /* indices zigzag de l'interieur 7x7 (coefficients ranges en ordre zigzag) */
static uint8_t NZ[64];        /* naturel -> zigzag */
static uint8_t NBK[64];       /* seau du nombre de non nuls restants */
/* poids de continuite du bord (x 4096) : C(v) cos(v pi / 16) ou forme a gradient */
#ifndef LAKW
#define LAKW 1
#endif
#if LAKW == 1
static const int32_t LW[8] = {2896, 4017, 3784, 3406, 2896, 2276, 1567, 799};
#else
static const int32_t LW[8] = {2896, 4323, 4893, 5508, 5793, 5422, 4243, 2336};
#endif
static int g_init = 0;
static void jtables(void) {
    if (g_init) return;
    rc_tables();
    dac_logist_init();
    int k = 0;
    for (int i = 0; i < 64; i++) { NZ[ZZ[i]] = (uint8_t)i; if ((ZZ[i] & 7) && (ZZ[i] >> 3)) Z77[k++] = (uint8_t)i; }
    for (int n = 0; n < 64; n++)
        NBK[n] = (uint8_t)(n <= 4 ? (n ? n - 1 : 0) : n <= 6 ? 4 : n <= 9 ? 5 : n <= 14 ? 6 : n <= 20 ? 7 : n <= 30 ? 8 : 9);
    g_init = 1;
}
static inline int bitlen(uint32_t u) { return u ? 32 - __builtin_clz(u) : 0; }

/* ------------------------------------------------------------------ en-tete */
typedef struct {
    uint8_t bits[17], val[256];
    int nv, ok;
    int32_t maxcode[18], valptr[17], mincode[17];
    uint16_t look[512];
    uint16_t code[256];
    uint8_t size[256];
} jhuff;

typedef struct {
    int W, H, nc, hmax, vmax, mcux, mcuy;
    int hs[3], vs[3], tq[3], td[3], ta[3];
    int bw[3], bh[3];
    uint16_t q[4][64];
    int qok[4];
    jhuff dc[4], ac[4];
    size_t scan_off;
} jhdr;

static int huff_build(jhuff *h) {
    int n = 0;
    for (int l = 1; l <= 16; l++) n += h->bits[l];
    if (n > 256 || n == 0) return -1;
    h->nv = n;
    memset(h->size, 0, sizeof h->size);
    memset(h->look, 0, sizeof h->look);
    int code = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        for (int i = 0; i < h->bits[l]; i++) {
            int s = h->val[k];
            if (h->size[s]) return -1;           /* symbole en double */
            h->size[s] = (uint8_t)l;
            h->code[s] = (uint16_t)code;
            if (l <= 9)
                for (int f = 0; f < (1 << (9 - l)); f++) h->look[(code << (9 - l)) | f] = (uint16_t)((l << 8) | s);
            code++; k++;
        }
        h->maxcode[l] = h->bits[l] ? code - 1 : -1;
        if (code > (1 << l)) return -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7FFFFFFF;
    h->ok = 1;
    return 0;
}

static inline int be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

/* analyse jusqu'au SOS inclus ; n : octets disponibles */
static int parse_hdr(const uint8_t *j, size_t n, jhdr *h) {
    memset(h, 0, sizeof *h);
    if (n < 4 || j[0] != 0xFF || j[1] != 0xD8) return -1;
    size_t pos = 2;
    int sof = 0;
    for (;;) {
        if (pos + 4 > n) return -1;
        if (j[pos] != 0xFF) return -1;
        int m = j[pos + 1];
        if (m == 0xFF) return -1;                /* octets de remplissage : non pris en charge */
        int L = be16(j + pos + 2);
        if (L < 2 || pos + 2 + L > n) return -1;
        const uint8_t *s = j + pos + 4;
        int sl = L - 2;
        if (m == 0xDB) {
            int i = 0;
            while (i < sl) {
                int pq = s[i] >> 4, tq = s[i] & 15;
                if (tq > 3 || pq > 1) return -1;
                if (i + 1 + 64 * (pq + 1) > sl) return -1;
                for (int k = 0; k < 64; k++) {
                    int v = pq ? be16(s + i + 1 + 2 * k) : s[i + 1 + k];
                    if (v == 0) return -1;
                    h->q[tq][ZZ[k]] = (uint16_t)v;
                }
                h->qok[tq] = 1;
                i += 1 + 64 * (pq + 1);
            }
        } else if (m == 0xC4) {
            int i = 0;
            while (i < sl) {
                if (i + 17 > sl) return -1;
                int tc = s[i] >> 4, th = s[i] & 15;
                if (tc > 1 || th > 3) return -1;
                jhuff *t = tc ? &h->ac[th] : &h->dc[th];
                int tot = 0;
                t->bits[0] = 0;
                for (int l = 1; l <= 16; l++) { t->bits[l] = s[i + l]; tot += s[i + l]; }
                if (i + 17 + tot > sl || tot > 256) return -1;
                memcpy(t->val, s + i + 17, (size_t)tot);
                if (huff_build(t)) return -1;
                i += 17 + tot;
            }
        } else if (m == 0xC0 || m == 0xC1) {
            if (sof || sl < 6) return -1;
            sof = 1;
            if (s[0] != 8) return -1;
            h->H = be16(s + 1); h->W = be16(s + 3); h->nc = s[5];
            if (h->W <= 0 || h->H <= 0 || (h->nc != 1 && h->nc != 3) || sl < 6 + 3 * h->nc) return -1;
            h->hmax = h->vmax = 1;
            for (int c = 0; c < h->nc; c++) {
                h->hs[c] = s[7 + 3 * c] >> 4; h->vs[c] = s[7 + 3 * c] & 15; h->tq[c] = s[8 + 3 * c];
                if (h->hs[c] < 1 || h->hs[c] > 2 || h->vs[c] < 1 || h->vs[c] > 2 || h->tq[c] > 3) return -1;
                if (h->hs[c] > h->hmax) h->hmax = h->hs[c];
                if (h->vs[c] > h->vmax) h->vmax = h->vs[c];
            }
        } else if (m == 0xDA) {
            if (!sof) return -1;
            int ns = s[0];
            if (ns != h->nc || sl != 4 + 2 * ns) return -1;
            for (int c = 0; c < ns; c++) {
                /* composantes dans l'ordre du SOF (identifiants non verifies au-dela de l'ordre) */
                h->td[c] = s[2 + 2 * c] >> 4; h->ta[c] = s[2 + 2 * c] & 15;
                if (h->td[c] > 3 || h->ta[c] > 3) return -1;
            }
            if (s[1 + 2 * ns] != 0 || s[2 + 2 * ns] != 63 || s[3 + 2 * ns] != 0) return -1;
            h->scan_off = pos + 2 + L;
            break;
        } else if (m == 0xDD) {
            if (sl != 2 || be16(s) != 0) return -1;
        } else if ((m >= 0xE0 && m <= 0xEF) || m == 0xFE) {
            /* APPn, COM : ignores */
        } else {
            return -1;                           /* SOF progressif, arithmetique, DNL... */
        }
        pos += 2 + L;
    }
    for (int c = 0; c < h->nc; c++) {
        if (!h->qok[h->tq[c]] || !h->dc[h->td[c]].ok || !h->ac[h->ta[c]].ok) return -1;
    }
    if (h->nc == 1) {
        h->hs[0] = h->vs[0] = h->hmax = h->vmax = 1;
        h->mcux = (h->W + 7) / 8; h->mcuy = (h->H + 7) / 8;
    } else {
        h->mcux = (h->W + 8 * h->hmax - 1) / (8 * h->hmax);
        h->mcuy = (h->H + 8 * h->vmax - 1) / (8 * h->vmax);
    }
    for (int c = 0; c < h->nc; c++) { h->bw[c] = h->mcux * h->hs[c]; h->bh[c] = h->mcuy * h->vs[c]; }
    return 0;
}

/* ------------------------------------------------------------------ Huffman */
typedef struct { const uint8_t *p, *end; uint64_t acc; int n; } bitr;
static inline void br_fill(bitr *b) {
    if (b->n <= 32 && b->p + 4 <= b->end) {
        uint32_t x = ((uint32_t)b->p[0] << 24) | ((uint32_t)b->p[1] << 16) | ((uint32_t)b->p[2] << 8) | b->p[3];
        if (!((~x - 0x01010101u) & x & 0x80808080u)) {
            b->acc |= (uint64_t)x << (32 - b->n);
            b->n += 32; b->p += 4;
        }
    }
    while (b->n <= 56) {
        uint32_t c = 0;
        if (b->p < b->end) { c = *b->p++; if (c == 0xFF) b->p++; }   /* dans la passe, FF est toujours suivi de 00 */
        b->acc |= (uint64_t)c << (56 - b->n);
        b->n += 8;
    }
}
static inline int hdec(bitr *b, const jhuff *h) {
    if (b->n < 16) br_fill(b);
    int e = h->look[b->acc >> 55];
    if (e) { int l = e >> 8; b->acc <<= l; b->n -= l; return e & 255; }
    uint32_t c16 = (uint32_t)(b->acc >> 48);
    for (int l = 10; l <= 16; l++) {
        int32_t code = (int32_t)(c16 >> (16 - l));
        if (code <= h->maxcode[l] && h->maxcode[l] >= 0) {
            b->acc <<= l; b->n -= l;
            return h->val[h->valptr[l] + code - h->mincode[l]];
        }
    }
    return -1;
}
static inline int getbits(bitr *b, int s) {
    if (b->n < s) br_fill(b);
    int v = (int)(b->acc >> (64 - s));
    b->acc <<= s; b->n -= s;
    return v;
}
static inline int extend(int v, int s) { return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v; }

#define BLK(cf, h, c, bx, by) ((cf)[c] + ((size_t)(by) * (h)->bw[c] + (bx)) * 64)

static int huff_decode_all(const jhdr *h, const uint8_t *s, size_t len, int16_t **cf) {
    bitr b = {s, s + len, 0, 0};
    int pred[3] = {0, 0, 0};
    for (int my = 0; my < h->mcuy; my++)
        for (int mx = 0; mx < h->mcux; mx++)
            for (int c = 0; c < h->nc; c++) {
                const jhuff *dc = &h->dc[h->td[c]], *ac = &h->ac[h->ta[c]];
                for (int v = 0; v < h->vs[c]; v++)
                    for (int u = 0; u < h->hs[c]; u++) {
                        int16_t *X = BLK(cf, h, c, mx * h->hs[c] + u, my * h->vs[c] + v);
                        int t = hdec(&b, dc);
                        if (t < 0 || t > 11) return -1;
                        int d = t ? extend(getbits(&b, t), t) : 0;
                        pred[c] += d;
                        if (pred[c] < -32768 || pred[c] > 32767) return -1;
                        X[0] = (int16_t)pred[c];
                        for (int k = 1; k < 64; k++) {
                            int rs = hdec(&b, ac);
                            if (rs < 0) return -1;
                            int r = rs >> 4, sz = rs & 15;
                            if (sz == 0) {
                                if (r == 15) { k += 15; if (k > 63) return -1; continue; }
                                break;
                            }
                            k += r;
                            if (k > 63 || sz > 10) return -1;
                            X[k] = (int16_t)extend(getbits(&b, sz), sz);
                        }
                    }
                /* consommation au-dela de la passe : flux invalide */
                if (b.p >= b.end && b.n < 0) return -1;
            }
    /* bits consommes doivent tenir dans la passe */
    int64_t avail = (int64_t)(b.p - s) * 8;       /* approximatif (octets FF 00 comptes 16 bits) */
    (void)avail;
    return 0;
}

typedef struct { uint8_t *p, *end; uint64_t acc; int n, err; } bitw;
static inline void bw_put(bitw *w, uint32_t v, int l) {
    w->acc = (w->acc << l) | v;
    w->n += l;
    if (w->n < 32) return;
    w->n -= 32;
    uint32_t x = (uint32_t)(w->acc >> w->n);
    if (w->p + 8 > w->end) { w->err = 1; return; }
    if (!((~x - 0x01010101u) & x & 0x80808080u)) {          /* aucun octet FF (motif : octet nul de ~x) */
        w->p[0] = (uint8_t)(x >> 24); w->p[1] = (uint8_t)(x >> 16); w->p[2] = (uint8_t)(x >> 8); w->p[3] = (uint8_t)x;
        w->p += 4;
    } else {
        for (int i = 3; i >= 0; i--) { uint8_t c = (uint8_t)(x >> (8 * i)); *w->p++ = c; if (c == 0xFF) *w->p++ = 0; }
    }
}
static inline void bw_bytes(bitw *w) {               /* vide les octets complets */
    while (w->n >= 8) {
        w->n -= 8;
        uint8_t c = (uint8_t)(w->acc >> w->n);
        if (w->p + 2 <= w->end) { *w->p++ = c; if (c == 0xFF) *w->p++ = 0; }
        else w->err = 1;
    }
}

/* re-encodage Huffman de reference ; padv : bits de bourrage d'origine (-1 : les deduire de ref) */
static int64_t huff_encode_all(const jhdr *h, int16_t *const *cf, uint8_t *out, size_t cap, int *padv, const uint8_t *ref) {
    bitw w = {out, out + cap, 0, 0, 0};
    int pred[3] = {0, 0, 0};
    for (int my = 0; my < h->mcuy; my++)
        for (int mx = 0; mx < h->mcux; mx++)
            for (int c = 0; c < h->nc; c++) {
                const jhuff *dc = &h->dc[h->td[c]], *ac = &h->ac[h->ta[c]];
                for (int v = 0; v < h->vs[c]; v++)
                    for (int u = 0; u < h->hs[c]; u++) {
                        const int16_t *X = BLK(cf, h, c, mx * h->hs[c] + u, my * h->vs[c] + v);
                        int d = X[0] - pred[c];
                        pred[c] = X[0];
                        int a = d < 0 ? -d : d, t = bitlen((uint32_t)a);
                        if (t > 11 || !dc->size[t]) return -1;
                        if (t) bw_put(&w, ((uint32_t)dc->code[t] << t) | ((uint32_t)(d < 0 ? d - 1 : d) & ((1u << t) - 1)), dc->size[t] + t);
                        else bw_put(&w, dc->code[0], dc->size[0]);
                        uint64_t msk = 0;
                        for (int k = 1; k < 64; k++) msk |= (uint64_t)(X[k] != 0) << k;
                        int last = 0;
                        while (msk) {
                            int k = __builtin_ctzll(msk);
                            msk &= msk - 1;
                            int x = X[k], r = k - last - 1;
                            last = k;
                            while (r > 15) {
                                if (!ac->size[0xF0]) return -1;
                                bw_put(&w, ac->code[0xF0], ac->size[0xF0]);
                                r -= 16;
                            }
                            int ax = x < 0 ? -x : x, sz = bitlen((uint32_t)ax), sym = (r << 4) | sz;
                            if (sz > 10 || !ac->size[sym]) return -1;
                            bw_put(&w, ((uint32_t)ac->code[sym] << sz) | ((uint32_t)(x < 0 ? x - 1 : x) & ((1u << sz) - 1)), ac->size[sym] + sz);
                        }
                        if (last < 63) {
                            if (!ac->size[0]) return -1;
                            bw_put(&w, ac->code[0], ac->size[0]);
                        }
                    }
                if (w.err) return -1;
            }
    bw_bytes(&w);
    if (w.n) {
        int np = 8 - w.n;
        if (*padv < 0) {
            if (!ref) return -1;
            size_t o = (size_t)(w.p - out);
            *padv = ref[o] & ((1 << np) - 1);
        }
        bw_put(&w, (uint32_t)*padv & ((1u << np) - 1), np);
        bw_bytes(&w);
    } else if (*padv < 0) *padv = 0;
    if (w.err) return -1;
    return (int64_t)(w.p - out);
}

/* ------------------------------------------------------------------ modele */
#ifndef RA
#define RA 6
#endif
#ifndef RB
#define RB 9
#endif
#define NBN 10      /* seaux de non nuls restants */
#define PBN 12      /* seaux d'amplitude predite */
#define EIN 12      /* positions de l'exposant unaire */
#define DMN 10
#ifndef IBN
#define IBN 1      /* voisins dans le bloc : essaye (3, 4), moins bon */
#endif
#ifndef DCW
#define DCW 0
#endif
#ifndef JWA
#define JWA 12
#endif
#ifndef JWD
#define JWD (32 - 2 * JWA)
#endif
#ifndef JWS
#define JWS 0
#endif
#ifndef J3
#define J3 1
#endif
#ifndef JNZ2
#define JNZ2 1
#endif
#ifndef JDC2
#define JDC2 1
#endif
#ifndef JNZ7
#define JNZ7 1
#endif
#ifndef JE3
#define JE3 1
#endif
#ifndef JDC3
#define JDC3 1
#endif
#ifndef JSG
#define JSG 1
#endif
static inline int sgn3(int v) { return (v > 0) - (v < 0); }
#ifndef JMT
#define JMT 1
#endif
#ifndef JMK
#define JMK 3
#endif
#ifndef JAPM
#define JAPM 0
#endif
#ifndef JMIX
#define JMIX 1
#endif
#ifndef JMW0
#define JMW0 52000
#endif
#ifndef JML
#define JML 8
#endif
#ifndef JRES
#define JRES 0
#endif
#ifndef NPT
#define NPT 1
#endif
typedef struct { uint32_t n; uint16_t ap[33]; } mstat;
typedef struct {
    aprob nz77[50][64];
    aprob ie[49][NBN][PBN][IBN][EIN];
    aprob iec[49][PBN][EIN];
    aprob eec[14][PBN][EIN];
    aprob is[49];
    aprob im[17][16];
    aprob enz[2][14][8][9][8];
    aprob ee[14][8][PBN][4][EIN];
    aprob es[14][3][PBN];
    aprob em[17][16];
    aprob de[16][DMN][17];
    aprob ds[16];
    aprob dm[17][16];
    aprob enz2[2][9][12][8];
    aprob dc2[14][14][EIN];
    aprob dc3[14][14][EIN];
    aprob s2[49][3][3];
    aprob s2e[14][3][3];
    aprob s2d[3][3][3];
    aprob im2[PBN][17][16], em2[14][PBN][17][16], dm2[16][17][16];
    aprob nz2[14][14][64];
    aprob e3[14][8][PBN][EIN];
    aprob i3[5][8][8][EIN];  /* 3e modele de l'interieur, amplitudes haut et gauche separees */
    int32_t mw[64][EIN][4];   /* poids du melange fin / grossier (DERIV 5.1, 7.5) */
    mstat mn[64][EIN];
} cmodel;

static void model_init(cmodel *m) {
    aprob *p = (aprob *)m;
    size_t n = sizeof *m / sizeof(aprob);
    for (size_t i = 0; i < n; i++) p[i] = AP_INIT;
    for (int a = 0; a < 64; a++) for (int i = 0; i < EIN; i++) { m->mw[a][i][0] = JMW0; m->mw[a][i][1] = 65536 - JMW0; m->mw[a][i][2] = 0; m->mw[a][i][3] = 0; m->mn[a][i].n = 0;
        for (int k = 0; k < 33; k++) m->mn[a][i].ap[k] = (uint16_t)(dac_sq[(k - 16) * 128 + 2048 - ((k == 32) ? 1 : 0)] * 16); }
}

#ifdef JSTAT
#include <math.h>
static double g_cost[8];
static int g_cat;
static inline int ap_code_st(rcoder *C, aprob *p, int bit, int ra, int rb) {
    double q = ap_get(p) / 65536.0;
    int b = ap_code(C, p, bit, ra, rb);
    g_cost[g_cat] += -log2(b ? q : 1 - q);
    return b;
}
#define ap_code ap_code_st
#define CAT(x) g_cat = (x)
#else
#define CAT(x) (void)0
#endif
#define CB(pr, bit) ap_code(C, (pr), (bit), RA, RB)

#ifndef NINIT
#define NINIT 2
#endif
/* contexte fin initialise a sa premiere utilisation depuis un contexte grossier (qui apprend toujours) */
static inline int cb2(rcoder *C, aprob *f, aprob *g, int bit) {
    if (!f->n) { f->a = g->a; f->b = g->b; f->n = (uint16_t)(g->n < NINIT ? g->n : NINIT); }
    bit = ap_code(C, f, bit, RA, RB);
    ap_upd(g, bit, RA, RB);
    return bit;
}
#if JMIX
/* (DERIVATIONS 7.5) : melange logistique du contexte fin et du contexte grossier, poids par (famille, rang de
 * l'exposant), descente de gradient sur la perte logarithmique a pas decroissant (5.1) */
static inline int cbm(rcoder *C, aprob *f, aprob *g, aprob *h, int32_t *w, mstat *cnt, int bit) {
    if (!f->n) { f->a = g->a; f->b = g->b; f->n = (uint16_t)(g->n < NINIT ? g->n : NINIT); }
    int s1 = dac_st[ap_get(f) >> 4], s2 = dac_st[ap_get(g) >> 4], s3 = h ? dac_st[ap_get(h) >> 4] : 0;
    int dot = (int)(((int64_t)w[0] * s1 + (int64_t)w[1] * s2 + (int64_t)w[2] * 256 + (int64_t)w[3] * s3) >> 16);
    dot = dot < -2047 ? -2047 : dot > 2047 ? 2047 : dot;
    int p12 = dac_sq[dot + 2048];
#if JAPM
    /* (DERIVATIONS 5.2) : calibration lineaire par morceaux de la sortie du melange, par jeu de poids */
    int sv = dot + 2048, lo = sv >> 7, wt = sv & 127;
    uint16_t *ap = cnt->ap;
    int pa = (ap[lo] * (128 - wt) + ap[lo + 1] * wt) >> 11;
    int pf = (p12 * (4 - JAPM) + pa * JAPM) >> 2;
    pf = pf < 1 ? 1 : pf > 4095 ? 4095 : pf;
    bit = rc_bit(C, (uint32_t)pf << 4, bit);
    { int tg = bit ? 65535 : 0;
      ap[lo] = (uint16_t)(ap[lo] + (((tg - ap[lo]) * (128 - wt)) >> 13));
      ap[lo + 1] = (uint16_t)(ap[lo + 1] + (((tg - ap[lo + 1]) * wt) >> 13)); }
#else
    bit = rc_bit(C, (uint32_t)p12 << 4, bit);
#endif
    uint32_t n = cnt->n; cnt->n = n + (n < 0xFFFFFFu);
    int err = ((bit << 12) - p12) * (JML + (int)((uint32_t)(JML * 8 * 128) / (128 + n)));
    w[0] += (s1 * err) >> 14; w[1] += (s2 * err) >> 14; w[2] += (256 * err) >> 14; w[3] += (s3 * err) >> 14;
    for (int i = 0; i < 4; i++) w[i] = w[i] < -(1 << 19) ? -(1 << 19) : w[i] > (1 << 19) ? (1 << 19) : w[i];
    ap_upd(f, bit, RA, RB);
    ap_upd(g, bit, RA, RB);
    if (h) ap_upd(h, bit, RA, RB);
    return bit;
}
#endif
/* valeur signee : exposant unaire (contextes ectx[EIN], grossiers gctx), signe, mantisse (mctx[17][16]) */
static inline int code_val(rcoder *C, aprob *ectx, aprob *gctx, aprob *sctx, aprob (*mctx)[16], int v, int32_t (*mw)[4], mstat *mn, aprob *hctx, aprob *s2, int32_t *sw, mstat *sn, aprob (*m2)[16], int32_t *mmw, mstat *mmn) {
    uint32_t a = (uint32_t)(v < 0 ? -v : v);
    int e = bitlen(a), i = 0;
    (void)mw; (void)mn; (void)hctx; (void)sw; (void)sn; (void)mmw; (void)mmn;
    while (i < 16) {
        int ii = i < EIN ? i : EIN - 1;
#if JMIX
        if (!(gctx ? cbm(C, &ectx[ii], &gctx[ii], hctx ? &hctx[ii] : NULL, mw[ii], &mn[ii], e > i) : CB(&ectx[ii], e > i))) break;
#else
        if (!(gctx ? cb2(C, &ectx[ii], &gctx[ii], e > i) : CB(&ectx[ii], e > i))) break;
#endif
        i++;
    }
    e = i;
    if (!e) return 0;
    int neg = s2 ? cbm(C, sctx, s2, NULL, sw, sn, v < 0) : CB(sctx, v < 0);
    uint32_t m = 1;
    for (int k = e - 2; k >= 0; k--) m = (m << 1) | (uint32_t)(m2 && k >= e - JMK ? cbm(C, &mctx[e][k], &m2[e][k], NULL, mmw, mmn, (int)((a >> k) & 1)) : CB(&mctx[e][k], (int)((a >> k) & 1)));
    return neg ? -(int)m : (int)m;
}

typedef struct {
    const jhdr *h;
    int16_t **cf;
    uint8_t *nz[3];          /* par bloc : nz77 | (nzrow << 6)... stocke separement */
    uint8_t *nr[3], *nc_[3];
    uint8_t *dr[3];          /* longueur binaire du residu DC de chaque bloc */
    int yb[3];               /* premiere ligne de blocs stockee (verification par bande) */
} jctx;

/* prediction (x4) d'un coefficient de bord par continuite : dir 0 = bord haut (ligne v=0, colonne u = k),
 * dir 1 = bord gauche (colonne u=0, ligne v = k) ; N : bloc voisin */
static inline int32_t lak(const int16_t *X, const int16_t *N, const uint16_t *q, int dir, int k) {
    int64_t num = 0;
    if (dir == 0) {
        for (int v = 0; v < 8; v++) {
            int64_t t = (int64_t)LW[v] * q[v * 8 + k];
            num += (v & 1 ? -t : t) * N[NZ[v * 8 + k]];
            if (v) num -= t * X[NZ[v * 8 + k]];
        }
    } else {
        for (int u = 0; u < 8; u++) {
            int64_t t = (int64_t)LW[u] * q[k * 8 + u];
            num += (u & 1 ? -t : t) * N[NZ[k * 8 + u]];
            if (u) num -= t * X[NZ[k * 8 + u]];
        }
    }
    int64_t den = (int64_t)LW[0] * q[dir == 0 ? k : k * 8];
    num *= 4;
    int64_t r = num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
    if (r > 1 << 20) r = 1 << 20;
    if (r < -(1 << 20)) r = -(1 << 20);
    return (int32_t)r;
}

static void code_block(rcoder *C, cmodel *M, jctx *J, int c, int bx, int by, int hasA, int hasL) {
    const jhdr *h = J->h;
    by -= J->yb[c];
    int16_t *X = BLK(J->cf, h, c, bx, by);
    const int16_t *A = hasA ? BLK(J->cf, h, c, bx, by - 1) : NULL;
    const int16_t *L = hasL ? BLK(J->cf, h, c, bx - 1, by) : NULL;
    const int16_t *AL = hasA && hasL ? BLK(J->cf, h, c, bx - 1, by - 1) : NULL;
    const uint16_t *q = h->q[h->tq[c]];
    size_t bi = (size_t)by * h->bw[c] + bx;
    int enc = C->enc;
    /* 1. non nuls de l'interieur */
    int nz = 0;
    if (enc) for (int j = 0; j < 49; j++) nz += X[Z77[j]] != 0;
    int na = hasA ? J->nz[c][bi - h->bw[c]] : -1, nl = hasL ? J->nz[c][bi - 1] : -1;
    int cx = na >= 0 && nl >= 0 ? (na + nl + 1) >> 1 : na >= 0 ? na : nl >= 0 ? nl : 0;
    CAT(0);
    {
        int node = 1;
#if JNZ7
        /* (DERIVATIONS 7.5) : 2e modele, non nuls du haut et de la gauche separes (et non leur moyenne) */
        aprob *t2 = M->nz2[na < 0 ? 13 : (na + 3) >> 2][nl < 0 ? 13 : (nl + 3) >> 2];
        for (int i = 5; i >= 0; i--) { int b = cbm(C, &M->nz77[cx][node], &t2[node], NULL, M->mw[5][0], &M->mn[5][0], (nz >> i) & 1); node = 2 * node + b; }
#else
        for (int i = 5; i >= 0; i--) { int b = CB(&M->nz77[cx][node], (nz >> i) & 1); node = 2 * node + b; }
#endif
        nz = node - 64;
        if (nz > 49) nz = 49;               /* flux corrompu */
    }
    J->nz[c][bi] = (uint8_t)nz;
    /* 2. interieur */
    int left = nz;
    CAT(1);
    for (int j = 0; j < 49 && left > 0; j++) {
        int pos = Z77[j];
        int32_t pm;
        /* (DERIVATIONS 7.1) : estimateur lineaire sans biais de l'echelle locale a partir de trois
         * observations bruitees, poids proportionnels a la correlation rho^d (d = 1, 1, sqrt 2), somme 32 */
        if (A && L) pm = JWA * (abs(A[pos]) + abs(L[pos])) + JWD * abs(AL[pos]);
        else if (A) pm = 32 * abs(A[pos]);
        else if (L) pm = 32 * abs(L[pos]);
        else pm = 0;
        int pb = bitlen((uint32_t)(pm >> 3));
        if (pb > PBN - 1) pb = PBN - 1;
        int nat = ZZ[pos], iu = nat & 7, iv = nat >> 3;
        int ib = 0;
        if (IBN > 1) {
            int sn = (iu > 1 ? abs(X[NZ[nat - 1]]) : 0) + (iv > 1 ? abs(X[NZ[nat - 8]]) : 0);
            ib = bitlen((uint32_t)sn);
            if (ib > IBN - 1) ib = IBN - 1;
        }
        int ba = A ? bitlen((uint32_t)abs(A[pos])) : 0, bl = L ? bitlen((uint32_t)abs(L[pos])) : 0;
        ba = ba > 7 ? 7 : ba; bl = bl > 7 ? 7 : bl;
        /* (DERIVATIONS 7.5) : 3e modele, voisins deja codes du meme bloc (u-1, v) et (u, v-1) */
        int bsn = bitlen((uint32_t)((iu > 1 ? abs(X[NZ[nat - 1]]) : 0) + (iv > 1 ? abs(X[NZ[nat - 8]]) : 0)));
        bsn = bsn > 7 ? 7 : bsn;
        (void)ba; (void)bl;
        int v = code_val(C, M->ie[j][NBK[left]][pb][ib], M->iec[j][pb], &M->is[j], M->im, enc ? X[pos] : 0, M->mw[JWS ? j : 0], M->mn[JWS ? j : 0], J3 ? M->i3[(iu + iv - 2) / 3][bsn][pb > 7 ? 7 : pb] : NULL,
                         JSG ? &M->s2[j][A ? sgn3(A[pos]) + 1 : 1][L ? sgn3(L[pos]) + 1 : 1] : NULL, M->mw[6][0], &M->mn[6][0], JMT ? M->im2[pb] : NULL, M->mw[9][0], &M->mn[9][0]);
        if (!enc) X[pos] = (int16_t)v;
        if (v) left--;
    }
    /* 3. bords : ligne (dir 0, voisin haut) puis colonne (dir 1, voisin gauche) */
    int64_t mis[2] = {0, 0};
    int ne0 = 0, ne1 = 0;
    for (int dir = 0; dir < 2; dir++) {
        const int16_t *N = dir == 0 ? A : L;
        uint8_t *nzt = dir == 0 ? J->nr[c] : J->nc_[c];
        int ne = 0;
        CAT(2 + dir);
        if (enc) for (int k = 1; k < 8; k++) ne += X[NZ[dir == 0 ? k : k * 8]] != 0;
        int nn = N ? nzt[dir == 0 ? bi - h->bw[c] : bi - 1] : 8;
        int32_t pk[8];
        int npred = 0;
        for (int k = 1; k < 8; k++) { pk[k] = N ? lak(X, N, q, dir, k) : 0; npred += pk[k] >= NPT || pk[k] <= -NPT; }
        if (npred > 7) npred = 7;
        int node = 1;
        aprob *t = M->enz[dir][(nz + 3) >> 2][npred][nn];
#if JNZ2
        /* (DERIVATIONS 7.5) : 2e modele du nombre de non nuls du bord (non nuls de l'autre bord, energie
         * de la prediction), melange logistique avec le premier */
        int64_t sp = 0;
        for (int k = 1; k < 8; k++) sp += pk[k] < 0 ? -pk[k] : pk[k];
        int eb = bitlen((uint32_t)(sp >> 2)); eb = eb > 11 ? 11 : eb;
        aprob *t2 = M->enz2[dir][dir ? ne0 : 8][eb];
        for (int i = 2; i >= 0; i--) { int b = cbm(C, &t[node], &t2[node], NULL, M->mw[2 + dir][2 - i], &M->mn[2 + dir][2 - i], (ne >> i) & 1); node = 2 * node + b; }
#else
        for (int i = 2; i >= 0; i--) { int b = CB(&t[node], (ne >> i) & 1); node = 2 * node + b; }
#endif
        ne = node - 8;
        if (dir == 0) ne0 = ne; else ne1 = ne;
        nzt[bi] = (uint8_t)ne;
        int el = ne;
        CAT(4 + dir);
        for (int k = 1; k < 8 && el > 0; k++) {
            int pos = NZ[dir == 0 ? k : k * 8];
            int32_t p4 = pk[k];
            int pb = bitlen((uint32_t)(p4 < 0 ? -p4 : p4));
            if (pb > PBN - 1) pb = PBN - 1;
            int ep = dir * 7 + k - 1;
            /* (DERIVATIONS 7.5) : 3e modele, activite de la meme frequence dans l'interieur du bloc */
            int cs = 0;
            for (int t = 1; t < 8; t++) cs += abs(X[NZ[dir == 0 ? t * 8 + k : k * 8 + t]]);
            cs = bitlen((uint32_t)cs); cs = cs > 7 ? 7 : cs;
            int nm = N ? bitlen((uint32_t)abs(N[pos])) : 0;
            if (nm > 3) nm = 3;
#if JRES
            /* (DERIVATIONS 7.4) : residu par rapport a la prediction retrecie alpha p (alpha = JRES / 16) */
            int32_t pq = p4 * JRES;
            int P = pq >= 0 ? (pq + 32) >> 6 : -((-pq + 32) >> 6);
#else
            int P = 0;
#endif
            int v = code_val(C, M->ee[ep][el][pb][nm], M->eec[ep][pb], &M->es[ep][(p4 > 0) - (p4 < 0) + 1][pb], M->em, enc ? X[pos] - P : 0, M->mw[JWS ? 49 + ep : 1], M->mn[JWS ? 49 + ep : 1], JE3 ? M->e3[ep][cs][pb] : NULL,
                             JSG ? &M->s2e[ep][N ? sgn3(N[pos]) + 1 : 1][sgn3(X[NZ[dir == 0 ? 8 + k : k * 8 + 1]]) + 1] : NULL, M->mw[7][0], &M->mn[7][0], JMT ? M->em2[ep][pb] : NULL, M->mw[10][0], &M->mn[10][0]);
            if (!enc) X[pos] = (int16_t)(v + P);
            if (X[pos]) el--;
        }
        if (N) for (int k = 1; k < 8; k++) mis[dir] += (int64_t)abs(4 * X[NZ[dir == 0 ? k : k * 8]] - pk[k]) * q[dir == 0 ? k : k * 8];
    }
    /* 4. DC */
    CAT(6);
    int32_t pt = A ? lak(X, A, q, 0, 0) : 0, pl = L ? lak(X, L, q, 1, 0) : 0;
    int32_t p4;
    int ux;
    if (A && L) {
#if DCW
        int64_t w0 = mis[1] + DCW * q[0], w1 = mis[0] + DCW * q[0];
        p4 = (int32_t)(((int64_t)pt * w0 + (int64_t)pl * w1) / (w0 + w1));
#else
        p4 = (pt + pl) / 2;
#endif
        int32_t d = pt - pl;
        ux = bitlen((uint32_t)(d < 0 ? -d : d));
        if (ux > 13) ux = 13;
    } else if (A || L) { p4 = A ? pt : pl; ux = 14; }
    else { p4 = 0; ux = 15; }
    int pred = p4 >= 0 ? (p4 + 2) >> 2 : -((-p4 + 2) >> 2);
    int64_t mm = (A ? mis[0] : 0) + (L ? mis[1] : 0);
    int dm = bitlen((uint32_t)(mm / (4 * q[0]) > 1000000 ? 1000000 : mm / (4 * q[0])));
    if (dm > DMN - 1) dm = DMN - 1;
    int r = code_val(C, M->de[ux][dm], JDC2 ? M->dc2[(nz + 3) >> 2][ne0 + ne1 > 13 ? 13 : ne0 + ne1] : NULL, &M->ds[ux], M->dm, enc ? X[0] - pred : 0, M->mw[4], M->mn[4], JDC3 ? M->dc3[hasA ? J->dr[c][bi - h->bw[c]] & 15 : 13][hasL ? J->dr[c][bi - 1] & 15 : 13] : NULL,
                     JSG ? &M->s2d[(pt > pl) - (pt < pl) + 1][hasA ? J->dr[c][bi - h->bw[c]] >> 4 : 1][hasL ? J->dr[c][bi - 1] >> 4 : 1] : NULL, M->mw[8][0], &M->mn[8][0], JMT ? M->dm2[ux] : NULL, M->mw[11][0], &M->mn[11][0]);
    { int rb = bitlen((uint32_t)abs(r)); J->dr[c][bi] = (uint8_t)((rb > 12 ? 12 : rb) | ((sgn3(r) + 1) << 4)); }
    if (!enc) X[0] = (int16_t)(pred + r);
}

typedef struct {
    jctx *J;
    int ns;                   /* nombre de bandes */
    int enc, verif;
    /* tache supplementaire (indice ns) : re-encodage Huffman de reference */
    const uint8_t *scan;
    size_t sl;
    int padv, herr;
    uint8_t **bufs;           /* encodage : sorties ; decodage : entrees */
    size_t *lens, *caps;
    int *err;
} sjob;

static int64_t huff_encode_all(const jhdr *h, int16_t *const *cf, uint8_t *out, size_t cap, int *padv, const uint8_t *ref);
static void stripe_verif(sjob *S, int s, int r0, int r1);
static void stripe_work(void *arg, int s) {
    sjob *S = arg;
    jctx *J = S->J;
    const jhdr *h = J->h;
    if (s == S->ns) {
        uint8_t *re = malloc(S->sl + 64);
        int64_t len = re ? huff_encode_all(h, J->cf, re, S->sl + 64, &S->padv, S->scan) : -2;
        if (len != (int64_t)S->sl || memcmp(re, S->scan, S->sl)) S->herr = -1;
        free(re);
        return;
    }
    int r0 = (int)((int64_t)h->mcuy * s / S->ns), r1 = (int)((int64_t)h->mcuy * (s + 1) / S->ns);
    cmodel *M = malloc(sizeof(cmodel) * (size_t)h->nc);
    if (!M) { S->err[s] = -2; return; }
    rcoder C;
    if (S->enc) rc_enc_init(&C, S->bufs[s], S->caps[s]);
    else rc_dec_init(&C, S->bufs[s], S->lens[s]);
    for (int c = 0; c < h->nc; c++) {
        model_init(&M[c]);
        int y0 = r0 * h->vs[c], y1 = r1 * h->vs[c];
        for (int by = y0; by < y1; by++)
            for (int bx = 0; bx < h->bw[c]; bx++) code_block(&C, &M[c], J, c, bx, by, by > y0, bx > 0);
    }
    if (S->enc) { S->lens[s] = rc_enc_flush(&C); if (C.err) S->err[s] = -2; }
    free(M);
    if (S->enc && S->verif && !S->err[s]) stripe_verif(S, s, r0, r1);
}

/* auto-verification d'une bande : decodage dans un contexte limite a ses lignes, comparaison des coefficients */
static void stripe_verif(sjob *S, int s, int r0, int r1) {
    jctx *J = S->J;
    const jhdr *h = J->h;
    jctx V;
    memset(&V, 0, sizeof V);
    V.h = h;
    int16_t *cf[3] = {NULL, NULL, NULL};
    V.cf = cf;
    int bad = 0;
    for (int c = 0; c < h->nc && !bad; c++) {
        size_t nb = (size_t)h->bw[c] * (size_t)(r1 - r0) * h->vs[c];
        V.yb[c] = r0 * h->vs[c];
        cf[c] = calloc(nb * 64 + 1, 2);
        V.nz[c] = malloc(nb + 1); V.nr[c] = malloc(nb + 1); V.nc_[c] = malloc(nb + 1); V.dr[c] = malloc(nb + 1);
        if (!cf[c] || !V.nz[c] || !V.nr[c] || !V.nc_[c] || !V.dr[c]) bad = 1;
    }
    cmodel *M = bad ? NULL : malloc(sizeof(cmodel) * (size_t)h->nc);
    if (!M) bad = 1;
    if (!bad) {
        rcoder C;
        rc_dec_init(&C, S->bufs[s], S->lens[s]);
        for (int c = 0; c < h->nc; c++) {
            model_init(&M[c]);
            int y0 = r0 * h->vs[c], y1 = r1 * h->vs[c];
            for (int by = y0; by < y1; by++)
                for (int bx = 0; bx < h->bw[c]; bx++) code_block(&C, &M[c], &V, c, bx, by, by > y0, bx > 0);
            size_t nb = (size_t)h->bw[c] * (size_t)(y1 - y0);
            if (memcmp(cf[c], BLK(J->cf, h, c, 0, y0), nb * 64 * 2)) bad = 1;
        }
    }
    free(M);
    for (int c = 0; c < 3; c++) { free(cf[c]); free(V.nz[c]); free(V.nr[c]); free(V.nc_[c]); free(V.dr[c]); }
    if (bad) S->err[s] = -6;
}

static int ctx_alloc(jctx *J, const jhdr *h, int zero) {
    memset(J, 0, sizeof *J);
    J->h = h;
    J->cf = calloc(3, sizeof(int16_t *));
    if (!J->cf) return -2;
    for (int c = 0; c < h->nc; c++) {
        size_t nb = (size_t)h->bw[c] * h->bh[c];
        J->cf[c] = zero ? calloc(nb * 64, 2) : malloc(nb * 64 * 2);
        J->nz[c] = malloc(nb); J->nr[c] = malloc(nb); J->nc_[c] = malloc(nb); J->dr[c] = malloc(nb);
        if (!J->cf[c] || !J->nz[c] || !J->nr[c] || !J->nc_[c] || !J->dr[c]) return -2;
    }
    return 0;
}
static void ctx_free(jctx *J) {
    for (int c = 0; c < 3; c++) {
        if (J->cf) free(J->cf[c]);
        free(J->nz[c]); free(J->nr[c]); free(J->nc_[c]); free(J->dr[c]);
    }
    free(J->cf);
}

/* v6 : blocs par bande JPEG fixes par l'appelant (fonction deterministe du fichier : taille du capteur), 0 = defaut */
int64_t jpg_stripe_blocks = 0;
static int choose_stripes(const jhdr *h) {
    int64_t nb = 0;
    for (int c = 0; c < h->nc; c++) nb += (int64_t)h->bw[c] * h->bh[c];
    int64_t s = nb / (jpg_stripe_blocks > 0 ? jpg_stripe_blocks : JSTRIPE_BLOCKS);
    if (s < 1) s = 1;
    if (s > JMAX_STRIPES) s = JMAX_STRIPES;
    if (s > h->mcuy) s = h->mcuy;
    return (int)s;
}

/* ------------------------------------------------------------------ API */
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

int jpg_scan_bounds(const uint8_t *j, size_t n, size_t *scan_off, size_t *scan_len) {
    jtables();
    jhdr *h = malloc(sizeof *h);
    if (!h) return -2;
    int r = parse_hdr(j, n, h);
    if (!r) {
        size_t i = h->scan_off;
        while (i + 1 < n && !(j[i] == 0xFF && j[i + 1] != 0x00)) i++;
        if (i + 1 >= n) r = -1;
        else {
            *scan_off = h->scan_off;
            *scan_len = i - h->scan_off;
        }
    }
    free(h);
    return r;
}

/* compresse la passe d'un JPEG ; blob malloc ; 0 si succes */
int jpg_pack(const uint8_t *j, size_t n, int nthreads, int verif, uint8_t **blob, size_t *blen, size_t *scan_off, size_t *scan_len) {
    jtables();
    size_t so, sl;
    if (jpg_scan_bounds(j, n, &so, &sl)) return -1;
    jhdr *h = malloc(sizeof *h);
    if (!h) return -2;
    parse_hdr(j, n, h);
    jctx J;
    int r = ctx_alloc(&J, h, 1);
    double T0 = a2_now();
    if (!r) r = huff_decode_all(h, j + so, sl, J.cf);
    double T1 = a2_now();
    if (getenv("JTRACE")) fprintf(stderr, "huffdec %.3f\n", T1 - T0);
    if (!r) {
        int ns = choose_stripes(h);
        sjob S;
        memset(&S, 0, sizeof S);
        S.J = &J; S.ns = ns; S.enc = 1; S.verif = verif;
        S.scan = j + so; S.sl = sl; S.padv = -1; S.herr = 0;
        S.bufs = calloc((size_t)ns, sizeof(uint8_t *));
        S.lens = calloc((size_t)ns, sizeof(size_t));
        S.caps = calloc((size_t)ns, sizeof(size_t));
        S.err = calloc((size_t)ns, sizeof(int));
        for (int s = 0; s < ns; s++) {
            S.caps[s] = sl / ns * 2 + 65536;
            S.bufs[s] = malloc(S.caps[s]);
            if (!S.bufs[s]) r = -2;
        }
        /* bandes + re-encodage Huffman de reference (tache ns) en parallele */
        if (!r) a2_parallel(ns + 1, nthreads, stripe_work, &S);
        if (S.herr) r = S.herr;
        int padv = S.padv;
        size_t tot = 4 + 4 * (size_t)ns;
        for (int s = 0; s < ns; s++) { if (S.err[s]) r = S.err[s]; tot += S.lens[s]; }
        if (!r) {
            uint8_t *o = malloc(tot);
            if (!o) r = -2;
            else {
                o[0] = 1; o[1] = (uint8_t)padv; o[2] = (uint8_t)ns; o[3] = (uint8_t)(ns >> 8);
                size_t p = 4 + 4 * (size_t)ns;
                for (int s = 0; s < ns; s++) {
                    put32(o + 4 + 4 * s, (uint32_t)S.lens[s]);
                    memcpy(o + p, S.bufs[s], S.lens[s]);
                    p += S.lens[s];
                }
                *blob = o; *blen = tot; *scan_off = so; *scan_len = sl;
            }
        }
        for (int s = 0; s < ns; s++) free(S.bufs[s]);
        free(S.bufs); free(S.lens); free(S.caps); free(S.err);
    }
    ctx_free(&J);
    free(h);
    return r;
}

/* restitue la passe : hdr = debut du JPEG (au moins jusqu'au SOS), out = scan_len octets */
int jpg_unpack(const uint8_t *hdr, size_t scan_off, const uint8_t *blob, size_t blen, uint8_t *out, size_t scan_len, int nthreads) {
    jtables();
    if (blen < 4 || blob[0] != 1) return -3;
    jhdr *h = malloc(sizeof *h);
    if (!h) return -2;
    int r = parse_hdr(hdr, scan_off, h);
    if (!r && h->scan_off != scan_off) r = -3;
    int ns = blob[2] | (blob[3] << 8);
    if (!r && (ns < 1 || blen < 4 + 4 * (size_t)ns)) r = -3;
    jctx J;
    memset(&J, 0, sizeof J);
    if (!r) r = ctx_alloc(&J, h, 1);
    if (!r) {
        sjob S;
        S.J = &J; S.ns = ns; S.enc = 0;
        S.bufs = calloc((size_t)ns, sizeof(uint8_t *));
        S.lens = calloc((size_t)ns, sizeof(size_t));
        S.caps = NULL;
        S.verif = 0;
        S.err = calloc((size_t)ns, sizeof(int));
        size_t p = 4 + 4 * (size_t)ns;
        for (int s = 0; s < ns; s++) {
            S.lens[s] = get32(blob + 4 + 4 * s);
            if (p + S.lens[s] > blen) { r = -3; break; }
            S.bufs[s] = (uint8_t *)blob + p;
            p += S.lens[s];
        }
        if (!r) a2_parallel(ns, nthreads, stripe_work, &S);
        for (int s = 0; s < ns; s++) if (S.err[s]) r = S.err[s];
        free(S.bufs); free(S.lens); free(S.err);
    }
    if (!r) {
        int padv = blob[1];
        uint8_t *re = malloc(scan_len + 64);
        int64_t len = re ? huff_encode_all(h, J.cf, re, scan_len + 64, &padv, NULL) : -2;
        if (len != (int64_t)scan_len) r = -4;
        else memcpy(out, re, scan_len);
        free(re);
    }
    ctx_free(&J);
    free(h);
    return r;
}

#ifdef JTEST
int main(int argc, char **argv) {
    int tot0 = 0, tot1 = 0;
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *d = malloc((size_t)n);
        if (fread(d, 1, (size_t)n, f) != (size_t)n) return 1;
        fclose(f);
        uint8_t *blob; size_t bl, so, sl;
        double t0 = a2_now();
        int nth = getenv("JT") ? atoi(getenv("JT")) : 24;
        int r = jpg_pack(d, (size_t)n, nth, 1, &blob, &bl, &so, &sl);
        double t1 = a2_now();
        if (r) { printf("%s : refus %d\n", argv[a], r); continue; }
        uint8_t *o = malloc(sl);
        r = jpg_unpack(d, so, blob, bl, o, sl, 24);
        double t2 = a2_now();
        int ok = !r && !memcmp(o, d + so, sl);
        printf("%s : %ld -> %zu (%.4f) pack %.3fs unpack %.3fs %s\n", argv[a], n, bl + (size_t)n - sl, (double)(bl + n - sl) / n, t1 - t0,
               t2 - t1, ok ? "OK" : "ECHEC");
        tot0 += (int)n; tot1 += (int)(bl + n - sl);
        free(o); free(blob); free(d);
    }
#ifdef JSTAT
    for (int i = 0; i < 7; i++) printf("cat %d : %.0f o\n", i, g_cost[i] / 16);
#endif
    printf("total %d -> %d (%.4f)\n", tot0, tot1, (double)tot1 / tot0);
    return 0;
}
#endif

/* ------------------------------------------------------------------ v7 : pixels de l'apercu (information laterale)
 * IDCT entiere deterministe (table Q13, cumuls 64 bits, arrondis fixes) : identique sur toute plate-forme ; elle
 * n'a pas a egaler l'IDCT du boitier, seulement a etre la meme a l'encodage et au decodage.  Sortie en 1/8 de
 * niveau (Y8 = 8 x Y, non borne), chromas (C - 128) x 8 repliquees a pleine resolution. */
static const int32_t IDM[8][8] = {
    {2896, 4017, 3784, 3406, 2896, 2276, 1567, 799},
    {2896, 3406, 1567, -799, -2896, -4017, -3784, -2276},
    {2896, 2276, -1567, -4017, -2896, 799, 3784, 3406},
    {2896, 799, -3784, -2276, 2896, 3406, -1567, -4017},
    {2896, -799, -3784, 2276, 2896, -3406, -1567, 4017},
    {2896, -2276, -1567, 4017, -2896, -799, 3784, -3406},
    {2896, -3406, 1567, 799, -2896, 4017, -3784, 2276},
    {2896, -4017, 3784, -3406, 2896, -2276, 1567, -799}};
/* entiers 32 bits (debordement defini par -fwrapv : resultat identique partout, meme pour un flux aberrant) ;
 * table Q12 = IDM / 2 ; sortie 8 Y */
static void idct8(const int16_t *X, const uint16_t *q, int32_t out[64]) {
    int32_t F[64], t[64];
    for (int i = 0; i < 64; i++) F[i] = (int32_t)X[NZ[i]] * q[i];
    for (int v = 0; v < 8; v++)
        for (int x = 0; x < 8; x++) {
            int32_t s = 0;
            for (int u = 0; u < 8; u++) s += (IDM[x][u] >> 1) * F[v * 8 + u];
            t[v * 8 + x] = (s + 256) >> 9;
        }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            int32_t s = 0;
            for (int v = 0; v < 8; v++) s += (IDM[y][v] >> 1) * t[v * 8 + x];
            out[y * 8 + x] = (s + 2048) >> 12;
        }
}
typedef struct { const jhdr *h; int16_t **cf; int16_t *pl[3]; int W, H; } pjob;
static void pix_work(void *arg, int i) {
    pjob *P = arg;
    const jhdr *h = P->h;
    /* tache i : une ligne de MCU, toutes composantes */
    for (int c = 0; c < h->nc && c < 3; c++) {
        int sx = h->hmax / h->hs[c], sy = h->vmax / h->vs[c];
        const uint16_t *q = h->q[h->tq[c]];
        for (int by = i * h->vs[c]; by < (i + 1) * h->vs[c] && by < h->bh[c]; by++)
            for (int bx = 0; bx < h->bw[c]; bx++) {
                int32_t o[64];
                idct8(BLK(P->cf, h, c, bx, by), q, o);
                for (int y = 0; y < 8; y++)
                    for (int yy = 0; yy < sy; yy++) {
                        int Y = (by * 8 + y) * sy + yy;
                        if (Y >= P->H) continue;
                        int16_t *row = P->pl[c] + (size_t)Y * P->W;
                        for (int x = 0; x < 8; x++) {
                            int v = o[y * 8 + x] + (c == 0 ? 1024 : 0);
                            v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
                            for (int xx = 0; xx < sx; xx++) {
                                int X = (bx * 8 + x) * sx + xx;
                                if (X < P->W) row[X] = (int16_t)v;
                            }
                        }
                    }
            }
    }
}
int jpg_pixels(const uint8_t *j, size_t n, int nthreads, int16_t **pl, int *W, int *H, int *nc) {
    jtables();
    size_t so, sl;
    if (jpg_scan_bounds(j, n, &so, &sl)) return -1;
    jhdr *h = malloc(sizeof *h);
    if (!h) return -2;
    int r = parse_hdr(j, n, h);
    jctx J;
    if (!r) r = ctx_alloc(&J, h, 1);
    if (!r) r = huff_decode_all(h, j + so, sl, J.cf);
    if (!r) {
        pjob P = {h, J.cf, {NULL, NULL, NULL}, h->W, h->H};
        for (int c = 0; c < h->nc && c < 3; c++) { P.pl[c] = malloc((size_t)h->W * h->H * 2); if (!P.pl[c]) r = -2; }
        if (!r) a2_parallel(h->mcuy, nthreads, pix_work, &P);
        if (r) for (int c = 0; c < 3; c++) free(P.pl[c]);
        else { for (int c = 0; c < 3; c++) pl[c] = c < h->nc ? P.pl[c] : NULL; *W = h->W; *H = h->H; *nc = h->nc < 3 ? h->nc : 3; }
    }
    ctx_free(&J);
    free(h);
    return r;
}

int jpg_dims(const uint8_t *j, size_t n, int *W, int *H, int *nc) {
    jtables();
    size_t so, sl;
    if (jpg_scan_bounds(j, n, &so, &sl)) return -1;
    jhdr *h = malloc(sizeof *h);
    if (!h) return -2;
    int r = parse_hdr(j, n, h);
    if (!r) { *W = h->W; *H = h->H; *nc = h->nc; }
    free(h);
    return r;
}

/* ------------------------------------------------------------------ v7 : apercu de guidage en flux
 * Un fil decode le Huffman de l'apercu et publie le nombre de lignes de MCU pretes ; chaque bande du capteur
 * demande ses lignes de luminance (attente si besoin) et fait elle-meme l'IDCT des blocs qui la concernent. */
struct jguide {
    jhdr h;
    jctx J;
    const uint8_t *scan;
    size_t sl;
    int prog;              /* lignes de MCU decodees ; -1 : erreur */
    a2_thread th;
    int running;
};
static int huff_decode_prog(const jhdr *h, const uint8_t *s, size_t len, int16_t **cf, int *prog) {
    bitr b = {s, s + len, 0, 0};
    int pred[3] = {0, 0, 0};
    for (int my = 0; my < h->mcuy; my++) {
        for (int mx = 0; mx < h->mcux; mx++)
            for (int c = 0; c < h->nc; c++) {
                const jhuff *dc = &h->dc[h->td[c]], *ac = &h->ac[h->ta[c]];
                for (int v = 0; v < h->vs[c]; v++)
                    for (int u = 0; u < h->hs[c]; u++) {
                        int16_t *X = BLK(cf, h, c, mx * h->hs[c] + u, my * h->vs[c] + v);
                        int t = hdec(&b, dc);
                        if (t < 0 || t > 11) return -1;
                        int d = t ? extend(getbits(&b, t), t) : 0;
                        pred[c] += d;
                        if (pred[c] < -32768 || pred[c] > 32767) return -1;
                        X[0] = (int16_t)pred[c];
                        for (int k = 1; k < 64; k++) {
                            int rs = hdec(&b, ac);
                            if (rs < 0) return -1;
                            int r = rs >> 4, sz = rs & 15;
                            if (sz == 0) {
                                if (r == 15) { k += 15; if (k > 63) return -1; continue; }
                                break;
                            }
                            k += r;
                            if (k > 63 || sz > 10) return -1;
                            X[k] = (int16_t)extend(getbits(&b, sz), sz);
                        }
                    }
                if (b.p >= b.end && b.n < 0) return -1;
            }
        __atomic_store_n(prog, my + 1, __ATOMIC_RELEASE);
    }
    return 0;
}
static void jg_run(void *arg) {
    jguide *G = arg;
    if (huff_decode_prog(&G->h, G->scan, G->sl, G->J.cf, &G->prog)) __atomic_store_n(&G->prog, -1, __ATOMIC_RELEASE);
}
int jpg_guide_nc(const jguide *G) { return G->h.nc < 3 ? G->h.nc : 3; }
jguide *jpg_guide_open(const uint8_t *j, size_t n, int *W, int *H) {
    jtables();
    size_t so, sl;
    if (jpg_scan_bounds(j, n, &so, &sl)) return NULL;
    jguide *G = calloc(1, sizeof *G);
    if (!G) return NULL;
    if (parse_hdr(j, n, &G->h) || ctx_alloc(&G->J, &G->h, 1)) { ctx_free(&G->J); free(G); return NULL; }
    G->scan = j + so; G->sl = sl;
    G->running = a2_start(&G->th, jg_run, G);
    *W = G->h.W; *H = G->h.H;
    return G;
}
/* lignes [y0, y1) de la composante c (0 : 8 Y ; 1, 2 : 8 (C - 128), repliquees a pleine resolution), non bornees,
 * dans out ((y1 - y0) x W) ; 0 si succes */
int jpg_guide_rows(jguide *G, int c, int y0, int y1, int16_t *out) {
    const jhdr *h = &G->h;
    if (y0 < 0 || y1 > h->H || y0 >= y1 || c >= h->nc) return -1;
    int sx = h->hmax / h->hs[c], sy = h->vmax / h->vs[c];
    int by0 = y0 / sy / 8, by1 = (y1 - 1) / sy / 8;
    int need = by1 / h->vs[c] + 1;
    int pr;
    while ((pr = __atomic_load_n(&G->prog, __ATOMIC_ACQUIRE)) < need && pr >= 0) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    if (pr < 0) return -1;
    const uint16_t *q = h->q[h->tq[c]];
    int W = h->W;
    for (int by = by0; by <= by1; by++)
        for (int bx = 0; bx < h->bw[c] && bx * 8 * sx < W; bx++) {
            int32_t o[64];
            idct8(BLK(G->J.cf, h, c, bx, by), q, o);
            for (int y = 0; y < 8; y++)
                for (int yy = 0; yy < sy; yy++) {
                    int Y = (by * 8 + y) * sy + yy;
                    if (Y < y0 || Y >= y1) continue;
                    int16_t *row = out + (size_t)(Y - y0) * W;
                    for (int x = 0; x < 8; x++) {
                        int v = o[y * 8 + x] + (c ? 0 : 1024);
                        int16_t t = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
                        for (int xx = 0; xx < sx; xx++) { int X = (bx * 8 + x) * sx + xx; if (X < W) row[X] = t; }
                    }
                }
        }
    return 0;
}
int jpg_guide_close(jguide *G) {
    if (!G) return 0;
    if (G->running) a2_join(G->th);
    int ok = G->prog == G->h.mcuy;
    ctx_free(&G->J);
    free(G);
    return ok ? 0 : -1;
}
