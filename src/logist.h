/* SPDX-License-Identifier: Apache-2.0
 * DAC : fonction logistique et sa réciproque, en entiers, pour le mélange de modèles.
 *
 *   dac_sq[d + 2048] = arrondi(4096 / (1 + exp(-d / 256))), d dans [-2047, 2047], borné à [1, 4095]
 *   dac_st[p]        = l'entier d dans [-2047, 2047] dont la logistique exacte est la plus proche de p
 *
 * Construction : exp(-k/256) est obtenu par multiplications successives par R = arrondi(exp(-1/256) * 2^30)
 * (R = 1069555701), en virgule fixe Q30 sur 64 bits. Tout le calcul est entier : les tables sont identiques
 * sur toutes les cibles et avec tous les compilateurs. La symétrie sq(-d) = 4096 - sq(d) est imposée.
 * La réciproque est « au plus proche » (et non « premier d dont l'arrondi atteint p »), sur une logistique
 * calculée en 16 bits fractionnaires, ce qui la rend plus exacte au centre comme aux extrémités. */
#ifndef DAC_LOGIST_H
#define DAC_LOGIST_H
#include <stdint.h>

static int16_t dac_sq[4096];   /* indice d + 2048 ; dac_sq[0] (d = -2048) = 1 */
static int16_t dac_st[4096];

static void dac_logist_init(void) {
    static volatile int fait = 0;
    if (fait) return;
    enum { R = 1069555701 };                  /* exp(-1/256) en Q30 */
    static uint64_t L[2048];                  /* logistique exacte x 2^16, d = 0..2047 */
    uint64_t e = (uint64_t)1 << 30;           /* exp(-d/256) en Q30 */
    for (int d = 0; d < 2048; d++) {
        uint64_t den = ((uint64_t)1 << 30) + e;
        L[d] = (((uint64_t)4096 << 46) + den / 2) / den;                       /* 4096 * 2^16 / (1 + e) */
        int s = (int)((((uint64_t)4096 << 30) + den / 2) / den);              /* arrondi a l'entier */
        if (s > 4095) s = 4095;
        dac_sq[2048 + d] = (int16_t)s;
        dac_sq[2048 - d] = (int16_t)(4096 - s);
        e = (e * R + ((uint64_t)1 << 29)) >> 30;
    }
    dac_sq[0] = 1;
    for (int i = 0; i < 4096; i++) if (dac_sq[i] < 1) dac_sq[i] = 1;
    /* réciproque : logistique exacte de d (d < 0 : 4096 * 2^16 - L[-d]) ; parcours croissant en d */
    int d = -2047;
    for (int p = 0; p < 4096; p++) {
        int64_t t = (int64_t)p << 16;
        for (;;) {
            if (d >= 2047) break;
            int64_t a = d >= 0 ? (int64_t)L[d] : ((int64_t)4096 << 16) - (int64_t)L[-d];
            int64_t b = d + 1 >= 0 ? (int64_t)L[d + 1] : ((int64_t)4096 << 16) - (int64_t)L[-(d + 1)];
            if ((b > t ? b - t : t - b) <= (a > t ? a - t : t - a)) d++; else break;
        }
        dac_st[p] = (int16_t)d;
    }
    fait = 1;
}
#endif
