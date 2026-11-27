/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: compresseur d'octets generique (melange de contextes) */
#ifndef A2_CM_H
#define A2_CM_H
#include <stdint.h>
#include <stddef.h>
#define CM_CHUNK ((size_t)4 << 20)
#define CM_MAXT 24
#define CM_FAST_ABOVE ((size_t)16 << 20)   /* au-dela : profil rapide (5 modeles + correspondance) */
int cm_compress(const uint8_t *in, size_t n, uint8_t **out, size_t *olen, int nthreads);
int64_t cm_size(const uint8_t *in, size_t n);
int cm_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t olen, int nthreads);
#endif
