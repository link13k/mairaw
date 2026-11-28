/* SPDX-License-Identifier: Apache-2.0 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, fseeko, pthreads */
#endif
/* MaiRaw: archiveur sans perte de fichiers RAW, un seul executable C, sans dependance externe.
 *
 *   a2 pack       entree sortie        a2 unpack     entree sortie
 *   a2 pack-dir   dossier_in dossier_out     (chaque fichier -> nom.a2c)
 *   a2 unpack-dir dossier_in dossier_out     (chaque nom.a2c -> nom)
 *
 * Archive "MAIR" : mode 2 = lecteur RAW (squelette + capteur par le coeur + apercus JPEG), mode 1 = generique
 * (CM sur le fichier entier), mode 0 = stocke. Le pack restitue l'archive en memoire et la compare a l'original ;
 * en cas d'echec il passe au mode suivant : une archive produite est toujours restituable (SHA-256 verifie).
 * Variables : A2_THREADS (24), A2_BANDES (16), A2_VERIF (1), A2_TRACE (0), A2_FORCE_MODE (essais).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "plat.h"
#include "sha256.h"
#include "cm.h"
#include "jpg.h"
#include "gpu.h"
#include "coeur.h"
#include "lecteur.h"
#include "craw.h"
#ifdef _WIN32
#include <shellapi.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

static int g_threads = 24, g_bandes = 16, g_verif = 1, g_trace = 0, g_force = -1, g_faute = 0;  /* g_faute : essais de robustesse */
#ifndef A2_GPU_DEFAUT
#define A2_GPU_DEFAUT 1
#endif
static double g_t0;
static int g_guide = 1, g_dx = 0, g_dy = 0;     /* A2_GUIDE (1), A2_GDX / A2_GDY : essais d'alignement */
#ifndef JSB_DIV
#define JSB_DIV 12
#endif
extern int v4_trace;
extern double v4_t0;
#define TRACE(...) do { if (g_trace) { fprintf(stderr, __VA_ARGS__); fflush(stderr); } } while (0)

/* ------------------------------------------------------------------ octets */
typedef struct { uint8_t *p; size_t n, cap; int err; } vbuf;
static void vb_need(vbuf *b, size_t k) {
    if (b->n + k <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->n + k) nc *= 2;
    uint8_t *q = realloc(b->p, nc);
    if (!q) { b->err = 1; return; }
    b->p = q; b->cap = nc;
}
static void vb_put(vbuf *b, const void *s, size_t k) { vb_need(b, k); if (!b->err) { memcpy(b->p + b->n, s, k); b->n += k; } }
static void vb_u8(vbuf *b, int v) { uint8_t c = (uint8_t)v; vb_put(b, &c, 1); }
static void vb_var(vbuf *b, uint64_t v) { while (v >= 128) { vb_u8(b, (int)(v & 127) | 128); v >>= 7; } vb_u8(b, (int)v); }
static void vb_svar(vbuf *b, int64_t v) { vb_var(b, v < 0 ? ((uint64_t)(-(v + 1)) << 1) | 1 : (uint64_t)v << 1); }
static void vb_u64(vbuf *b, uint64_t v) { for (int i = 0; i < 8; i++) vb_u8(b, (int)(v >> (8 * i)) & 255); }

typedef struct { const uint8_t *p, *end; int err; } rbuf;
static uint64_t rb_var(rbuf *r) {
    uint64_t v = 0;
    for (int s = 0; s < 64; s += 7) {
        if (r->p >= r->end) { r->err = 1; return 0; }
        int c = *r->p++;
        v |= (uint64_t)(c & 127) << s;
        if (!(c & 128)) return v;
    }
    r->err = 1;
    return 0;
}
static int64_t rb_svar(rbuf *r) { uint64_t u = rb_var(r); return (u & 1) ? -(int64_t)(u >> 1) - 1 : (int64_t)(u >> 1); }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint32_t get32(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* ------------------------------------------------------------------ conteneur
 * "MAIR", u8 version (1), u8 mode, u8 lecteur, u8 0, SHA-256 (32), u64 taille, u32 nb parties, nb x u64, parties.
 * mode 0 : partie 0 = fichier ; mode 1 : partie 0 = CM(fichier) ;
 * mode 2 : partie 0 = CM(u32 taille meta | meta | squelette), partie 1 = flux du coeur, parties 2.. = JPEG. */
static void archive_begin(vbuf *o, int mode, int lecteur, const uint8_t sha[32], uint64_t n, int np, const size_t *lens) {
    vb_put(o, "MAIR", 4);
    vb_u8(o, 1); vb_u8(o, mode); vb_u8(o, lecteur); vb_u8(o, 0);
    vb_put(o, sha, 32);
    vb_u64(o, n);
    uint8_t b[4] = {(uint8_t)np, (uint8_t)(np >> 8), (uint8_t)(np >> 16), (uint8_t)(np >> 24)};
    vb_put(o, b, 4);
    for (int i = 0; i < np; i++) vb_u64(o, lens[i]);
}

static int unpack_bytes(const uint8_t *a, size_t an, uint8_t **outp, size_t *outn);
static int verif_lecteur(const vbuf *o, const uint8_t *d, size_t n, const uint16_t *canvas, const vbuf *sk);

/* ------------------------------------------------------------------ pack : mode 2 (lecteur) */
typedef struct {
    const a2_layout *L;
    uint8_t *out;
    int64_t len;
    const v4_guide *guide;
} senc_job;
static void senc_run(void *arg) {
    senc_job *J = arg;
    const a2_layout *L = J->L;
    int64_t cap = (int64_t)L->plan.W * L->plan.H * 3 + (1 << 20);
    J->out = malloc((size_t)cap);
    if (!J->out) { J->len = -2; return; }
    int32_t ordre[4] = {-1, -1, -1, -1};
    v4_verif = g_verif;
    v4_trace = g_trace; v4_t0 = g_t0;
    TRACE("capteur : debut %.3f\n", a2_now() - g_t0);
    if (L->capteur == CAPT_CRAW) J->len = craw_encode((const uint8_t *)L->canvas, L->plan.W, L->plan.H, J->out, cap, g_threads);
    else J->len = v4_encode(L->canvas, L->plan.W, L->plan.H, L->plan.W, ordre, g_bandes, g_threads, J->out, cap, J->guide);
    if (g_faute == 1) J->len = -7;           /* essai : auto-verification du coeur en echec */
    TRACE("capteur : fin %.3f\n", a2_now() - g_t0);
}


static int cmp_trou(const void *x, const void *y) {
    const a2_trou *a = *(a2_trou *const *)x, *b = *(a2_trou *const *)y;
    return a->off < b->off ? -1 : a->off > b->off;
}

typedef struct { const uint8_t *d; size_t n; uint8_t h[32]; } sha_job;
static void sha_run(void *arg) { sha_job *J = arg; sha256(J->d, J->n, J->h); }
typedef struct { sha_job *job; a2_thread th; int running; } sha_wait;
static void sha_attendre(sha_wait *w) { if (w->running) { a2_join(w->th); w->running = 0; } }

/* meta + squelette + CM (et sa verification) : dans un fil a part, des que les trous sont connus */
typedef struct {
    a2_layout *L;
    const uint8_t *d;
    size_t n;
    int r;
    a2_trou **st;
    vbuf m, sk;
    uint8_t *skz;
    size_t skl;
    double t0, t1;
} skel_job;
static void skel_free(skel_job *S) { free(S->st); free(S->m.p); free(S->sk.p); free(S->skz); }
static void skel_run(void *arg) {
    skel_job *S = arg;
    a2_layout *Lp = S->L;
    const uint8_t *d = S->d;
    size_t n = S->n;
    int r = 0;
    S->t0 = a2_now();
    /* trous tries, sans chevauchement */
    a2_trou **st = malloc(sizeof(a2_trou *) * (Lp->ntrous + 1));
    for (int i = 0; i < Lp->ntrous; i++) st[i] = &Lp->trous[i];
    qsort(st, (size_t)Lp->ntrous, sizeof *st, cmp_trou);
    for (int i = 0; i + 1 < Lp->ntrous && !r; i++) if (st[i]->off + st[i]->len > st[i + 1]->off) r = -1;
    if (Lp->ntrous && st[Lp->ntrous - 1]->off + st[Lp->ntrous - 1]->len > n) r = -1;
    vbuf m = {0};
    if (!r) {
        vb_u8(&m, Lp->g_on ? 2 : 1);
        vb_u8(&m, Lp->lecteur);
        vb_u8(&m, Lp->capteur);
        vb_var(&m, (uint64_t)Lp->plan.W); vb_var(&m, (uint64_t)Lp->plan.H); vb_var(&m, (uint64_t)Lp->plan.bits);
        vb_var(&m, (uint64_t)Lp->plan.black); vb_var(&m, (uint64_t)Lp->plan.white);
        vb_u8(&m, Lp->big);
        vb_var(&m, (uint64_t)Lp->nx); vb_var(&m, (uint64_t)Lp->TW); vb_var(&m, (uint64_t)Lp->TH);
        vb_var(&m, (uint64_t)Lp->ntrous);
        uint64_t prev = 0;
        for (int i = 0; i < Lp->ntrous; i++) {
            const a2_trou *t = &Lp->trous[i];
            vb_svar(&m, (int64_t)(t->off - prev));
            vb_var(&m, t->len); vb_u8(&m, t->kind); vb_var(&m, t->aux);
            prev = t->off + t->len;
        }
        if (Lp->g_on) { vb_var(&m, Lp->g_jo); vb_var(&m, Lp->g_jn); vb_svar(&m, Lp->g_offx); vb_svar(&m, Lp->g_offy); }
    }
    vbuf sk = {0};
    if (!r) {
        uint8_t ml[4] = {(uint8_t)m.n, (uint8_t)(m.n >> 8), (uint8_t)(m.n >> 16), (uint8_t)(m.n >> 24)};
        vb_put(&sk, ml, 4);
        vb_put(&sk, m.p, m.n);
        uint64_t last = 0;
        for (int i = 0; i < Lp->ntrous; i++) { vb_put(&sk, d + last, (size_t)(st[i]->off - last)); last = st[i]->off + st[i]->len; }
        vb_put(&sk, d + last, n - (size_t)last);
        if (m.err || sk.err) r = -2;
    }
    uint8_t *skz = NULL;
    size_t skl = 0;
    if (!r) r = cm_compress(sk.p, sk.n, &skz, &skl, g_threads);
    if (!r && g_verif) {          /* verification du squelette : redecompression comparee octet par octet */
        uint8_t *x = malloc(sk.n + 1);
        if (!x || cm_decompress(skz, skl, x, sk.n, g_threads) || memcmp(x, sk.p, sk.n)) { TRACE("squelette : verification en echec\n"); r = -1; }
        free(x);
    }
    S->r = r; S->st = st; S->m = m; S->sk = sk; S->skz = skz; S->skl = skl;
    S->t1 = a2_now();
}

/* v7 : alignement apercu -> capteur, cherche par l'encodeur (le decalage est transmis : le decodeur ne cherche rien).
 * Correlation normalisee des passe-haut (laplacien) de la racine de la somme 2x2 du capteur et de la somme 2x2 de
 * l'apercu, sur 9 fenetres de 128x128 ; decalages pairs de 0 a (W - w) / (H - h), puis affinage +-1. */
#define GAW 64
#define GAN 6
typedef struct {
    const uint16_t *cv; int W, H; const int16_t *Y; int ybase, w, h; int wy[GAN], wx[GAN];
    /* recherche grossiere (decalages pairs) : passe-haut precalcules (apercu par fenetre, capteur sur toute la zone) */
    int nox, noy, sw;
    double *hj[GAN], aa[GAN], *hs[GAN];
} galign;
static double ga_score(const galign *A, int ox, int oy) {
    double tot = 0;
    for (int k = 0; k < GAN; k++) {
        double S[GAW][GAW], J[GAW][GAW];
        int jy0 = A->wy[k], jx0 = A->wx[k];
        for (int i = 0; i < GAW; i++)
            for (int j = 0; j < GAW; j++) {
                int jy = jy0 + 2 * i, jx = jx0 + 2 * j;
                const int16_t *r0 = A->Y + (size_t)(jy - A->ybase) * A->w + jx, *r1 = r0 + A->w;
                J[i][j] = (double)(r0[0] + r0[1] + r1[0] + r1[1]);
                int sy = jy + oy, sx = jx + ox;
                const uint16_t *c0 = A->cv + (size_t)sy * A->W + sx, *c1 = c0 + A->W;
                S[i][j] = sqrt((double)c0[0] + c0[1] + c1[0] + c1[1]);
            }
        double ab = 0, aa = 0, bb = 0;
        for (int i = 1; i < GAW - 1; i++)
            for (int j = 1; j < GAW - 1; j++) {
                double a = 4 * J[i][j] - J[i - 1][j] - J[i + 1][j] - J[i][j - 1] - J[i][j + 1];
                double c = 4 * S[i][j] - S[i - 1][j] - S[i + 1][j] - S[i][j - 1] - S[i][j + 1];
                ab += a * c; aa += a * a; bb += c * c;
            }
        if (aa > 0 && bb > 0) tot += ab / sqrt(aa * bb);
    }
    return tot;
}
typedef struct { galign *A; int nox; double *sc; } gajob;
static void ga_work(void *arg, int i) {
    gajob *G = arg;
    const galign *A = G->A;
    int a = i % G->nox, c = i / G->nox;
    double tot = 0;
    for (int k = 0; k < GAN; k++) {
        double ab = 0, bb = 0;
        for (int y = 0; y < GAW - 2; y++) {
            const double *hj = A->hj[k] + (size_t)y * (GAW - 2), *hs = A->hs[k] + (size_t)(y + c) * A->sw + a;
            for (int x = 0; x < GAW - 2; x++) { ab += hj[x] * hs[x]; bb += hs[x] * hs[x]; }
        }
        if (A->aa[k] > 0 && bb > 0) tot += ab / sqrt(A->aa[k] * bb);
    }
    G->sc[i] = tot;
}
/* precalculs de la recherche grossiere ; 0 si succes */
static int ga_prep(galign *A) {
    int sh = GAW + A->noy, sw = GAW + A->nox;
    A->sw = sw - 2;
    double *S = malloc(sizeof(double) * sh * sw), *J = malloc(sizeof(double) * GAW * GAW);
    if (!S || !J) { free(S); free(J); return -1; }
    for (int k = 0; k < GAN; k++) {
        A->hj[k] = malloc(sizeof(double) * (GAW - 2) * (GAW - 2));
        A->hs[k] = malloc(sizeof(double) * (sh - 2) * (sw - 2));
        if (!A->hj[k] || !A->hs[k]) { free(S); free(J); return -1; }
        int jy0 = A->wy[k], jx0 = A->wx[k];
        for (int i = 0; i < GAW; i++)
            for (int j = 0; j < GAW; j++) {
                const int16_t *r0 = A->Y + (size_t)(jy0 + 2 * i - A->ybase) * A->w + jx0 + 2 * j, *r1 = r0 + A->w;
                J[i * GAW + j] = (double)(r0[0] + r0[1] + r1[0] + r1[1]);
            }
        for (int i = 0; i < sh; i++)
            for (int j = 0; j < sw; j++) {
                const uint16_t *c0 = A->cv + (size_t)(jy0 + 2 * i) * A->W + jx0 + 2 * j, *c1 = c0 + A->W;
                S[i * sw + j] = sqrt((double)c0[0] + c0[1] + c1[0] + c1[1]);
            }
        double aa = 0;
        for (int i = 1; i < GAW - 1; i++)
            for (int j = 1; j < GAW - 1; j++) {
                double v = 4 * J[i * GAW + j] - J[(i - 1) * GAW + j] - J[(i + 1) * GAW + j] - J[i * GAW + j - 1] - J[i * GAW + j + 1];
                A->hj[k][(i - 1) * (GAW - 2) + j - 1] = v; aa += v * v;
            }
        A->aa[k] = aa;
        for (int i = 1; i < sh - 1; i++)
            for (int j = 1; j < sw - 1; j++)
                A->hs[k][(size_t)(i - 1) * (sw - 2) + j - 1] =
                    4 * S[i * sw + j] - S[(i - 1) * sw + j] - S[(i + 1) * sw + j] - S[i * sw + j - 1] - S[i * sw + j + 1];
    }
    free(S); free(J);
    return 0;
}
/* Y : lignes [ybase, ybase + 4 GAW + 2) de l'apercu ; fenetres sur 2 rangees x 3 colonnes (en haut de l'image, pour
 * ne pas attendre le decodage Huffman complet) */
static int guide_align(const uint16_t *cv, int W, int H, const int16_t *Y, int ybase, int w, int h, int *offx, int *offy) {
    galign A = {cv, W, H, Y, ybase, w, h, {0}, {0}};
    for (int k = 0; k < GAN; k++) {
        A.wy[k] = ybase + (k / 3) * 2 * GAW;
        A.wx[k] = ((w * (1 + k % 3) / 4) - GAW) & ~1;
    }
    int nox = (W - w) / 2, noy = (H - h) / 2;      /* decalages pairs 0..W-w-1 (marge de 1 pour l'affinage) */
    if (nox < 1) nox = 1;
    if (noy < 1) noy = 1;
    int n = nox * noy;
    A.nox = nox; A.noy = noy;
    double *sc = malloc(sizeof(double) * n);
    int pr = sc ? ga_prep(&A) : -1;
    gajob G = {&A, nox, sc};
    if (!pr) a2_parallel(n, g_threads, ga_work, &G);
    for (int k = 0; k < GAN; k++) { free(A.hj[k]); free(A.hs[k]); }
    if (pr) { free(sc); return -2; }
    int bi = 0;
    for (int i = 1; i < n; i++) if (sc[i] > sc[bi]) bi = i;
    int bx = 2 * (bi % nox), by = 2 * (bi / nox);
    double bs = sc[bi];
    free(sc);
    int fx = bx, fy = by;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int x = bx + dx, y = by + dy;
            if ((!dx && !dy) || x < 0 || y < 0 || x + w + 1 > W || y + h + 1 > H) continue;
            double s = ga_score(&A, x, y);
            if (s > bs) { bs = s; fx = x; fy = y; }
        }
    *offx = fx; *offy = fy;
    TRACE("alignement apercu : (%d, %d), score %.2f / %d\n", fx, fy, bs, GAN);
    return bs > 0.1 * GAN ? 0 : -1;       /* correlation moyenne < 0,1 : apercu inutilisable */
}

static int guide_rows_cb(void *ctx, int c, int y0, int y1, int16_t *out) { return jpg_guide_rows((jguide *)ctx, c, y0, y1, out); }

/* sans_capteur : le capteur reste dans le squelette (repli si le coeur echoue) ; retour -10 : echec du capteur */
static int pack_lecteur(const uint8_t *d, size_t n, sha_wait *SW, vbuf *o, int sans_capteur) {
    const uint8_t *sha = SW->job->h;
    double t0 = a2_now();
    a2_layout L;
    int r = tiff_analyse(d, n, &L, g_threads);
    if (r) { layout_free(&L); r = jpeg_analyse(d, n, &L); }
    if (!r && sans_capteur && L.capteur) {
        if (L.canvas_owned) free(L.canvas);
        L.canvas = NULL; L.canvas_owned = 0; L.capteur = CAPT_AUCUN; L.ntrous = 0;
    }
    if (r) { TRACE("lecteur : refus (%d)\n", r); layout_free(&L); return -1; }
    TRACE("analyse %.3fs capteur %d (%dx%d) trous %d jpeg %d\n", a2_now() - t0, L.capteur, L.plan.W, L.plan.H, L.ntrous, L.njpg);
    senc_job SJ = {&L, NULL, 0, NULL};
    a2_thread th;
    int th_ok = 0;
    jguide *JG = NULL;
    v4_guide G;
    /* apercus JPEG : plus gros d'abord.  v6 : les trous JPEG sont poses d'apres les bornes des passes (lecture
     * rapide des en-tetes) AVANT de coder les JPEG, pour lancer tout de suite le squelette (CM + verification) dans
     * son propre fil ; si un JPEG est finalement refuse (rare), son trou est retire et le squelette refait. */
    int nj = L.njpg;
    uint8_t **jb = calloc((size_t)nj + 1, sizeof(uint8_t *));
    size_t *jl = calloc((size_t)nj + 1, sizeof(size_t));
    int *ord = malloc(sizeof(int) * (nj + 1));
    int *jt = malloc(sizeof(int) * (nj + 1));        /* indice du trou JPEG pose pour le candidat i, ou -1 */
    for (int i = 0; i < nj; i++) { ord[i] = i; jt[i] = -1; }
    for (int i = 0; i < nj; i++)
        for (int k = i + 1; k < nj; k++) if (L.jpg[2 * ord[k] + 1] > L.jpg[2 * ord[i] + 1]) { int t = ord[i]; ord[i] = ord[k]; ord[k] = t; }
    for (int ii = 0; ii < nj; ii++) {
        int i = ord[ii];
        uint64_t jo = L.jpg[2 * i], jn = L.jpg[2 * i + 1];
        if (jn < 512) continue;
        /* l'apercu ne doit chevaucher ni le capteur ni un autre apercu retenu */
        int ov = 0;
        for (int k = 0; k < L.ntrous && !ov; k++) {
            uint64_t a = L.trous[k].kind == TROU_JPEG ? L.trous[k].off - L.trous[k].aux : L.trous[k].off;
            uint64_t e = L.trous[k].off + L.trous[k].len;
            if (jo < e && a < jo + jn) ov = 1;
        }
        if (ov) continue;
        size_t so, sl;
        if (jpg_scan_bounds(d + jo, (size_t)jn, &so, &sl)) continue;
        jt[i] = L.ntrous;
        layout_add(&L, jo + so, sl, TROU_JPEG, so);
    }
    /* bandes JPEG d'autant plus longues que les bandes du capteur (qui tournent en parallele) sont longues :
     * le JPEG ne doit pas devenir le chemin critique ; moins de bandes = moins d'apprentissage (taille) */
    {
        extern int64_t jpg_stripe_blocks;
        int64_t px = L.capteur ? (int64_t)L.plan.W * L.plan.H : 0;
        int64_t sb = px / 24 / JSB_DIV;
        jpg_stripe_blocks = sb < 120000 ? 120000 : sb > 480000 ? 480000 : sb;
    }
    /* v7 : apercu de guidage = le plus grand JPEG pose, de meme orientation que le capteur et presque aussi grand ;
     * aligne par recentrage (decalage = (taille capteur - taille apercu) / 2) */
    if (L.capteur && L.capteur != CAPT_CRAW && g_guide) {
        int best = -1;
        int64_t ba = 0;
        int bw = 0, bh = 0;
        for (int i = 0; i < nj; i++) {
            if (jt[i] < 0) continue;
            int w, h, nc;
            if (jpg_dims(d + L.jpg[2 * i], (size_t)L.jpg[2 * i + 1], &w, &h, &nc)) continue;
            if (w > L.plan.W || h > L.plan.H || 10 * w < 8 * L.plan.W || 10 * h < 8 * L.plan.H) continue;
            if ((int64_t)w * h > ba) { ba = (int64_t)w * h; best = i; bw = w; bh = h; }
        }
        int gw, gh;
        if (best >= 0 && bh >= 16 * GAW && bw >= 4 * GAW && (JG = jpg_guide_open(d + L.jpg[2 * best], (size_t)L.jpg[2 * best + 1], &gw, &gh))) {
            int ox = (L.plan.W - bw) / 2, oy = (L.plan.H - bh) / 2;
            double tg = a2_now();
            int yb = (gh * 15 / 100) & ~1, ny = 4 * GAW + 2;
            int16_t *Yb = malloc((size_t)ny * gw * 2);
            int ok = Yb && jpg_guide_rows(JG, 0, yb, yb + ny, Yb) == 0;
            double ta = a2_now();
            if (ok && g_guide != 2) ok = guide_align(L.canvas, L.plan.W, L.plan.H, Yb, yb, gw, gh, &ox, &oy) == 0;
            free(Yb);
            TRACE("apercu de guidage %dx%d (fichier %llu + %llu) : lignes %.3f s, alignement %.3f s\n", gw, gh,
                  (unsigned long long)L.jpg[2 * best], (unsigned long long)L.jpg[2 * best + 1], ta - tg, a2_now() - ta);
            if (ok) {
                L.g_on = 1; L.g_jo = L.jpg[2 * best]; L.g_jn = L.jpg[2 * best + 1];
                L.g_offx = ox + g_dx; L.g_offy = oy + g_dy;
                G = (v4_guide){guide_rows_cb, JG, gw, gh, L.g_offx, L.g_offy, jpg_guide_nc(JG)};
                SJ.guide = &G;
            }
        }
    }
    skel_job SK;
    memset(&SK, 0, sizeof SK);
    SK.L = &L; SK.d = d; SK.n = n;
    a2_thread thk;
    int thk_ok = a2_start(&thk, skel_run, &SK);
    if (L.capteur) th_ok = a2_start(&th, senc_run, &SJ);
    int redo = 0;
    for (int ii = 0; ii < nj; ii++) {
        int i = ord[ii];
        if (jt[i] < 0) continue;
        uint64_t jo = L.jpg[2 * i], jn = L.jpg[2 * i + 1];
        size_t so, sl, bl;
        uint8_t *blob;
        double tj = a2_now();
        int ok = jpg_pack(d + jo, (size_t)jn, g_threads, g_verif, &blob, &bl, &so, &sl) == 0;
        TRACE("  jpeg %d : %llu -> %zu, %.3f -> %.3f\n", i, (unsigned long long)jn, ok ? bl : 0, tj - g_t0, a2_now() - g_t0);
        if (ok && bl >= sl) { free(blob); ok = 0; }
        if (!ok || L.trous[jt[i]].off != jo + so || L.trous[jt[i]].len != sl) {
            if (ok) free(blob);
            L.trous[jt[i]].kind = -1;      /* a retirer */
            redo = 1;
            continue;
        }
        jb[i] = blob; jl[i] = bl;
    }
    TRACE("jpeg %.3fs\n", a2_now() - t0);
    if (thk_ok) a2_join(thk);
    if (redo) {
        int k = 0;
        for (int t = 0; t < L.ntrous; t++) if (L.trous[t].kind >= 0) L.trous[k++] = L.trous[t];
        L.ntrous = k;
        skel_free(&SK);
        memset(&SK, 0, sizeof SK);
        SK.L = &L; SK.d = d; SK.n = n;
        skel_run(&SK);
        TRACE("squelette refait\n");
    }
    if (!r) r = SK.r;
    a2_trou **st = SK.st; SK.st = NULL;
    vbuf m = SK.m, sk = SK.sk;
    uint8_t *skz = SK.skz;
    size_t skl = SK.skl;
    TRACE("squelette %zu -> %zu (%.3fs, fil %.3f -> %.3f)\n", sk.n, skl, a2_now() - t0, SK.t0 - g_t0, SK.t1 - g_t0);
    if (th_ok) a2_join(th);
    if (L.capteur && SJ.len < 0) { TRACE("coeur : erreur %lld\n", (long long)SJ.len); r = -10; }
    TRACE("capteur -> %lld (%.3fs)\n", (long long)SJ.len, a2_now() - t0);
    if (!r) {
        int np = 2;
        for (int i = 0; i < nj; i++) np += jb[i] != NULL;
        size_t *lens = malloc(sizeof(size_t) * np);
        lens[0] = skl; lens[1] = L.capteur ? (size_t)SJ.len : 0;
        /* JPEG dans l'ordre des trous JPEG du layout */
        int k = 2;
        for (int t = 0; t < L.ntrous; t++)
            if (L.trous[t].kind == TROU_JPEG) {
                uint64_t jo = L.trous[t].off - L.trous[t].aux;
                for (int i = 0; i < nj; i++) if (jb[i] && L.jpg[2 * i] == jo) { lens[k++] = jl[i]; break; }
            }
        sha_attendre(SW);
        archive_begin(o, 2, L.lecteur, sha, n, np, lens);
        vb_put(o, skz, skl);
        if (L.capteur) vb_put(o, SJ.out, (size_t)SJ.len);
        for (int t = 0; t < L.ntrous; t++)
            if (L.trous[t].kind == TROU_JPEG) {
                uint64_t jo = L.trous[t].off - L.trous[t].aux;
                for (int i = 0; i < nj; i++) if (jb[i] && L.jpg[2 * i] == jo) { vb_put(o, jb[i], jl[i]); break; }
            }
        free(lens);
        if (o->err) r = -2;
        if (!r && g_verif && !verif_lecteur(o, d, n, L.capteur ? L.canvas : NULL, &sk)) { TRACE("mode 2 : assemblage en echec\n"); r = -1; }
        TRACE("verification %.3fs\n", a2_now() - t0);
    }
    if (JG && jpg_guide_close(JG) && L.g_on && !r) { TRACE("apercu de guidage : decodage en echec\n"); r = -1; }
    for (int i = 0; i < nj; i++) free(jb[i]);
    free(jb); free(jl); free(ord); free(jt); free(st); free(skz); free(m.p); free(sk.p); free(SJ.out);
    layout_free(&L);
    return r;
}

/* ------------------------------------------------------------------ pack */
static int verifier(const vbuf *o, const uint8_t *d, size_t n) {
    uint8_t *x = NULL;
    size_t xn = 0;
    int r = unpack_bytes(o->p, o->n, &x, &xn);
    int ok = !r && xn == n && !memcmp(x, d, n);
    free(x);
    return ok;
}

static int pack_bytes(const uint8_t *d, size_t n, vbuf *o) {
    double t0 = a2_now();
    sha_job SH = {d, n, {0}};
    sha_wait SW = {&SH, 0, 0};
    SW.running = a2_start(&SW.th, sha_run, &SH);
    int done = 0;
    if (g_force < 0 || g_force == 2) {
        vbuf tmp = {0};
        int rl = pack_lecteur(d, n, &SW, &tmp, 0);
        if (rl == 0) { *o = tmp; done = 1; }
        if (!done && (rl == -10 || rl == -1) && g_guide) {   /* v7 : echec avec apercu de guidage -> sans */
            free(tmp.p); tmp = (vbuf){0};
            int gs = g_guide;
            g_guide = 0;
            rl = pack_lecteur(d, n, &SW, &tmp, 0);
            g_guide = gs;
            TRACE("nouvel essai sans apercu de guidage : %d\n", rl);
            if (rl == 0) { *o = tmp; done = 1; }
        }
        if (!done && rl == -10) {                  /* capteur refuse par le coeur : apercus + squelette seulement */
            free(tmp.p); tmp = (vbuf){0};
            if (pack_lecteur(d, n, &SW, &tmp, 1) == 0) { *o = tmp; done = 1; }
        }
        if (!done) free(tmp.p);
        TRACE("mode 2 %s (%.3fs)\n", done ? "ok" : "refuse", a2_now() - t0);
    }
    sha_attendre(&SW);
    if (!done && (g_force < 0 || g_force == 1)) {
        uint8_t *z;
        size_t zl;
        if (cm_compress(d, n, &z, &zl, g_threads) == 0) {
            vbuf tmp = {0};
            archive_begin(&tmp, 1, 0, SH.h, n, 1, &zl);
            vb_put(&tmp, z, zl);
            free(z);
            if (!tmp.err && zl < n && (!g_verif || verifier(&tmp, d, n))) { *o = tmp; done = 1; }
            else free(tmp.p);
        }
        TRACE("mode 1 %s (%.3fs)\n", done ? "ok" : "refuse", a2_now() - t0);
    }
    if (!done) {
        vbuf tmp = {0};
        size_t l = n;
        archive_begin(&tmp, 0, 0, SH.h, n, 1, &l);
        vb_put(&tmp, d, n);
        if (tmp.err) { free(tmp.p); return -2; }
        *o = tmp;
        TRACE("mode 0 (stocke)\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ unpack */
typedef struct { const uint8_t *in; int64_t n; uint16_t *canvas; int64_t stride; int r; const v4_guide *guide; int craw, H; } sdec_job;
static void sdec_run(void *arg) {
    sdec_job *J = arg;
    if (J->craw) J->r = craw_decode(J->in, J->n, (uint8_t *)J->canvas, (int)J->stride, J->H, g_threads);
    else J->r = v4_decode(J->in, J->n, J->canvas, J->stride, g_threads, J->guide);
}

/* canvas_ok / orig (verification au pack) : capteur deja verifie par le coeur, passes JPEG deja verifiees */
static int unpack_lecteur(const uint8_t *const *parts, const size_t *plen, int np, uint8_t *out, size_t n, const uint16_t *canvas_ok,
                          const uint8_t *orig, const vbuf *sk_ok) {
    if (np < 2) return -3;
    int64_t sn = cm_size(parts[0], plen[0]);
    if (sn < 4) return -3;
    uint8_t *sk = malloc((size_t)sn);
    if (!sk) return -2;
    int r;
    if (sk_ok && (int64_t)sk_ok->n == sn) { memcpy(sk, sk_ok->p, (size_t)sn); r = 0; }
    else r = cm_decompress(parts[0], plen[0], sk, (size_t)sn, g_threads);
    a2_layout L;
    memset(&L, 0, sizeof L);
    size_t ml = r ? 0 : get32(sk);
    if (!r && 4 + ml > (size_t)sn) r = -3;
    if (!r) {
        rbuf R = {sk + 4, sk + 4 + ml, 0};
        int mver = (int)rb_var(&R);
        if (mver != 1 && mver != 2) r = -3;
        L.lecteur = (int)rb_var(&R);
        L.capteur = (int)rb_var(&R);
        L.plan.W = (int)rb_var(&R); L.plan.H = (int)rb_var(&R); L.plan.bits = (int)rb_var(&R);
        L.plan.black = (int)rb_var(&R); L.plan.white = (int)rb_var(&R);
        L.big = (int)rb_var(&R);
        L.nx = (int)rb_var(&R); L.TW = (int)rb_var(&R); L.TH = (int)rb_var(&R);
        uint64_t nt = rb_var(&R), prev = 0;
        if (nt > (1u << 24)) r = -3;
        for (uint64_t i = 0; i < nt && !r && !R.err; i++) {
            int64_t dd = rb_svar(&R);
            uint64_t off = prev + (uint64_t)dd, len = rb_var(&R);
            int kind = (int)rb_var(&R);
            uint64_t aux = rb_var(&R);
            if (off + len > n || off + len < off) r = -3;
            else layout_add(&L, off, len, kind, aux);
            prev = off + len;
        }
        if (!r && mver == 2) {
            L.g_on = 1; L.g_jo = rb_var(&R); L.g_jn = rb_var(&R); L.g_offx = (int)rb_svar(&R); L.g_offy = (int)rb_svar(&R);
            if (L.g_jo > n || L.g_jn > n - L.g_jo) r = -3;
        }
        if (R.err) r = -3;
        if (L.lecteur != LECTEUR_TIFF && L.lecteur != LECTEUR_JPEG) r = -3;
    }
    /* capteur en parallele */
    sdec_job SD = {0};
    a2_thread th;
    int th_ok = 0;
    if (!r && L.capteur && canvas_ok) { L.canvas = (uint16_t *)canvas_ok; L.canvas_owned = 0; }
    else if (!r && L.capteur) {
        if ((int64_t)L.plan.W * L.plan.H <= 0 || L.plan.W > 65536 || L.plan.H > 65536) r = -3;
        else {
            L.canvas = malloc((size_t)L.plan.W * L.plan.H * 2);
            L.canvas_owned = 1;
            if (!L.canvas) r = -2;
            else {
                SD = (sdec_job){parts[1], (int64_t)plen[1], L.canvas, L.plan.W, 0, NULL, L.capteur == CAPT_CRAW, L.plan.H};
                if (!L.g_on) th_ok = a2_start(&th, sdec_run, &SD);    /* avec apercu : apres sa restitution */
            }
        }
    }
    /* squelette */
    a2_trou **st = NULL;
    if (!r) {
        st = malloc(sizeof(a2_trou *) * (L.ntrous + 1));
        for (int i = 0; i < L.ntrous; i++) st[i] = &L.trous[i];
        qsort(st, (size_t)L.ntrous, sizeof *st, cmp_trou);
        const uint8_t *s = sk + 4 + ml, *se = sk + sn;
        uint64_t last = 0;
        for (int i = 0; i <= L.ntrous && !r; i++) {
            uint64_t e = i < L.ntrous ? st[i]->off : n;
            if (e < last || (uint64_t)(se - s) < e - last) { r = -3; break; }
            memcpy(out + last, s, (size_t)(e - last));
            s += e - last;
            if (i < L.ntrous) last = st[i]->off + st[i]->len;
        }
        if (!r && s != se) r = -3;
    }
    /* apercus */
    if (!r) {
        int k = 2;
        for (int t = 0; t < L.ntrous && !r; t++) {
            const a2_trou *tr = &L.trous[t];
            if (tr->kind != TROU_JPEG) continue;
            if (k >= np || tr->aux > tr->off) { r = -3; break; }
            if (orig) memcpy(out + tr->off, orig + tr->off, (size_t)tr->len);
            else if (jpg_unpack(out + tr->off - tr->aux, (size_t)tr->aux, parts[k], plen[k], out + tr->off, (size_t)tr->len, g_threads)) r = -4;
            k++;
        }
    }
    jguide *JG = NULL;
    v4_guide G;
    if (!r && L.capteur && !canvas_ok && L.g_on) {
        int gw, gh;
        if (!(JG = jpg_guide_open(out + L.g_jo, (size_t)L.g_jn, &gw, &gh))) r = -4;
        else {
            G = (v4_guide){guide_rows_cb, JG, gw, gh, L.g_offx, L.g_offy, jpg_guide_nc(JG)};
            SD.guide = &G;
            sdec_run(&SD);
        }
    }
    if (th_ok) a2_join(th);
    if (JG && jpg_guide_close(JG) && !r) r = -4;
    if (!r && L.capteur) {
        if (SD.r) r = -4;
        else r = tiff_restaure(out, n, &L, g_threads);
    }
    free(st);
    free(sk);
    layout_free(&L);
    return r;
}

static int unpack_ex(const uint8_t *a, size_t an, uint8_t **outp, size_t *outn, const uint16_t *canvas_ok, const uint8_t *orig,
                     const vbuf *sk_ok) {
    if (an < 52 || memcmp(a, "MAIR", 4) || a[4] != 1) return -3;
    int mode = a[5];
    const uint8_t *sha = a + 8;
    uint64_t n = get64(a + 40);
    uint32_t np = get32(a + 48);
    if (np > 4096 || 52 + 8 * (size_t)np > an) return -3;
    const uint8_t **parts = malloc(sizeof(uint8_t *) * (np + 1));
    size_t *plen = malloc(sizeof(size_t) * (np + 1));
    size_t pos = 52 + 8 * (size_t)np;
    for (uint32_t i = 0; i < np; i++) {
        uint64_t l = get64(a + 52 + 8 * i);
        if (l > an - pos) { free(parts); free(plen); return -3; }
        parts[i] = a + pos; plen[i] = (size_t)l;
        pos += (size_t)l;
    }
    uint8_t *out = malloc(n ? (size_t)n : 1);
    int r = out ? 0 : -2;
    if (!r) {
        if (mode == 0) { if (np < 1 || plen[0] != n) r = -3; else memcpy(out, parts[0], (size_t)n); }
        else if (mode == 1) r = np < 1 ? -3 : cm_decompress(parts[0], plen[0], out, (size_t)n, g_threads);
        else if (mode == 2) r = unpack_lecteur(parts, plen, (int)np, out, (size_t)n, canvas_ok, orig, sk_ok);
        else r = -3;
    }
    if (!r && orig) { if (memcmp(out, orig, (size_t)n)) r = -4; }   /* verification au pack : comparaison directe */
    else if (!r) {
        uint8_t h[32];
        sha256(out, (size_t)n, h);
        if (memcmp(h, sha, 32)) r = -4;
    }
    free(parts); free(plen);
    if (r) { free(out); return r; }
    *outp = out; *outn = (size_t)n;
    return 0;
}

static int unpack_bytes(const uint8_t *a, size_t an, uint8_t **outp, size_t *outn) { return unpack_ex(a, an, outp, outn, NULL, NULL, NULL); }
static int verif_lecteur(const vbuf *o, const uint8_t *d, size_t n, const uint16_t *canvas, const vbuf *sk) {
    uint8_t *x = NULL;
    size_t xn = 0;
    int r = unpack_ex(o->p, o->n, &x, &xn, canvas, d, sk);
    free(x);
    return r == 0 && xn == n;
}

/* ------------------------------------------------------------------ fichiers (chemins UTF-8) */
static FILE *ouvrir(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wp[4096], wm[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 4096)) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8);
    return _wfopen(wp, wm);
#else
    return fopen(path, mode);
#endif
}
static int lire(const char *path, uint8_t **d, size_t *n) {
    FILE *f = ouvrir(path, "rb");
    if (!f) return -1;
    size_t cap = 1 << 20, len = 0;
    uint8_t *b = malloc(cap);
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) == 0) {
        long long s = _ftelli64(f);
        if (s >= 0) { cap = (size_t)s + 1; free(b); b = malloc(cap); }
        _fseeki64(f, 0, SEEK_SET);
    }
#else
    if (fseeko(f, 0, SEEK_END) == 0) {
        off_t s = ftello(f);
        if (s >= 0) { cap = (size_t)s + 1; free(b); b = malloc(cap); }
        fseeko(f, 0, SEEK_SET);
    }
#endif
    if (!b) { fclose(f); return -2; }
    for (;;) {
        if (len == cap) { cap *= 2; uint8_t *q = realloc(b, cap); if (!q) { free(b); fclose(f); return -2; } b = q; }
        size_t k = fread(b + len, 1, cap - len, f);
        len += k;
        if (k == 0) break;
    }
    int err = ferror(f);
    fclose(f);
    if (err) { free(b); return -1; }
    *d = b; *n = len;
    return 0;
}
static int ecrire(const char *path, const uint8_t *d, size_t n) {
    FILE *f = ouvrir(path, "wb");
    if (!f) return -1;
    /* par morceaux de 4 Mo : sous Windows, un seul fwrite geant est ~10 fois plus lent (0,125 s contre 0,012 s
     * pour 54 Mo, mesure v6) */
    size_t k = 0;
    while (k < n) {
        size_t c = n - k < ((size_t)4 << 20) ? n - k : ((size_t)4 << 20);
        size_t w = fwrite(d + k, 1, c, f);
        k += w;
        if (w != c) break;
    }
    int e = fclose(f);
    return k == n && e == 0 ? 0 : -1;
}

static int cmd_pack(const char *in, const char *outp) {
    double t0 = a2_now();
    uint8_t *d;
    size_t n;
    g_t0 = t0;
    { extern int v4_gpu; if (v4_gpu) gpu_start(); }
    if (g_faute == 3 && strstr(in, "plante")) abort();     /* essai : plantage simule (lot pack-dir) */
    if (lire(in, &d, &n)) { fprintf(stderr, "mairaw: cannot read: %s\n", in); return 1; }
    TRACE("lecture %.3f\n", a2_now() - t0);
    vbuf o = {0};
    int r = pack_bytes(d, n, &o);
    TRACE("pack_bytes fini %.3f\n", a2_now() - t0);
    if (!r) r = ecrire(outp, o.p, o.n);
    TRACE("ecriture finie %.3f\n", a2_now() - t0);
    TRACE("pack %s : %zu -> %zu (%.4f) mode %d en %.3fs\n", in, n, o.n, n ? (double)o.n / n : 0.0, o.n > 5 ? o.p[5] : -1, a2_now() - t0);
    free(o.p); free(d);
    if (r) { fprintf(stderr, "mairaw: cannot write: %s\n", outp); return 1; }
    return 0;
}
static int cmd_unpack(const char *in, const char *outp) {
    double t0 = a2_now();
    uint8_t *a, *x = NULL;
    size_t an, xn = 0;
    if (lire(in, &a, &an)) { fprintf(stderr, "mairaw: cannot read: %s\n", in); return 1; }
    int r = unpack_bytes(a, an, &x, &xn);
    free(a);
    if (r) { fprintf(stderr, "mairaw: invalid or corrupt archive (%d): %s\n", r, in); return 1; }
    r = ecrire(outp, x, xn);
    free(x);
    TRACE("unpack %s en %.3fs\n", in, a2_now() - t0);
    if (r) { fprintf(stderr, "mairaw: cannot write: %s\n", outp); return 1; }
    return 0;
}

/* ------------------------------------------------------------------ dossiers */
typedef struct { char **v; int n, cap; } slist;
static void sl_add(slist *s, const char *x) {
    if (s->n == s->cap) { s->cap = s->cap ? 2 * s->cap : 64; s->v = realloc(s->v, sizeof(char *) * s->cap); }
    size_t l = strlen(x) + 1;
    s->v[s->n] = malloc(l);
    memcpy(s->v[s->n++], x, l);
}
static int lister(const char *dir, slist *s) {
#ifdef _WIN32
    wchar_t wd[4096];
    char pat[4200];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if (!MultiByteToWideChar(CP_UTF8, 0, pat, -1, wd, 4096)) return -1;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wd, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char u[4096];
        if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, u, sizeof u, NULL, NULL)) sl_add(s, u);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR *D = opendir(dir);
    if (!D) return -1;
    struct dirent *e;
    while ((e = readdir(D))) {
        char p[4200];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat stt;
        if (stat(p, &stt) == 0 && S_ISREG(stt.st_mode)) sl_add(s, e->d_name);
    }
    closedir(D);
#endif
    /* ordre deterministe */
    for (int i = 0; i < s->n; i++)
        for (int k = i + 1; k < s->n; k++) if (strcmp(s->v[k], s->v[i]) < 0) { char *t = s->v[i]; s->v[i] = s->v[k]; s->v[k] = t; }
    return 0;
}
static void creer_dossier(const char *d) {
#ifdef _WIN32
    wchar_t wd[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, d, -1, wd, 4096)) CreateDirectoryW(wd, NULL);
#else
    mkdir(d, 0777);
#endif
}
/* v8 : chaque fichier d'un lot est traite dans un processus fils (meme executable) : un plantage eventuel ne peut pas
 * arreter le lot ; repli en processus courant si le lancement est impossible.  A2_ISOLE=0 : tout en processus courant. */
static char g_self[4096];
static int g_isole = 1;
static int g_gui = 0;   /* interface graphique : processus fils sans fenetre */
static int run_child(int pack, const char *src, const char *dst) {
#ifdef _WIN32
    /* lancement direct du meme executable (pas de cmd.exe) */
    static wchar_t ws[4096], wd[4096], wx[4096], cmd[13000];
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, ws, 4096) || !MultiByteToWideChar(CP_UTF8, 0, dst, -1, wd, 4096)) return -1000;
    if (!GetModuleFileNameW(NULL, wx, 4096)) return -1000;
    _snwprintf(cmd, 13000, L"\"%ls\" %ls \"%ls\" \"%ls\"", wx, pack ? L"pack" : L"unpack", ws, wd);
    cmd[12999] = 0;
    fflush(NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(wx, cmd, NULL, NULL, FALSE, g_gui ? CREATE_NO_WINDOW : 0, NULL, NULL, &si, &pi)) return -1000;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
#else
    char cmd[13000];
    size_t k = 0;
    const char *args[4] = {g_self, pack ? "pack" : "unpack", src, dst};
    for (int a = 0; a < 4; a++) {
        if (k + 4 >= sizeof cmd) return -1000;
        cmd[k++] = '\'';
        for (const char *c = args[a]; *c; c++) {
            if (k + 8 >= sizeof cmd) return -1000;
            if (*c == '\'') { memcpy(cmd + k, "'\\''", 4); k += 4; } else cmd[k++] = *c;
        }
        cmd[k++] = '\'';
        cmd[k++] = ' ';
    }
    cmd[k] = 0;
    if (!g_self[0]) return -1000;
    fflush(NULL);
    int r = system(cmd);
    return r == -1 ? -1000 : r;
#endif
}
static int cmd_dir(const char *in, const char *outd, int pack) {
    slist s = {0};
    if (lister(in, &s)) { fprintf(stderr, "mairaw: cannot read folder: %s\n", in); return 1; }
    creer_dossier(outd);
    int bad = 0, nb = 0;
    char **echecs = NULL;
    double t0 = a2_now();
    for (int i = 0; i < s.n; i++) {
        const char *nm = s.v[i];
        size_t l = strlen(nm);
        int isa = l > 5 && !strcmp(nm + l - 5, ".mair");
        if (!pack && !isa) continue;
        char src[8400], dst[8400];
        snprintf(src, sizeof src, "%s/%s", in, nm);
        if (pack) snprintf(dst, sizeof dst, "%s/%s.mair", outd, nm);
        else snprintf(dst, sizeof dst, "%s/%.*s", outd, (int)(l - 5), nm);
        int r = g_isole ? run_child(pack, src, dst) : -1000;
        if (r == -1000) r = pack ? cmd_pack(src, dst) : cmd_unpack(src, dst);
        if (r) { if (!echecs) echecs = calloc((size_t)s.n + 1, sizeof(char *)); if (echecs) echecs[bad] = s.v[i]; else free(s.v[i]); }
        bad += r != 0;
        nb++;
        fprintf(stderr, "%s %s\n", r ? "FAILED" : "ok    ", nm);
        if (!r) free(s.v[i]);
    }
    free(s.v);
    fprintf(stderr, "%d file(s), %d error(s), %.2f s\n", nb, bad, a2_now() - t0);
    for (int i = 0; echecs && i < bad; i++) { if (echecs[i]) { fprintf(stderr, "  failed: %s\n", echecs[i]); free(echecs[i]); } }
    free(echecs);
    return bad ? 1 : 0;
}

static void usage(void) {
    fprintf(stderr, "mairaw 0.3: lossless archiver for camera RAW files (Sony ARW); any other file is accepted (generic mode)\n"
                    "  mairaw pack IN OUT | unpack IN OUT | pack-dir DIR OUT | unpack-dir DIR OUT\n"
                    "  mairaw PATH...   (or drag and drop files or folders onto the program):\n"
                    "    photo.ARW -> photo.ARW.mair      photo.ARW.mair -> photo.ARW\n"
                    "    folder    -> folder_mair         folder_mair    -> folder_restored\n");
}

/* Type d'un chemin : 0 absent, 1 fichier, 2 dossier. */
static int path_kind(const char *p) {
#ifdef _WIN32
    wchar_t w[4096];
    if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 4096)) return 0;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
#else
    struct stat st;
    if (stat(p, &st)) return 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
#endif
}
static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a > b && !strcmp(s + a - b, suf);
}
static double file_mb(const char *p) {
#ifdef _WIN32
    wchar_t w[4096];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 4096) || !GetFileAttributesExW(w, GetFileExInfoStandard, &fa)) return 0;
    return ((double)fa.nFileSizeHigh * 4294967296.0 + fa.nFileSizeLow) / 1e6;
#else
    struct stat st;
    return stat(p, &st) ? 0 : (double)st.st_size / 1e6;
#endif
}
static int one_file(int pack, const char *src, const char *dst) {
    int r = g_isole ? run_child(pack, src, dst) : -1000;
    if (r == -1000) r = pack ? cmd_pack(src, dst) : cmd_unpack(src, dst);
    return r;
}
typedef void (*log_fn)(const char *msg);
static void log_stderr(const char *m) { fprintf(stderr, "%s\n", m); }

/* Compresse ou restaure un fichier ou un dossier selon son nom (.mair / _mair), vers dest (NULL : a cote de
 * l'original). Rien n'est jamais ecrase. Retourne le nombre d'erreurs. */
static int g_plan = 0;   /* "mairaw plan" : afficher les taches (op, source, destination, existe) sans rien faire */
static int process_path(const char *p, const char *dest, log_fn lg) {
    static char pd[8400], pre[8400], q[8400], src[8400], dst[8400], m[17000];
    size_t l = strlen(p);
    while (l > 1 && (p[l - 1] == '/' || p[l - 1] == '\\')) l--;
    snprintf(pd, sizeof pd, "%.*s", (int)l, p);
    size_t b0 = l;
    while (b0 > 0 && pd[b0 - 1] != '/' && pd[b0 - 1] != '\\') b0--;
    const char *b = pd + b0;
    size_t bl = l - b0;
    int k = path_kind(pd), pack;
    if (k == 0) { snprintf(m, sizeof m, "Not found: %s", pd); lg(m); return 1; }
    if (dest && dest[0]) snprintf(pre, sizeof pre, "%s/", dest); else snprintf(pre, sizeof pre, "%.*s", (int)b0, pd);
    if (k == 2) {
        pack = !(bl > 5 && !strcmp(b + bl - 5, "_mair"));
        if (pack) snprintf(q, sizeof q, "%s%s_mair", pre, b);
        else snprintf(q, sizeof q, "%s%.*s_restored", pre, (int)(bl - 5), b);
    } else {
        pack = !(bl > 5 && !strcmp(b + bl - 5, ".mair"));
        if (pack) snprintf(q, sizeof q, "%s%s.mair", pre, b);
        else snprintf(q, sizeof q, "%s%.*s", pre, (int)(bl - 5), b);
    }
    if (g_plan && k == 1) { printf("%s\t%s\t%s\t%d\n", pack ? "pack" : "unpack", pd, q, path_kind(q) != 0); return 0; }
    if (!g_plan && path_kind(q)) { snprintf(m, sizeof m, "Already exists, skipped: %s", q); lg(m); return 1; }
    if (k == 1) {
        double t0 = a2_now();
        int r = one_file(pack, pd, q);
        if (r) snprintf(m, sizeof m, "FAILED: %s", b);
        else snprintf(m, sizeof m, "%s %s  (%.1f MB -> %.1f MB, %.1f s)  ->  %s", pack ? "Compressed" : "Restored  ", b,
                      file_mb(pd), file_mb(q), a2_now() - t0, q);
        lg(m);
        return r != 0;
    }
    slist s = {0};
    if (lister(pd, &s)) { snprintf(m, sizeof m, "Cannot read folder: %s", pd); lg(m); return 1; }
    if (g_plan) {
        for (int i = 0; i < s.n; i++) {
            const char *nm = s.v[i];
            size_t nl = strlen(nm);
            int isa = nl > 5 && !strcmp(nm + nl - 5, ".mair");
            if (pack != isa) {
                snprintf(src, sizeof src, "%s/%s", pd, nm);
                if (pack) snprintf(dst, sizeof dst, "%s/%s.mair", q, nm); else snprintf(dst, sizeof dst, "%s/%.*s", q, (int)(nl - 5), nm);
                printf("%s\t%s\t%s\t%d\n", pack ? "pack" : "unpack", src, dst, path_kind(dst) != 0);
            }
            free(s.v[i]);
        }
        free(s.v);
        return 0;
    }
    creer_dossier(q);
    snprintf(m, sizeof m, "%s folder %s  ->  %s", pack ? "Compressing" : "Restoring", b, q);
    lg(m);
    int bad = 0, nb = 0;
    double tin = 0, tout = 0, t0 = a2_now();
    for (int i = 0; i < s.n; i++) {
        const char *nm = s.v[i];
        size_t nl = strlen(nm);
        int isa = nl > 5 && !strcmp(nm + nl - 5, ".mair");
        if (pack == isa) { free(s.v[i]); continue; }
        snprintf(src, sizeof src, "%s/%s", pd, nm);
        if (pack) snprintf(dst, sizeof dst, "%s/%s.mair", q, nm); else snprintf(dst, sizeof dst, "%s/%.*s", q, (int)(nl - 5), nm);
        int r = path_kind(dst) ? 1 : one_file(pack, src, dst);
        nb++;
        bad += r != 0;
        if (!r) { tin += file_mb(src); tout += file_mb(dst); }
        snprintf(m, sizeof m, "  %s %s", r ? "FAILED" : "ok    ", nm);
        lg(m);
        free(s.v[i]);
    }
    free(s.v);
    snprintf(m, sizeof m, "%d file(s), %d error(s): %.1f MB -> %.1f MB in %.1f s", nb, bad, tin, tout, a2_now() - t0);
    lg(m);
    return bad;
}
/* Lance par double-clic ou glisser-deposer (console creee pour nous seuls) : attendre avant de fermer la fenetre. */
static void pause_if_own_console(void) {
#ifdef _WIN32
    DWORD ids[4];
    if (GetConsoleProcessList(ids, 4) <= 1) { fprintf(stderr, "\nPress Enter to close..."); getchar(); }
#endif
}

#ifdef _WIN32
#include "gui_win.c"
#endif

static int run(int argc, char **argv) {
    const char *e;
    if ((e = getenv("A2_THREADS")) && atoi(e) > 0) g_threads = atoi(e);
    if ((e = getenv("A2_BANDES")) && atoi(e) > 0) g_bandes = atoi(e);
    if ((e = getenv("A2_VERIF"))) g_verif = atoi(e);
    if ((e = getenv("A2_TRACE"))) g_trace = atoi(e);
    if ((e = getenv("A2_GUIDE"))) g_guide = atoi(e);
    if ((e = getenv("A2_GDX"))) g_dx = atoi(e);
    if ((e = getenv("A2_GDY"))) g_dy = atoi(e);
    if ((e = getenv("A2_FORCE_MODE"))) g_force = atoi(e);
    if ((e = getenv("A2_FAUTE"))) g_faute = atoi(e);
    if ((e = getenv("A2_ISOLE"))) g_isole = atoi(e);
    {
        extern int v4_gpu;
        v4_gpu = A2_GPU_DEFAUT;
        if ((e = getenv("A2_GPU"))) v4_gpu = atoi(e) != 0;
        gpu_trace = g_trace;
    }
    if (argc > 0 && argv[0] && strlen(argv[0]) < sizeof g_self) strcpy(g_self, argv[0]);
#ifdef _WIN32
    if (argc < 2) return gui_main();
#endif
    if (argc < 2) { usage(); return 2; }
    if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) { usage(); return 0; }
    if (!strcmp(argv[1], "plan")) {   /* mairaw plan [--dest DIR] PATH... (used by the macOS app) */
        int i = 2;
        const char *dest = NULL;
        if (argc > 3 && !strcmp(argv[2], "--dest")) { dest = argv[3]; i = 4; }
        g_plan = 1;
        for (; i < argc; i++) process_path(argv[i], dest, log_stderr);
        return 0;
    }
    if (strcmp(argv[1], "pack") && strcmp(argv[1], "unpack") && strcmp(argv[1], "pack-dir") && strcmp(argv[1], "unpack-dir")) {
        int bad = 0;
        for (int i = 1; i < argc; i++) bad += process_path(argv[i], NULL, log_stderr);
        fprintf(stderr, bad ? "\n%d error(s)\n" : "\nDone.\n", bad);
        pause_if_own_console();
        return bad ? 1 : 0;
    }
    if (argc != 4) { usage(); return 2; }
    if (!strcmp(argv[1], "pack")) return cmd_pack(argv[2], argv[3]);
    if (!strcmp(argv[1], "unpack")) return cmd_unpack(argv[2], argv[3]);
    if (!strcmp(argv[1], "pack-dir")) return cmd_dir(argv[2], argv[3], 1);
    if (!strcmp(argv[1], "unpack-dir")) return cmd_dir(argv[2], argv[3], 0);
    usage();
    return 2;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    /* arguments en UTF-8 (noms de fichiers accentues) */
    int wc = 0;
    wchar_t **wv = CommandLineToArgvW(GetCommandLineW(), &wc);
    if (wv) {
        char **u = malloc(sizeof(char *) * (wc + 1));
        for (int i = 0; i < wc; i++) {
            int l = WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, NULL, 0, NULL, NULL);
            u[i] = malloc((size_t)l + 1);
            WideCharToMultiByte(CP_UTF8, 0, wv[i], -1, u[i], l, NULL, NULL);
        }
        u[wc] = NULL;
        LocalFree(wv);
        return run(wc, u);
    }
#endif
    return run(argc, argv);
}
