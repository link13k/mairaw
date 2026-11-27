/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: recompression sans perte des apercus JPEG */
#ifndef A2_JPG_H
#define A2_JPG_H
#include <stdint.h>
#include <stddef.h>
#ifndef JSTRIPE_BLOCKS
#define JSTRIPE_BLOCKS 120000
/* v7 : pixels de l'apercu (IDCT entiere) : pl[0] = 8 Y, pl[1..2] = 8 (C-128) a pleine resolution (malloc) */
int jpg_pixels(const uint8_t *j, size_t n, int nthreads, int16_t **pl, int *W, int *H, int *nc);
int jpg_dims(const uint8_t *j, size_t n, int *W, int *H, int *nc);
/* v7 : apercu de guidage en flux (Huffman dans un fil, IDCT a la demande par lignes) */
typedef struct jguide jguide;
jguide *jpg_guide_open(const uint8_t *j, size_t n, int *W, int *H);
int jpg_guide_rows(jguide *G, int c, int y0, int y1, int16_t *out);
int jpg_guide_nc(const jguide *G);
int jpg_guide_close(jguide *G);
#endif
#ifndef JMAX_STRIPES
#define JMAX_STRIPES 32
/* v7 : pixels de l'apercu (IDCT entiere) : pl[0] = 8 Y, pl[1..2] = 8 (C-128) a pleine resolution (malloc) */
int jpg_pixels(const uint8_t *j, size_t n, int nthreads, int16_t **pl, int *W, int *H, int *nc);
int jpg_dims(const uint8_t *j, size_t n, int *W, int *H, int *nc);
/* v7 : apercu de guidage en flux (Huffman dans un fil, IDCT a la demande par lignes) */
typedef struct jguide jguide;
jguide *jpg_guide_open(const uint8_t *j, size_t n, int *W, int *H);
int jpg_guide_rows(jguide *G, int c, int y0, int y1, int16_t *out);
int jpg_guide_nc(const jguide *G);
int jpg_guide_close(jguide *G);
#endif
/* bornes de la passe entropique (apres le SOS, jusqu'au marqueur suivant exclu) ; 0 si JPEG pris en charge */
int jpg_scan_bounds(const uint8_t *j, size_t n, size_t *scan_off, size_t *scan_len);
/* compresse la passe ; *blob (malloc) ; verifie le re-encodage Huffman et, si verif, redecode chaque bande ; 0 si succes */
int jpg_pack(const uint8_t *j, size_t n, int nthreads, int verif, uint8_t **blob, size_t *blen, size_t *scan_off, size_t *scan_len);
/* restitue la passe dans out (scan_len octets) ; hdr : debut du JPEG jusqu'au SOS inclus (scan_off octets) */
int jpg_unpack(const uint8_t *hdr, size_t scan_off, const uint8_t *blob, size_t blen, uint8_t *out, size_t scan_len, int nthreads);
/* v7 : pixels de l'apercu (IDCT entiere) : pl[0] = 8 Y, pl[1..2] = 8 (C-128) a pleine resolution (malloc) */
int jpg_pixels(const uint8_t *j, size_t n, int nthreads, int16_t **pl, int *W, int *H, int *nc);
int jpg_dims(const uint8_t *j, size_t n, int *W, int *H, int *nc);
/* v7 : apercu de guidage en flux (Huffman dans un fil, IDCT a la demande par lignes) */
typedef struct jguide jguide;
jguide *jpg_guide_open(const uint8_t *j, size_t n, int *W, int *H);
int jpg_guide_rows(jguide *G, int c, int y0, int y1, int16_t *out);
int jpg_guide_nc(const jguide *G);
int jpg_guide_close(jguide *G);
#endif
