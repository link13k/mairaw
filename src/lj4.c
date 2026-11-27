/* SPDX-License-Identifier: Apache-2.0 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, fseeko, pthreads */
#endif
/* MaiRaw: tuiles LJ92 (ARW compresses sans perte) decodees / re-encodees en parallele.
 * Decodage : chaque tuile est analysee, decodee, puis re-encodee et comparee octet par octet (sinon refus). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "lj92min.h"
#include "lj92.h"
#ifdef _WIN32
#include <windows.h>
#define EXPORT
#else
#include <pthread.h>
#include "plat.h"
#define EXPORT
#endif

typedef struct {
    uint8_t *file;                 /* decodage : fichier source ; encodage : fichier en reconstruction */
    int ntiles, nx, TW, TH;
    const int64_t *offs, *cnts;
    int32_t *info;                 /* par tuile : hl, el, nf, th, tw, err */
    uint16_t *canvas;
    int64_t cstride;
    int enc;
    volatile long next;
} ljjob;

static void place(ljjob *J, int i, int32_t *s, int nf, int th, int tw, int put) {
    int ox = (i % J->nx) * J->TW, oy = (i / J->nx) * J->TH;
    int quad = (nf == 4 && th * 2 == J->TH && tw * 2 == J->TW);
    for (int y = 0; y < J->TH; y++) {
        uint16_t *row = J->canvas + (int64_t)(oy + y) * J->cstride + ox;
        for (int x = 0; x < J->TW; x++) {
            size_t k = quad ? ((size_t)((y >> 1) * tw + (x >> 1)) * 2 + (y & 1)) * 2 + (x & 1) : (size_t)y * J->TW + x;
            if (put) row[x] = (uint16_t)s[k]; else s[k] = row[x];
        }
    }
}

static int do_tile(ljjob *J, int i) {
    int32_t *inf = J->info + 6 * i;
    lj92_info *t = malloc(sizeof *t);
    if (!t) return -2;
    int r;
    if (!J->enc) {
        const uint8_t *tile = J->file + J->offs[i];
        size_t n = (size_t)J->cnts[i];
        r = lj92_parse(tile, n, t);
        if (r) { free(t); return r; }
        int nf = t->nf, th = t->height, tw = t->width;
        int quad = (nf == 4 && th * 2 == J->TH && tw * 2 == J->TW), flat = (th == J->TH && tw * nf == J->TW);
        if (!quad && !flat) { free(t); return -5; }
        int32_t *s = malloc(sizeof(int32_t) * (size_t)th * tw * nf);
        int padlen, padbits; size_t used;
        r = lj92_decode(t, tile + t->ecs_off, s, &padlen, &padbits, &used);
        if (!r && (used != t->ecs_len || padbits != (1 << padlen) - 1)) r = -5;
        if (!r) {
            size_t cap = t->ecs_len + 16, len;
            uint8_t *re = malloc(cap);
            if (lj92_encode(t, s, re, cap, &len) || len != t->ecs_len || memcmp(re, tile + t->ecs_off, len)) r = -5;
            free(re);
        }
        if (!r) {
            for (size_t k = 0; k < (size_t)th * tw * nf; k++) if (s[k] < 0 || s[k] > 65535) r = -5;
            if (!r) place(J, i, s, nf, th, tw, 1);
        }
        inf[0] = (int32_t)t->ecs_off; inf[1] = (int32_t)t->ecs_len; inf[2] = nf; inf[3] = th; inf[4] = tw;
        free(s);
    } else {
        uint8_t *tile = J->file + J->offs[i];
        int hl = inf[0], el = inf[1];
        /* l'en-tete est deja en place ; lj92_parse a besoin d'un marqueur de fin : copie + EOI */
        uint8_t *h = malloc((size_t)hl + 2);
        memcpy(h, tile, (size_t)hl); h[hl] = 0xFF; h[hl + 1] = 0xD9;
        r = lj92_parse(h, (size_t)hl + 2, t);
        free(h);
        if (!r) {
            int nf = t->nf, th = t->height, tw = t->width;
            int32_t *s = malloc(sizeof(int32_t) * (size_t)th * tw * nf);
            place(J, i, s, nf, th, tw, 0);
            size_t len;
            uint8_t *o = malloc((size_t)el + 64);
            r = lj92_encode(t, s, o, (size_t)el + 64, &len);
            if (!r && len != (size_t)el) r = -4;
            if (!r) memcpy(tile + hl, o, (size_t)el);
            free(o); free(s);
        }
    }
    free(t);
    return r;
}

#ifdef _WIN32
static DWORD WINAPI ljthr(LPVOID a) {
    ljjob *J = a;
    for (;;) { long i = InterlockedIncrement(&J->next) - 1; if (i >= J->ntiles) break; J->info[6 * i + 5] = do_tile(J, (int)i); }
    return 0;
}
#else
static void *ljthr(void *a) {
    ljjob *J = a;
    for (;;) { long i = __sync_fetch_and_add(&J->next, 1); if (i >= J->ntiles) break; J->info[6 * i + 5] = do_tile(J, (int)i); }
    return NULL;
}
#endif
static int ljrun(ljjob *J, int nt) {
    if (nt < 1) nt = 1;
    if (nt > 64) nt = 64;
    J->next = 0;
#ifdef _WIN32
    HANDLE h[64];
    for (int i = 0; i < nt; i++) h[i] = CreateThread(NULL, 0, ljthr, J, 0, NULL);
    WaitForMultipleObjects(nt, h, TRUE, INFINITE);
    for (int i = 0; i < nt; i++) CloseHandle(h[i]);
#else
    pthread_t h[64];
    for (int i = 0; i < nt; i++) pthread_create(&h[i], a2_attr(), ljthr, J);
    for (int i = 0; i < nt; i++) pthread_join(h[i], NULL);
#endif
    for (int i = 0; i < J->ntiles; i++) if (J->info[6 * i + 5]) return J->info[6 * i + 5];
    return 0;
}

/* info : 6 int32 par tuile (sortie au decodage : hl, el, nf, th, tw, err ; entree a l'encodage : hl, el) */
EXPORT int v4_lj92_decode_all(const uint8_t *file, int ntiles, const int64_t *offs, const int64_t *cnts, int nx, int TW, int TH,
                              uint16_t *canvas, int64_t cstride, int32_t *info, int nthreads) {
    ljjob J = {(uint8_t *)file, ntiles, nx, TW, TH, offs, cnts, info, canvas, cstride, 0, 0};
    return ljrun(&J, nthreads);
}
EXPORT int v4_lj92_encode_all(uint8_t *file, int ntiles, const int64_t *offs, int nx, int TW, int TH,
                              const uint16_t *canvas, int64_t cstride, int32_t *info, int nthreads) {
    ljjob J = {file, ntiles, nx, TW, TH, offs, NULL, info, (uint16_t *)canvas, cstride, 1, 0};
    return ljrun(&J, nthreads);
}
