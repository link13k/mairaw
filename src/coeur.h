/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: COEUR = compression d'un plan capteur generique (CFA 2x2), independant du format RAW. */
#ifndef A2_COEUR_H
#define A2_COEUR_H
#include <stdint.h>
#include <stddef.h>
/* parametres du plan (bits, noir, blanc : informatifs, conserves dans l'archive pour les lecteurs futurs ;
 * le coeur s'adapte seul aux valeurs effectivement presentes) */
typedef struct { int W, H, bits, black, white; } a2_plane;
/* canvas : H lignes de W valeurs (pas = stride) ; ordre_in[0] < 0 : ordre des plans CFA choisi seul.
 * Retourne la taille du flux ou < 0. */
/* v7 : apercu servant d'information laterale (pixels 8 Y de l'apercu, w x h ; site capteur (X, Y) <-> apercu
 * (X - offx, Y - offy), coordonnees bornees) ; NULL : sans */
typedef struct {
    int (*rows)(void *ctx, int c, int y0, int y1, int16_t *out);   /* lignes [y0, y1) de la composante c (0 : 8 Y ;
                                                                   * 1, 2 : 8 (C-128)), w valeurs chacune ; 0 si succes */
    void *ctx;
    int w, h, offx, offy, nc;
} v4_guide;
int64_t v4_encode(const uint16_t *canvas, int W, int H, int64_t stride, const int32_t *ordre_in, int nb, int nthreads, uint8_t *out,
                  int64_t cap, const v4_guide *guide);
/* 1 : chaque bande est redecodee et comparee pendant l'encodage (erreur -7 sinon) */
extern int v4_verif;
int v4_info(const uint8_t *in, int64_t n, int32_t *wh);
int v4_decode(const uint8_t *in, int64_t n, uint16_t *canvas, int64_t stride, int nthreads, const v4_guide *guide);
/* tuiles LJ92 (lecteurs TIFF/DNG/ARW compresses) : decodage / re-encodage exacts en parallele */
int v4_lj92_decode_all(const uint8_t *file, int ntiles, const int64_t *offs, const int64_t *cnts, int nx, int TW, int TH, uint16_t *canvas,
                       int64_t cstride, int32_t *info, int nthreads);
int v4_lj92_encode_all(uint8_t *file, int ntiles, const int64_t *offs, int nx, int TW, int TH, const uint16_t *canvas, int64_t cstride,
                       int32_t *info, int nthreads);
#endif
