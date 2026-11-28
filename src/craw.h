/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: codec for Sony "compressed RAW" sensor data (TIFF compression 32767, 8 bits per pixel on average). */
#ifndef MAIRAW_CRAW_H
#define MAIRAW_CRAW_H
#include <stdint.h>
/* src: W x H bytes (W multiple of 32). Returns the stream length, or < 0 (the caller keeps the data as is).
 * The stream is decoded and compared with src before it is returned. */
int64_t craw_encode(const uint8_t *src, int W, int H, uint8_t *out, int64_t cap, int nthreads);
/* 0 on success */
int craw_decode(const uint8_t *in, int64_t n, uint8_t *dst, int W, int H, int nthreads);
#endif
