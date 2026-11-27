/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: definitions minimales pour lj92.c (copie du decodeur LJ92 de DAC, sans le reste de DAC) */
#ifndef A2_LJ92MIN_H
#define A2_LJ92MIN_H
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#define DAC_OK 0
#define DAC_E_MEM -2
#define DAC_E_CORRUPT -4
#define DAC_E_UNSUPPORTED -5
static inline int64_t asr(int64_t x, int n) { return x >= 0 ? (x >> n) : ~((~x) >> n); }
static inline int64_t iabs(int64_t a) { return a < 0 ? -a : a; }
#endif
