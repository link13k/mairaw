/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: SHA-256 */
#ifndef A2_SHA_H
#define A2_SHA_H
#include <stdint.h>
#include <stddef.h>
void sha256(const uint8_t *data, size_t n, uint8_t out[32]);
#endif
