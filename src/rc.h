/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: codeur d'intervalle binaire (32 bits, retenue propagee dans le tampon, DERIVATIONS 6.1) et probabilites adaptatives.
 * 100 % entier : meme flux sur toutes les cibles. p = probabilite du bit 1 sur 16 bits. */
#ifndef A2_RC_H
#define A2_RC_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    int enc, err;
    /* encodeur */
    uint64_t low;
    uint32_t range;
    uint8_t cache;
    uint64_t csize;
    uint8_t *p, *end, *start;
    /* decodeur */
    uint32_t code;
    const uint8_t *ip, *iend;
} rcoder;

/* (DERIVATIONS.md, section 6) : intervalle [low, low + range), range dans [2^24, 2^32) ; une retenue (bit 32
 * de low) est propagee en arriere dans le tampon deja ecrit ; fin : la valeur de l'intervalle qui a le plus d'octets
 * nuls terminaux (le decodeur complete par des zeros). */
static void rc_carry(rcoder *c) {
    uint8_t *q = c->p;
    for (;;) {
        if (q == c->start) { c->err = 1; break; }
        if (*--q != 0xFF) { (*q)++; break; }
        *q = 0;
    }
    c->low &= 0xFFFFFFFFu;
}
static inline void rc_shift(rcoder *c) {
    if (c->p < c->end) *c->p++ = (uint8_t)(c->low >> 24); else c->err = 1;
    c->low = (c->low & 0x00FFFFFFu) << 8;
}
static void rc_enc_init(rcoder *c, uint8_t *buf, size_t cap) {
    c->enc = 1; c->err = 0; c->low = 0; c->range = 0xFFFFFFFFu; c->cache = 0; c->csize = 0;
    c->p = c->start = buf; c->end = buf + cap;
}
/* retourne la longueur ecrite */
static size_t rc_enc_flush(rcoder *c) {
    uint64_t hi = c->low + c->range - 1, V = c->low;
    int k;
    for (k = 32; k > 0; k -= 8) { V = ((c->low + (1ull << k) - 1) >> k) << k; if (V <= hi) break; }
    if (k == 0) V = c->low;
    c->low = V;
    if (c->low >> 32) rc_carry(c);
    for (int i = 0; i < (32 - k) / 8; i++) rc_shift(c);
    return (size_t)(c->p - c->start);
}
static void rc_dec_init(rcoder *c, const uint8_t *buf, size_t n) {
    c->enc = 0; c->err = 0; c->ip = buf; c->iend = buf + n; c->code = 0; c->range = 0xFFFFFFFFu;
    for (int i = 0; i < 4; i++) c->code = (c->code << 8) | (c->ip < c->iend ? *c->ip++ : 0);
}
/* code (ou decode) un bit de probabilite p1 (du bit 1) dans [1, 65535] */
static inline int rc_bit(rcoder *c, uint32_t p1, int bit) {
    uint32_t bound = (c->range >> 16) * p1;
    if (c->enc) {
        if (bit) c->range = bound; else { c->low += bound; c->range -= bound; if (c->low >> 32) rc_carry(c); }
        while (c->range < (1u << 24)) { c->range <<= 8; rc_shift(c); }
    } else {
        if (c->code < bound) { c->range = bound; bit = 1; }
        else { c->code -= bound; c->range -= bound; bit = 0; }
        while (c->range < (1u << 24)) { c->range <<= 8; c->code = (c->code << 8) | (c->ip < c->iend ? *c->ip++ : 0); }
    }
    return bit;
}
/* bits equiprobables (n <= 16) */
static inline uint32_t rc_direct(rcoder *c, uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = n - 1; i >= 0; i--) r = (r << 1) | (uint32_t)rc_bit(c, 32768, (int)((v >> i) & 1));
    return r;
}

/* probabilite adaptative a deux vitesses : taux 1/(n+1.5) puis plafonds 2^-RA et 2^-RB */
typedef struct { uint16_t a, b; uint16_t n; } aprob;
static const aprob AP_INIT = {32768, 32768, 0};
#define AP_NMAX 255
static int32_t A2_RT[AP_NMAX + 1];        /* 2^16 / (n + 1.5) */
static void rc_tables(void) {
    for (int n = 0; n <= AP_NMAX; n++) A2_RT[n] = (int32_t)(131072 / (2 * n + 3));
}
static inline uint32_t ap_get(const aprob *p) { return ((uint32_t)p->a + p->b) >> 1; }
static inline void ap_upd(aprob *p, int bit, int ra, int rb) {
    int n = p->n;
    int32_t r = A2_RT[n];
    int32_t r1 = r > (65536 >> ra) ? r : (65536 >> ra);
    int32_t r2 = r > (65536 >> rb) ? r : (65536 >> rb);
    int32_t t = bit ? 65535 - 32 : 32;
    p->a = (uint16_t)(p->a + (int32_t)(((int64_t)(t - (int32_t)p->a) * r1) >> 16));
    p->b = (uint16_t)(p->b + (int32_t)(((int64_t)(t - (int32_t)p->b) * r2) >> 16));
    p->n = (uint16_t)(n + (n < AP_NMAX));
}
static inline int ap_code(rcoder *c, aprob *p, int bit, int ra, int rb) {
    bit = rc_bit(c, ap_get(p), bit);
    ap_upd(p, bit, ra, rb);
    return bit;
}
#endif
