/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: LECTEUR TIFF/ARW (Sony). Inventaire des IFD (chaine, SubIFD 330, Exif 0x8769, Interop 0xA005),
 * capteur brut 16 bits par bandes (compression 1) ou tuiles JPEG sans perte (compression 7, LJ92),
 * apercus JPEG (balises 513/514). Toute incoherence -> refus (le conteneur passe alors en mode generique). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "lecteur.h"

typedef struct { uint16_t tag, type; uint32_t cnt; uint64_t voff; } tentry;
typedef struct { tentry *e; int n; } tifd;
typedef struct {
    const uint8_t *d;
    size_t n;
    int big;
    tifd *ifds;
    int nifd, cap;
    uint64_t seen[256];
    int nseen;
} tscan;

static uint32_t rd16(const tscan *S, uint64_t o) { return S->big ? (S->d[o] << 8) | S->d[o + 1] : S->d[o] | (S->d[o + 1] << 8); }
static uint32_t rd32(const tscan *S, uint64_t o) {
    const uint8_t *p = S->d + o;
    return S->big ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]
                  : p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int tsize(int type) {
    switch (type) {
    case 3: case 8: return 2;
    case 4: case 9: case 11: case 13: return 4;
    case 5: case 10: case 12: return 8;
    default: return 1;
    }
}

static const tentry *find(const tifd *f, int tag) {
    for (int i = 0; i < f->n; i++) if (f->e[i].tag == tag) return &f->e[i];
    return NULL;
}
/* i-eme valeur entiere (types 3, 4, 13) ; -1 si absente ou hors fichier */
static int64_t val(const tscan *S, const tentry *e, uint32_t i) {
    if (!e || i >= e->cnt) return -1;
    int sz = e->type == 3 ? 2 : (e->type == 4 || e->type == 13) ? 4 : 0;
    if (!sz) return -1;
    uint64_t o = e->voff + (uint64_t)i * sz;
    if (o + sz > S->n) return -1;
    return sz == 2 ? rd16(S, o) : rd32(S, o);
}
static int64_t g1(const tscan *S, const tifd *f, int tag) { return val(S, find(f, tag), 0); }

static void scan_ifd(tscan *S, uint64_t off, int depth) {
    while (off && off + 2 <= S->n && depth < 8) {
        for (int i = 0; i < S->nseen; i++) if (S->seen[i] == off) return;
        if (S->nseen >= 256) return;
        S->seen[S->nseen++] = off;
        int n = (int)rd16(S, off);
        if (off + 2 + 12 * (uint64_t)n + 4 > S->n) return;
        if (S->nifd == S->cap) {
            int nc = S->cap ? 2 * S->cap : 16;
            tifd *t = realloc(S->ifds, sizeof(tifd) * nc);
            if (!t) return;
            S->ifds = t; S->cap = nc;
        }
        tifd *f = &S->ifds[S->nifd++];
        f->n = n;
        f->e = malloc(sizeof(tentry) * (n ? n : 1));
        if (!f->e) { f->n = 0; return; }
        for (int i = 0; i < n; i++) {
            uint64_t e = off + 2 + 12 * (uint64_t)i;
            tentry *t = &f->e[i];
            t->tag = (uint16_t)rd16(S, e); t->type = (uint16_t)rd16(S, e + 2); t->cnt = rd32(S, e + 4);
            uint64_t sz = (uint64_t)tsize(t->type) * t->cnt;
            t->voff = sz <= 4 ? e + 8 : rd32(S, e + 8);
        }
        int me = S->nifd - 1;
        static const int sub[3] = {330, 0x8769, 0xA005};
        for (int k = 0; k < 3; k++) {
            const tentry *t = find(&S->ifds[me], sub[k]);
            if (t && (t->type == 4 || t->type == 13))
                for (uint32_t j = 0; j < t->cnt && j < 64; j++) {
                    int64_t o = val(S, t, j);
                    if (o > 0) scan_ifd(S, (uint64_t)o, depth + 1);
                }
        }
        off = rd32(S, off + 2 + 12 * (uint64_t)n);
    }
}

int layout_add(a2_layout *L, uint64_t off, uint64_t len, int kind, uint64_t aux) {
    if (L->ntrous == L->captrous) {
        int nc = L->captrous ? 2 * L->captrous : 64;
        a2_trou *t = realloc(L->trous, sizeof(a2_trou) * nc);
        if (!t) return -2;
        L->trous = t; L->captrous = nc;
    }
    L->trous[L->ntrous++] = (a2_trou){off, len, kind, aux};
    return 0;
}
void layout_free(a2_layout *L) {
    if (L->canvas_owned) free(L->canvas);
    free(L->trous); free(L->jpg);
    memset(L, 0, sizeof *L);
}

static int64_t *vals(const tscan *S, const tentry *e) {
    if (!e || e->cnt == 0 || e->cnt > (1u << 20)) return NULL;
    int64_t *v = malloc(sizeof(int64_t) * e->cnt);
    if (!v) return NULL;
    for (uint32_t i = 0; i < e->cnt; i++) { v[i] = val(S, e, i); if (v[i] < 0) { free(v); return NULL; } }
    return v;
}

static int sensor_brut(const tscan *S, const tifd *f, a2_layout *L) {
    int64_t w = g1(S, f, 256), h = g1(S, f, 257), bits = g1(S, f, 258);
    const tentry *eo = find(f, 273), *ec = find(f, 279);
    if (w <= 0 || h <= 0 || (w & 1) || (h & 1) || bits < 9 || bits > 16 || !eo || !ec || eo->cnt != ec->cnt) return -1;
    if (w > 65536 || h > 65536) return -1;
    int64_t *o = vals(S, eo), *c = vals(S, ec);
    int r = (!o || !c) ? -1 : 0;
    uint64_t tot = 0;
    for (uint32_t i = 0; !r && i < eo->cnt; i++) {
        if ((uint64_t)o[i] + (uint64_t)c[i] > S->n) r = -1;
        if (i && (uint64_t)o[i] < (uint64_t)o[i - 1] + (uint64_t)c[i - 1]) r = -1;   /* bandes croissantes, disjointes */
        tot += (uint64_t)c[i];
    }
    if (!r && tot != (uint64_t)w * h * 2) r = -1;
    const uint16_t one = 1;
    int host_big = *(const uint8_t *)&one == 0;
    int contigu = 1;
    for (uint32_t i = 1; !r && i < eo->cnt; i++) if ((uint64_t)o[i] != (uint64_t)o[i - 1] + (uint64_t)c[i - 1]) contigu = 0;
    if (!r && contigu && S->big == host_big && ((uintptr_t)(S->d + o[0]) & 1) == 0) {
        /* capteur d'un seul tenant, deja dans le bon boutisme : lu sur place, sans copie */
        L->canvas = (uint16_t *)(uintptr_t)(S->d + o[0]);
        L->canvas_owned = 0;
        for (uint32_t i = 0; i < eo->cnt && !r; i++)
            if (c[i] && layout_add(L, (uint64_t)o[i], (uint64_t)c[i], TROU_CAPTEUR, 0)) r = -2;
        L->capteur = CAPT_BRUT16;
        L->big = S->big;
        L->plan = (a2_plane){(int)w, (int)h, (int)bits, 0, (1 << bits) - 1};
    } else if (!r) {
        size_t np = (size_t)w * h;
        L->canvas = malloc(np * 2);
        if (!L->canvas) r = -2;
        else {
            L->canvas_owned = 1;
            uint8_t *cv = (uint8_t *)L->canvas;
            size_t p = 0;
            for (uint32_t i = 0; i < eo->cnt; i++) {
                memcpy(cv + p, S->d + o[i], (size_t)c[i]);
                p += (size_t)c[i];
                if (c[i] && layout_add(L, (uint64_t)o[i], (uint64_t)c[i], TROU_CAPTEUR, 0)) r = -2;
            }
            /* boutisme -> valeurs natives (toutes les cibles visees sont petit-boutistes ; test portable) */
            if (S->big != host_big)
                for (size_t k = 0; k < np; k++) L->canvas[k] = (uint16_t)((L->canvas[k] >> 8) | (L->canvas[k] << 8));
            L->capteur = CAPT_BRUT16;
            L->big = S->big;
            L->plan = (a2_plane){(int)w, (int)h, (int)bits, 0, (1 << bits) - 1};
        }
    }
    free(o); free(c);
    return r;
}

static int sensor_lj92(const tscan *S, const tifd *f, a2_layout *L, int nthreads) {
    int64_t w = g1(S, f, 256), h = g1(S, f, 257), TW = g1(S, f, 322), TH = g1(S, f, 323), bits = g1(S, f, 258);
    const tentry *eo = find(f, 324), *ec = find(f, 325);
    if (w <= 0 || h <= 0 || TW <= 0 || TH <= 0 || (TW & 1) || (TH & 1) || !eo || !ec || eo->cnt != ec->cnt) return -1;
    if (w > 65536 || h > 65536 || TW > 65536 || TH > 65536) return -1;
    int64_t nx = (w + TW - 1) / TW, ny = (h + TH - 1) / TH, nt = eo->cnt;
    if (nx * ny != nt) return -1;
    int64_t *o = vals(S, eo), *c = vals(S, ec);
    int r = (!o || !c) ? -1 : 0;
    for (int64_t i = 0; !r && i < nt; i++) if ((uint64_t)o[i] + (uint64_t)c[i] > S->n || c[i] < 4) r = -1;
    int64_t W = nx * TW, H = ny * TH;
    int32_t *info = NULL;
    if (!r) {
        L->canvas = malloc((size_t)W * H * 2);
        info = calloc((size_t)nt, 6 * sizeof(int32_t));
        if (!L->canvas || !info) r = -2;
        else L->canvas_owned = 1;
    }
    if (!r) r = v4_lj92_decode_all(S->d, (int)nt, o, c, (int)nx, (int)TW, (int)TH, L->canvas, W, info, nthreads) ? -1 : 0;
    for (int64_t i = 1; !r && i < nt; i++)
        if (memcmp(info + 6 * i + 2, info + 2, 3 * sizeof(int32_t))) r = -1;
    for (int64_t i = 0; !r && i < nt; i++)
        if (layout_add(L, (uint64_t)o[i] + (uint64_t)info[6 * i], (uint64_t)info[6 * i + 1], TROU_LJ92, (uint64_t)info[6 * i])) r = -2;
    if (!r) {
        L->capteur = CAPT_LJ92;
        L->nx = (int)nx; L->TW = (int)TW; L->TH = (int)TH;
        int b = bits >= 1 && bits <= 16 ? (int)bits : 16;
        L->plan = (a2_plane){(int)W, (int)H, b, 0, (1 << b) - 1};
    }
    free(o); free(c); free(info);
    return r;
}

/* Sony "RAW compresse" (compression 32767) : W x H octets en bandes ; le canevas garde les octets tels quels */
static int sensor_craw(const tscan *S, const tifd *f, a2_layout *L) {
    int64_t w = g1(S, f, 256), h = g1(S, f, 257);
    const tentry *eo = find(f, 273), *ec = find(f, 279);
    if (w <= 0 || h < 64 || (w % 32) || w > 65536 || h > 65536 || !eo || !ec || eo->cnt != ec->cnt) return -1;
    int64_t *o = vals(S, eo), *c = vals(S, ec);
    int r = (!o || !c) ? -1 : 0;
    uint64_t tot = 0;
    for (uint32_t i = 0; !r && i < eo->cnt; i++) {
        if ((uint64_t)o[i] + (uint64_t)c[i] > S->n) r = -1;
        if (i && (uint64_t)o[i] < (uint64_t)o[i - 1] + (uint64_t)c[i - 1]) r = -1;
        tot += (uint64_t)c[i];
    }
    if (!r && tot != (uint64_t)w * h) r = -1;
    if (!r) {
        L->canvas = malloc((size_t)w * h + 16);
        if (!L->canvas) r = -2;
        else {
            L->canvas_owned = 1;
            uint8_t *cv = (uint8_t *)L->canvas;
            size_t p = 0;
            for (uint32_t i = 0; i < eo->cnt && !r; i++) {
                memcpy(cv + p, S->d + o[i], (size_t)c[i]);
                p += (size_t)c[i];
                if (c[i] && layout_add(L, (uint64_t)o[i], (uint64_t)c[i], TROU_CAPTEUR, 0)) r = -2;
            }
            L->capteur = CAPT_CRAW;
            L->plan = (a2_plane){(int)w, (int)h, 8, 0, 255};
        }
    }
    free(o); free(c);
    return r;
}

int tiff_analyse(const uint8_t *d, size_t n, a2_layout *L, int nthreads) {
    memset(L, 0, sizeof *L);
    L->lecteur = LECTEUR_TIFF;
    if (n < 16) return -1;
    tscan *S = calloc(1, sizeof *S);
    if (!S) return -2;
    S->d = d; S->n = n;
    if (d[0] == 'I' && d[1] == 'I') S->big = 0;
    else if (d[0] == 'M' && d[1] == 'M') S->big = 1;
    else { free(S); return -1; }
    if (rd16(S, 2) != 42) { free(S); return -1; }
    scan_ifd(S, rd32(S, 4), 0);
    int r = -1;
    for (int i = 0; i < S->nifd; i++) {
        const tifd *f = &S->ifds[i];
        int64_t jo = g1(S, f, 513), jn = g1(S, f, 514);
        if (jo > 0 && jn > 0 && (uint64_t)jo + (uint64_t)jn <= n) {
            uint64_t *t = realloc(L->jpg, sizeof(uint64_t) * 2 * (L->njpg + 1));
            if (t) { L->jpg = t; t[2 * L->njpg] = (uint64_t)jo; t[2 * L->njpg + 1] = (uint64_t)jn; L->njpg++; }
        }
        if (L->capteur == CAPT_AUCUN && g1(S, f, 254) == 0 && g1(S, f, 256) > 0 && g1(S, f, 257) > 0) {
            int64_t spp = g1(S, f, 277), comp = g1(S, f, 259);
            if (spp > 1) continue;
            int rr = -1;
            if (comp == 1 && find(f, 273) && find(f, 279)) rr = sensor_brut(S, f, L);
            else if (comp == 7 && find(f, 324) && find(f, 325)) rr = sensor_lj92(S, f, L, nthreads);
            else if (comp == 32767 && find(f, 273) && find(f, 279)) rr = sensor_craw(S, f, L);
            if (rr == 0) r = 0;
            else {
                /* capteur illisible : on annule ce qui a ete ajoute */
                if (L->canvas_owned) free(L->canvas);
                L->canvas = NULL; L->canvas_owned = 0; L->ntrous = 0; L->capteur = CAPT_AUCUN;
                if (rr == -2) { r = -2; break; }
            }
        }
    }
    /* TIFF valide sans capteur exploitable (compression inconnue, fichier tronque...) : le lecteur garde les
     * apercus, le capteur reste dans le squelette */
    if (r == -1 && S->nifd > 0) r = 0;
    for (int i = 0; i < S->nifd; i++) free(S->ifds[i].e);
    free(S->ifds);
    free(S);
    return r;
}

int tiff_restaure(uint8_t *out, size_t n, const a2_layout *L, int nthreads) {
    if (L->capteur == CAPT_CRAW) {
        size_t np = (size_t)L->plan.W * L->plan.H, p = 0;
        const uint8_t *cv = (const uint8_t *)L->canvas;
        for (int i = 0; i < L->ntrous; i++) {
            const a2_trou *t = &L->trous[i];
            if (t->kind != TROU_CAPTEUR) continue;
            if (t->off + t->len > n || p + t->len > np) return -4;
            memcpy(out + t->off, cv + p, (size_t)t->len);
            p += (size_t)t->len;
        }
        return p == np ? 0 : -4;
    }
    if (L->capteur == CAPT_BRUT16) {
        size_t np = (size_t)L->plan.W * L->plan.H, p = 0;
        const uint16_t one = 1;
        int host_big = *(const uint8_t *)&one == 0, sw = L->big != host_big;
        const uint8_t *cv = (const uint8_t *)L->canvas;
        for (int i = 0; i < L->ntrous; i++) {
            const a2_trou *t = &L->trous[i];
            if (t->kind != TROU_CAPTEUR) continue;
            if (t->off + t->len > n || p + t->len > np * 2) return -4;
            if (!sw) memcpy(out + t->off, cv + p, (size_t)t->len);
            else for (uint64_t k = 0; k < t->len; k++) out[t->off + k] = cv[(p + k) ^ 1];
            p += (size_t)t->len;
        }
        return p == np * 2 ? 0 : -4;
    }
    if (L->capteur == CAPT_LJ92) {
        int nt = 0;
        for (int i = 0; i < L->ntrous; i++) nt += L->trous[i].kind == TROU_LJ92;
        int64_t *offs = malloc(sizeof(int64_t) * (nt ? nt : 1));
        int32_t *info = calloc((size_t)(nt ? nt : 1), 6 * sizeof(int32_t));
        if (!offs || !info) { free(offs); free(info); return -2; }
        int k = 0;
        for (int i = 0; i < L->ntrous; i++) {
            const a2_trou *t = &L->trous[i];
            if (t->kind != TROU_LJ92) continue;
            if (t->off + t->len > n || t->aux > t->off) { free(offs); free(info); return -4; }
            offs[k] = (int64_t)(t->off - t->aux);
            info[6 * k] = (int32_t)t->aux; info[6 * k + 1] = (int32_t)t->len;
            k++;
        }
        if (nt != L->nx * ((L->plan.H + L->TH - 1) / L->TH)) { free(offs); free(info); return -4; }
        int r = v4_lj92_encode_all(out, nt, offs, L->nx, L->TW, L->TH, L->canvas, L->plan.W, info, nthreads);
        free(offs); free(info);
        return r ? -4 : 0;
    }
    return 0;
}

int jpeg_analyse(const uint8_t *d, size_t n, a2_layout *L) {
    memset(L, 0, sizeof *L);
    L->lecteur = LECTEUR_JPEG;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8 || d[2] != 0xFF) return -1;
    L->jpg = malloc(2 * sizeof(uint64_t));
    if (!L->jpg) return -2;
    L->jpg[0] = 0; L->jpg[1] = n; L->njpg = 1;
    return 0;
}
