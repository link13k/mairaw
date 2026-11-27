/* SPDX-License-Identifier: Apache-2.0 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, fseeko, pthreads */
#endif
/* MaiRaw: compresseur d'octets generique par melange de contextes (CM), 100 % entier, sans dependance.
 * Sert au squelette des RAW (en-tetes TIFF, notes du fabricant, en-tetes JPEG...) et au mode de secours
 * (fichier quelconque). Morceaux independants (modeles reinitialises) codes en parallele pour les gros fichiers.
 *
 * Par bit : 9 modeles (ordres 0, 1, 2, 3, 4, 6, creux (-2,-3), creux (-4,-8), enregistrement de 12 octets),
 * compteurs adaptatifs (probabilite 16 bits + compte) dans des tables hachees ; melangeur logistique (poids
 * choisis par l'octet partiel) ; APM sur l'ordre 1 ; codeur d'intervalle binaire (rc.h).
 * Format : "C" u8 version, u64 taille, u32 taille de morceau, u32 nb, nb x u32 longueurs, flux. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"
#include "rc.h"
#include "cm.h"

#define NM 9
#ifndef MXA
#define MXA 8
#endif
#ifndef MXN
#define MXN 128
#endif
#ifndef APMG
#define APMG 0
#endif
#ifndef CMLR
#define CMLR 14
#endif
#include "logist.h"
#define SQ dac_sq                 /* logistique : [-2047, 2047] -> [1, 4095] (indice d + 2048), voir logist.h */
#define ST dac_st                 /* réciproque */
static volatile int g_cm_init = 0;
static void cm_tables(void) {
    if (g_cm_init) return;
    rc_tables();
    dac_logist_init();
    g_cm_init = 1;
}
static inline int squash(int d) { if (d > 2047) d = 2047; if (d < -2047) d = -2047; return SQ[d + 2048]; }

typedef struct {
    int tb, nm;              /* log2 de la taille des tables ; modeles actifs */
    uint32_t *t[NM];         /* p16 << 16 | compte */
    uint32_t idx[NM], base[NM];
    uint32_t h[NM];
    int32_t w[320][NM + 2];
    uint32_t wn[320];        /* nombre de mises a jour de chaque jeu de poids (pas decroissant) */
    uint16_t apm[65536][33];
    int x[NM + 2];
    /* modele de correspondance */
    const uint8_t *buf;
    uint8_t *obuf;
    size_t pos, mptr;
    int mlen, mbit, mctx;
    uint32_t *mt;
    int mtb;
    uint16_t mp[64][2];
    int pm, apw, api;
    uint32_t c0, c4, c8;
    uint8_t hist[32];
    int hp;
} cmstate;

/* (DERIVATIONS.md, section 6.3) : hachage multiplicatif de Fibonacci (Knuth) sur 64 bits.
 * z = (a 2^32 + b) K mod 2^64, K = impair le plus proche de 2^64 / phi ; les bits de poids fort de z dependent de
 * tous les bits de l'entree : on rend les 32 bits de poids fort, et l'appelant prend TOUJOURS les bits de poids fort.
 * Un second tour (z' = (z_haut ^ z_bas) K) melange les deux moities pour les entrees voisines. */
#define FIBK 0x9E3779B97F4A7C15ull
static uint32_t hash32(uint32_t a, uint32_t b) {
    uint64_t z = (((uint64_t)a << 32) | b) * FIBK;
    z = ((z >> 32) ^ (z << 32) ^ (z & 0xFFFFFFFFu)) * FIBK;
    return (uint32_t)(z >> 32);
}

static int cm_init_state(cmstate *s, size_t n, int prof) {
    memset(s->t, 0, sizeof s->t);
    memset(s->x, 0, sizeof s->x);
    memset(s->wn, 0, sizeof s->wn);
    s->mt = NULL;
    s->nm = prof == 2 ? 5 : NM;
    int tb = 12;
    while (tb < 20 && ((size_t)1 << tb) < n * 2) tb++;
    s->tb = tb;
    for (int i = 0; i < s->nm; i++) {
        s->t[i] = malloc(sizeof(uint32_t) << tb);
        if (!s->t[i]) return -2;
        for (size_t k = 0; k < ((size_t)1 << tb); k++) s->t[i][k] = 0x80000000u;
    }
    for (int c = 0; c < 320; c++) for (int i = 0; i <= NM + 1; i++) s->w[c][i] = i < NM + 1 ? 22000 : 0;
    s->mtb = tb - 2 < 12 ? 12 : tb - 2;
    s->mt = calloc((size_t)1 << s->mtb, sizeof(uint32_t));
    if (!s->mt) return -2;
    s->pos = 0; s->mptr = 0; s->mlen = 0; s->mctx = -1;
    for (int i = 0; i < 64; i++) { s->mp[i][0] = 32768; s->mp[i][1] = 32768; }
    for (int c = 0; c < 65536; c++) for (int j = 0; j < 33; j++) s->apm[c][j] = (uint16_t)(squash((j - 16) * 128) * 16);
    s->c0 = 1; s->c4 = 0; s->c8 = 0; s->hp = 0;
    memset(s->hist, 0, sizeof s->hist);
    memset(s->h, 0, sizeof s->h);
    return 0;
}
static void cm_free_state(cmstate *s) { for (int i = 0; i < NM; i++) free(s->t[i]); free(s->mt); }

static inline uint8_t H(const cmstate *s, int k) { return s->hist[(s->hp - k) & 31]; }   /* k-ieme octet precedent */

static void byte_update(cmstate *s) {
    uint32_t c4 = s->c4;
    s->h[0] = 0;
    s->h[1] = hash32(1, c4 & 0xFF);
    s->h[2] = hash32(2, c4 & 0xFFFF);
    s->h[3] = hash32(3, c4 & 0xFFFFFF);
    s->h[4] = hash32(4, c4);
    s->h[5] = hash32(5 + ((s->c8 & 0xFFFF) << 8), c4);
    s->h[6] = hash32(6, (c4 >> 8) & 0xFFFF);
    s->h[7] = hash32(7, ((c4 >> 24) & 0xFF) | ((s->c8 >> 16) & 0xFF00));
    s->h[8] = hash32(8, H(s, 12) | (H(s, 24) << 8));
    /* correspondance : prolonge ou cherche (hachage des 5 derniers octets) */
    size_t pos = s->pos;
    if (s->mlen > 0 && s->buf[s->mptr] == (uint8_t)c4) { if (s->mlen < 65535) s->mlen++; s->mptr++; }
    else s->mlen = 0;
    if (pos >= 5) {
        uint32_t hh = hash32(9, c4 ^ ((uint32_t)H(s, 4) << 24) ^ ((uint32_t)H(s, 5) * 0x10101u)) >> (32 - s->mtb);
        if (s->mlen == 0) {
            uint32_t cand = s->mt[hh];
            if (cand > 0) {
                int l = 0;
                while (l < 32 && (size_t)l < cand && s->buf[cand - 1 - l] == s->buf[pos - 1 - l]) l++;
                if (l >= 4) { s->mlen = l; s->mptr = cand; }
            }
        }
        s->mt[hh] = (uint32_t)pos;
    }
}

static inline int cm_bit(cmstate *s, rcoder *C, int bit) {
    uint32_t c0 = s->c0;
    int dot = 0;
    s->mctx = -1;
    s->x[NM] = 0;
    if (s->mlen > 0) {
        int eb = s->buf[s->mptr] | 256, nb = 31 - __builtin_clz(c0);
        if ((uint32_t)(eb >> (8 - nb)) == c0) {
            s->mbit = (eb >> (7 - nb)) & 1;
            int lc = s->mlen < 16 ? s->mlen : s->mlen < 32 ? 16 + ((s->mlen - 16) >> 2) : s->mlen < 64 ? 20 + ((s->mlen - 32) >> 3) : 24;
            s->mctx = lc * 2 + s->mbit;
            s->x[NM] = ST[s->mp[lc][s->mbit] >> 4];
        } else s->mlen = 0;
    }
    int wsel = s->mctx >= 0 ? 256 + s->mctx : (int)c0;
    int32_t *w = s->w[wsel];
    int nb_ = 31 - __builtin_clz(c0);
    if (nb_ == 0 || nb_ == 4) {                     /* debut de quartet : une ligne de cache de 16 compteurs */
        for (int i = 1; i < s->nm; i++) s->base[i] = (hash32(s->h[i], c0) >> (32 - s->tb)) & ~15u;
    }
    for (int i = 0; i < s->nm; i++) {
        uint32_t ix = i == 0 ? c0 : s->base[i] | (nb_ < 4 ? c0 : ((c0 & ((1u << (nb_ - 4)) - 1)) | (1u << (nb_ - 4))));
        s->idx[i] = ix;
        int p12 = (int)(s->t[i][ix] >> 20);
        s->x[i] = ST[p12];
        dot += (int)(((int64_t)s->x[i] * w[i]) >> 16);
    }
    dot += (int)(((int64_t)s->x[NM] * w[NM]) >> 16);
    s->x[NM + 1] = 256;
    dot += (int)(((int64_t)256 * w[NM + 1]) >> 16);
    int pm = squash(dot);
    /* APM (ordre 1 + octet partiel), interpolation sur 33 points */
    int sv = ST[pm] + 2048;
    int lo = sv >> 7, wt = sv & 127;
    uint16_t *a = s->apm[((s->c4 & 0xFF) << 8) | c0];
    int pa = (a[lo] * (128 - wt) + a[lo + 1] * wt) >> 11;   /* 12 bits */
    int p = (pm + 3 * pa) >> 2;
    if (p < 1) p = 1;
    if (p > 4095) p = 4095;
    bit = rc_bit(C, (uint32_t)p << 4, bit);
    /* apprentissage */
#if MXA
    /* (DERIVATIONS 5.1) : pas eta_n = eta_inf (1 + MXA / (1 + n / MXN)) : grand au debut, eta_inf ensuite */
    uint32_t wn = s->wn[wsel]; s->wn[wsel] = wn + (wn < 0xFFFFFFu);
    int err = ((bit << 12) - pm) * (6 + (int)((6u * MXA * MXN) / (MXN + wn)));
#else
    int err = ((bit << 12) - pm) * 6;
#endif
    for (int i = 0; i <= NM + 1; i++) w[i] += (s->x[i] * err) >> CMLR;
    if (s->mctx >= 0) {
        uint16_t *m = &s->mp[s->mctx >> 1][s->mctx & 1];
        int tg = bit ? 65535 : 0;
        *m = (uint16_t)(*m + ((tg - *m) >> 6));
    }
    for (int i = 0; i < s->nm; i++) {
        uint32_t *t = &s->t[i][s->idx[i]];
        uint32_t v = *t;
        int n = (int)(v & 0x3FF), pp = (int)(v >> 16);
        int lim = 60;
        int32_t r = A2_RT[n < AP_NMAX ? n : AP_NMAX];
        int tg = bit ? 65535 : 0;
        pp += (int)(((int64_t)(tg - pp) * r) >> 16);
        if (pp < 32) pp = 32;
        if (pp > 65503) pp = 65503;
        if (n < lim) n++;
        *t = ((uint32_t)pp << 16) | (uint32_t)n;
    }
    {
        int tg = bit ? 65535 : 0;
#if APMG
        /* (DERIVATIONS 5.2) : f(s) = (1 - t) a_lo + t a_hi ; gradient de (y - f)^2 / 2 : a_k += eta (y - f) phi_k(s) */
        int ef = tg - ((a[lo] * (128 - wt) + a[lo + 1] * wt) >> 7);
        int na = a[lo] + ((ef * (128 - wt)) >> APMG), nb = a[lo + 1] + ((ef * wt) >> APMG);
        a[lo] = (uint16_t)(na < 0 ? 0 : na > 65535 ? 65535 : na);
        a[lo + 1] = (uint16_t)(nb < 0 ? 0 : nb > 65535 ? 65535 : nb);
#else
        a[lo] = (uint16_t)(a[lo] + (((tg - a[lo]) * (128 - wt)) >> 13));
        a[lo + 1] = (uint16_t)(a[lo + 1] + (((tg - a[lo + 1]) * wt) >> 13));
#endif
    }
    c0 = (c0 << 1) | (uint32_t)bit;
    if (c0 >= 256) {
        uint8_t c = (uint8_t)c0;
        s->c8 = (s->c8 << 8) | (s->c4 >> 24);
        s->c4 = (s->c4 << 8) | c;
        s->hp = (s->hp + 1) & 31;
        s->hist[s->hp] = c;
        c0 = 1;
        s->c0 = c0;
        if (s->obuf) s->obuf[s->pos] = c;
        s->pos++;
        byte_update(s);
    } else s->c0 = c0;
    return bit;
}

typedef struct {
    const uint8_t *in;
    uint8_t *out;
    size_t n, chunk;
    int nch, enc, prof;
    uint8_t **bufs;
    size_t *lens;
    int *err;
} cmjob;

static void cm_chunk(void *arg, int k) {
    cmjob *J = arg;
    size_t a = (size_t)k * J->chunk, len = J->n - a < J->chunk ? J->n - a : J->chunk;
    cmstate *s = malloc(sizeof *s);
    if (!s || cm_init_state(s, len, J->prof)) { if (s) cm_free_state(s); free(s); J->err[k] = -2; return; }
    s->buf = J->enc ? J->in + a : J->out + a;
    s->obuf = J->enc ? NULL : J->out + a;
    byte_update(s);
    rcoder C;
    if (J->enc) {
        size_t cap = len + len / 8 + 1024;
        J->bufs[k] = malloc(cap);
        if (!J->bufs[k]) { J->err[k] = -2; cm_free_state(s); free(s); return; }
        rc_enc_init(&C, J->bufs[k], cap);
        for (size_t i = 0; i < len; i++) {
            int c = J->in[a + i];
            for (int b = 7; b >= 0; b--) cm_bit(s, &C, (c >> b) & 1);
            if (C.err) break;
        }
        J->lens[k] = rc_enc_flush(&C);
        if (C.err) J->err[k] = -2;
    } else {
        rc_dec_init(&C, J->bufs[k], J->lens[k]);
        for (size_t i = 0; i < len; i++) {
            for (int b = 0; b < 8; b++) cm_bit(s, &C, 0);
        }
    }
    cm_free_state(s);
    free(s);
}

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

int cm_compress(const uint8_t *in, size_t n, uint8_t **out, size_t *olen, int nthreads) {
    cm_tables();
    cmjob J;
    memset(&J, 0, sizeof J);
    J.in = in; J.n = n; J.enc = 1;
    /* morceaux : 4 Mo, ou plus petits pour occuper 24 fils (>= 512 Ko) ; ne depend pas du nombre de fils reel
     * (archive identique quelle que soit la machine) */
    J.chunk = CM_CHUNK;
    if (n / 24 < J.chunk) {
        size_t c = (n + 23) / 24;
        J.chunk = c < ((size_t)512 << 10) ? ((size_t)512 << 10) : c;
    }
    J.prof = n > CM_FAST_ABOVE ? 2 : 1;
    J.nch = n ? (int)((n + J.chunk - 1) / J.chunk) : 0;
    J.bufs = calloc((size_t)J.nch + 1, sizeof(uint8_t *));
    J.lens = calloc((size_t)J.nch + 1, sizeof(size_t));
    J.err = calloc((size_t)J.nch + 1, sizeof(int));
    int r = (!J.bufs || !J.lens || !J.err) ? -2 : 0;
    if (!r) a2_parallel(J.nch, nthreads > CM_MAXT ? CM_MAXT : nthreads, cm_chunk, &J);
    size_t tot = 18 + 4 * (size_t)J.nch;
    for (int k = 0; k < J.nch && !r; k++) { if (J.err[k]) r = J.err[k]; tot += J.lens[k]; }
    if (!r) {
        uint8_t *o = malloc(tot);
        if (!o) r = -2;
        else {
            o[0] = 'C'; o[1] = (uint8_t)J.prof;
            put32(o + 2, (uint32_t)n); put32(o + 6, (uint32_t)((uint64_t)n >> 32));
            put32(o + 10, (uint32_t)J.chunk); put32(o + 14, (uint32_t)J.nch);
            size_t p = 18 + 4 * (size_t)J.nch;
            for (int k = 0; k < J.nch; k++) {
                put32(o + 18 + 4 * k, (uint32_t)J.lens[k]);
                memcpy(o + p, J.bufs[k], J.lens[k]);
                p += J.lens[k];
            }
            *out = o; *olen = tot;
        }
    }
    for (int k = 0; k < J.nch; k++) free(J.bufs[k]);
    free(J.bufs); free(J.lens); free(J.err);
    return r;
}

/* taille d'origine d'un flux CM (ou -1) */
int64_t cm_size(const uint8_t *in, size_t n) {
    if (n < 18 || in[0] != 'C' || (in[1] != 1 && in[1] != 2)) return -1;
    return (int64_t)(get32(in + 2) | ((uint64_t)get32(in + 6) << 32));
}

int cm_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t olen, int nthreads) {
    cm_tables();
    if (cm_size(in, n) != (int64_t)olen) return -3;
    cmjob J;
    memset(&J, 0, sizeof J);
    J.out = out; J.n = olen; J.enc = 0;
    J.prof = in[1];
    J.chunk = get32(in + 10);
    J.nch = (int)get32(in + 14);
    if (J.chunk == 0 || (uint64_t)J.nch != (olen + J.chunk - 1) / J.chunk || 18 + 4 * (size_t)J.nch > n) return -3;
    J.bufs = calloc((size_t)J.nch + 1, sizeof(uint8_t *));
    J.lens = calloc((size_t)J.nch + 1, sizeof(size_t));
    J.err = calloc((size_t)J.nch + 1, sizeof(int));
    if (!J.bufs || !J.lens || !J.err) { free(J.bufs); free(J.lens); free(J.err); return -2; }
    size_t p = 18 + 4 * (size_t)J.nch;
    int r = 0;
    for (int k = 0; k < J.nch; k++) {
        J.lens[k] = get32(in + 18 + 4 * k);
        if (p + J.lens[k] > n) { r = -3; break; }
        J.bufs[k] = (uint8_t *)in + p;
        p += J.lens[k];
    }
    if (!r) a2_parallel(J.nch, nthreads > CM_MAXT ? CM_MAXT : nthreads, cm_chunk, &J);
    for (int k = 0; k < J.nch && !r; k++) if (J.err[k]) r = J.err[k];
    free(J.bufs); free(J.lens); free(J.err);
    return r;
}

#ifdef CMTEST
#include <stdio.h>
int main(int argc, char **argv) {
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *d = malloc((size_t)n + 1);
        if (fread(d, 1, (size_t)n, f) != (size_t)n) return 1;
        fclose(f);
        uint8_t *z; size_t zl;
        double t0 = a2_now();
        if (cm_compress(d, (size_t)n, &z, &zl, 24)) { printf("echec\n"); continue; }
        double t1 = a2_now();
        uint8_t *o = malloc((size_t)n + 1);
        int r = cm_decompress(z, zl, o, (size_t)n, 24);
        double t2 = a2_now();
        printf("%s : %ld -> %zu  %.3fs %.3fs %s\n", argv[a], n, zl, t1 - t0, t2 - t1, !r && !memcmp(o, d, (size_t)n) ? "OK" : "ECHEC");
        free(o); free(z); free(d);
    }
    return 0;
}
#endif
