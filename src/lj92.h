/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DAC_LJ92_H
#define DAC_LJ92_H
#include <stdint.h>
#include <stddef.h>

typedef struct { uint8_t bits[16]; uint8_t vals[256]; } lj92_huff;

typedef struct {
    int precision, height, width, nf, predictor, pt;
    size_t header_len;     /* bytes before the entropy-coded segment (kept verbatim) */
    size_t ecs_off, ecs_len;
    lj92_huff huff[4];
    int code[4][256], size[4][256];
    int maxcode[4][18], valptr[4][18], mincode[4][18], vals[4][256];
} lj92_info;

int lj92_parse(const uint8_t *tile, size_t n, lj92_info *t);
/* out: height*width*nf samples. padlen/padbits describe the unused bits of the last byte. */
int lj92_decode(const lj92_info *t, const uint8_t *ecs, int32_t *out, int *padlen, int *padbits, size_t *consumed);
int lj92_encode(const lj92_info *t, const int32_t *samples, uint8_t *out, size_t cap, size_t *len);
#endif
