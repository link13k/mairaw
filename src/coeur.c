/* SPDX-License-Identifier: Apache-2.0 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, fseeko, pthreads */
#endif
/* MaiRaw: COEUR : codec d un plan capteur generique (mosaique CFA 2x2, W x H, valeurs <= 32767), repris de la v4.
 * Ne connait aucun format de fichier : les lecteurs (arw.c...) lui fournissent le canevas uint16.
 *
 * Capteur Bayer -> 4 plans CFA (ordre fourni : les deux verts d'abord), decoupes en bandes horizontales
 * independantes codees en parallele.  Dans une bande, les plans sont codes l'un apres l'autre ; le plan p voit
 * les plans q < p en entier (voisinage 3x3 non causal) et ses propres voisins causaux.
 *
 * Prediction : moindres carres par bloc (BW x BH), ajustes par l'encodeur (sommes entieres exactes, resolution
 * LDLt en double sans libm) puis QUANTIFIES (Q12) et transmis : le decodeur n'utilise que des entiers.
 *   pred = N + (sum_k c_k (x_k - N) + 2^11) >> 12, x_k : voisins causaux + 3x3 des plans deja codes.
 * Contexte : esperance de |e| = combinaison lineaire (poids Q12 transmis par bande et par plan, ajustes par
 * l'encodeur) des |e| voisins (plan courant causal, plans precedents 3x3), d'un terme de bruit sqrt(niveau)
 * et d'une constante ; quantifiee en log2 (NPO pas par octave).
 * Ligne 0 de chaque bande : MC propre (WW-W, WWW-W, plans precedents), coefficients par bande x plan.
 * Codage : longueur binaire b de |e| autour du mode attendu b0(ctx) ([b == b0], [b > b0], unaire), 2 bits de
 * mantisse adaptatifs, le reste dans un flux de bits bruts separe, signe adaptatif (signes voisins).  Codeur
 * d intervalle binaire a retenue propagee dans le tampon (DERIVATIONS 6.1), sans branche ; probabilites 16 bits a deux vitesses (bayesiennes avec oubli, DERIVATIONS 4) avec taux
 * 1/(n+2) puis plafonds ; le modele d'un plan initialise le suivant. 
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <math.h>
#include "plat.h"
#include "coeur.h"
#include "gpu.h"
#ifdef _WIN32
#include <windows.h>
#define EXPORT
#else
#include <pthread.h>
#include <sched.h>
#define EXPORT
#endif

#ifndef MIX
#define MIX 0
#endif
#ifndef MW0
#define MW0 36000
#endif
#ifndef C2MODE
#define C2MODE 0
#endif
#ifndef RESF
#define RESF 0
#endif
#ifndef CLSEST
#define CLSEST 0
#endif
#ifndef HIST
#define HIST 0
#endif
#ifndef NLF
#define NLF 0
#endif
#ifndef ROWSTAT
#define ROWSTAT 0
#endif
#ifndef HX
#define HX 0
#endif
#ifndef SIDEK
#define SIDEK 0
#endif
#define NIM (5 + MAXF + 4)
#ifndef GS
#define GS 5
#endif
#ifndef GLIN
#define GLIN 2
#endif
#ifndef GPL
#define GPL 15
#endif
#ifndef GCH
#define GCH 0
#endif
#ifndef GACT
#define GACT 1
#endif
#ifndef PIPE
#define PIPE 0
#endif
#ifndef M3BIT
#define M3BIT 1
#endif
#ifndef SIDEK
#define SIDEK 0
#endif
#define NIM (5 + MAXF + 4)
#ifndef M3BIT
#define M3BIT 1
#endif
#ifndef NPO
#define NPO 4
#endif
#ifndef NCTX
#define NCTX 64
#endif
#ifndef BW
#define BW 128
#endif
#ifndef BH
#define BH 256
#endif
#ifndef RF
#define RF 7
#endif
#ifndef RS
#define RS 10
#endif
#ifndef FITSUB
#define FITSUB 1
#endif
#define PAD 3
#ifndef CARRYF
#define CARRYF 1
#endif
#ifndef CARRY
#define CARRY 200
#endif
#ifndef ROW0LS
#define ROW0LS 1
#endif
#ifndef KROWS
#define KROWS 4
#endif
#ifndef FITA
#define FITA 2
#endif
#ifndef PLO
#define PLO 16
#endif
#define PHI (65535 - PLO)
#ifndef CQS
#define CQS 2
#endif
#ifndef RIDGE
#define RIDGE 1e-5
#endif
#define QC 12
#ifndef MAXF
#define MAXF 96
#endif
#define MAXW 24
#ifndef NAA
#define NAA 8
#endif
static const int AOFF[8][2] = {{-1, 0}, {-1, -1}, {-1, 1}, {-2, 0}, {-1, -2}, {-1, 2}, {-2, -1}, {-2, 1}};

/* ------------------------------------------------------------------ codeur d'intervalle */
typedef struct {
    uint64_t low;
    uint32_t range;
    uint8_t cache;
    uint64_t csize;
    uint8_t *p, *end, *beg;
    int err;
    uint8_t *rp, *rend;      /* flux de bits bruts (separe) */
    uint64_t racc;
    int rn;
} renc;

typedef struct {
    uint32_t code, range;
    const uint8_t *p, *end;
    const uint8_t *rp, *rend;
    uint64_t racc;
    int rn;
} rdec;
static inline void raw_put(renc *e, uint32_t v, int n) {     /* n <= 24 */
    e->racc = (e->racc << n) | (v & ((1u << n) - 1));
    e->rn += n;
    while (e->rn >= 8) {
        e->rn -= 8;
        if (e->rp < e->rend) *e->rp++ = (uint8_t)(e->racc >> e->rn); else e->err = 1;
    }
}
static inline void raw_flush(renc *e) { if (e->rn) raw_put(e, 0, 8 - e->rn); }
static inline uint32_t raw_get(rdec *d, int n) {             /* n <= 24 */
    while (d->rn < n) { d->racc = (d->racc << 8) | (d->rp < d->rend ? *d->rp++ : 0); d->rn += 8; }
    d->rn -= n;
    return (uint32_t)(d->racc >> d->rn) & ((1u << n) - 1);
}

static inline void put32le(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint32_t get32le(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
/* (DERIVATIONS.md, section 6) : codeur d'intervalle a retenue propagee dans le tampon.
 * Etat : intervalle [low, low + range) de largeur range dans [2^24, 2^32), low sur 32 bits utiles (+ bit 32 de
 * retenue).  Une retenue ajoute 1 au nombre deja ecrit (octets de poids fort) : on la propage en arriere dans le
 * tampon (les intervalles sont emboites dans [0, 1), donc il existe toujours un octet < 0xFF qui l'absorbe). */
static void re_init(renc *e, uint8_t *buf, size_t cap) {
    e->low = 0; e->range = 0xFFFFFFFFu; e->cache = 0; e->csize = 0; e->p = e->beg = buf; e->end = buf + cap; e->err = 0;
    e->rp = e->rend = NULL; e->racc = 0; e->rn = 0;
}
static void re_carry_slow(renc *e) {
    uint8_t *q = e->p;
    for (;;) {
        if (q == e->beg) { e->err = 1; break; }
        if (*--q != 0xFF) { (*q)++; break; }
        *q = 0;
    }
    e->low &= 0xFFFFFFFFu;
}
#define RE_CARRY(e) do { if ((e)->low >> 32) re_carry_slow(e); } while (0)
static inline void re_shift(renc *e) {        /* emet l'octet de poids fort de low */
    if (e->p < e->end) *e->p++ = (uint8_t)(e->low >> 24); else e->err = 1;
    e->low = (e->low & 0x00FFFFFFu) << 8;
}
static size_t re_flush(renc *e, uint8_t *buf) {
    /* valeur finale V dans [low, low + range) ayant le plus d'octets nuls terminaux (le decodeur complete par des 0) */
    uint64_t hi = e->low + e->range - 1, V = e->low;
    int k;
    for (k = 32; k > 0; k -= 8) { V = ((e->low + (1ull << k) - 1) >> k) << k; if (V <= hi) break; }
    if (k == 0) V = e->low;
    e->low = V;
    RE_CARRY(e);
    for (int i = 0; i < (32 - k) / 8; i++) re_shift(e);
    return (size_t)(e->p - buf);
}
static void rd_init(rdec *d, const uint8_t *buf, size_t n) {
    d->p = buf; d->end = buf + n; d->code = 0; d->range = 0xFFFFFFFFu;
    d->rp = d->rend = NULL; d->racc = 0; d->rn = 0;
    for (int i = 0; i < 4; i++) d->code = (d->code << 8) | (d->p < d->end ? *d->p++ : 0);
}

typedef struct { uint16_t f, s, n; } prob;
static uint8_t SH[4096];
static inline uint32_t pget(const prob *p) { return ((uint32_t)p->f + p->s) >> 1; }
#ifndef KTR
#define KTR 1
#endif
#if KTR
/* (DERIVATIONS.md, section 4) : estimateur bayesien de Bernoulli, loi a priori Beta(a, a), avec oubli :
 * p_{n+1} = p_n + (t - p_n) * max(1 / (n + 1 + 2a), 2^-R) ; taux en Q15 (RTF / RTS, rapide / lent). */
static uint16_t RTF[4096], RTS[4096];
static inline void pupd(prob *p, int bit) {
    int n = p->n;
    int tg = bit ? PLO : PHI;            /* sans branche ; p reste dans [PLO, PHI] */
    p->f = (uint16_t)(p->f + (((tg - (int)p->f) * (int)RTF[n]) >> 15));
    p->s = (uint16_t)(p->s + (((tg - (int)p->s) * (int)RTS[n]) >> 15));
    p->n = (uint16_t)(n + (n < 4094));
}
#else
static inline void pupd(prob *p, int bit) {
    int n = p->n, a = SH[n], sf = a < RF ? a : RF, ss = a < RS ? a : RS;
    int tg = bit ? PLO : PHI;            /* sans branche ; p reste dans [PLO, PHI] */
    p->f = (uint16_t)(p->f + ((tg - (int)p->f) >> sf));
    p->s = (uint16_t)(p->s + ((tg - (int)p->s) >> ss));
    p->n = (uint16_t)(n + (n < 4094));
}
#endif
static inline void enc_bit(renc *e, prob *pr, int bit) {
    uint32_t bound = (e->range >> 16) * pget(pr);
    uint32_t mask = 0u - (uint32_t)bit;
    e->low += bound & mask;
    RE_CARRY(e);
    e->range = (bound & ~mask) | ((e->range - bound) & mask);
    pupd(pr, bit);
    while (e->range < (1u << 24)) { e->range <<= 8; re_shift(e); }
}
static inline int dec_bit(rdec *d, prob *pr) {
    uint32_t bound = (d->range >> 16) * pget(pr);
    int bit = d->code >= bound;
    uint32_t mask = 0u - (uint32_t)bit;
    d->code -= bound & mask;
    d->range = (bound & ~mask) | ((d->range - bound) & mask);
    pupd(pr, bit);
    while (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | (d->p < d->end ? *d->p++ : 0); }
    return bit;
}
/* bits equiprobables, par paquets de 8 au plus */
static inline void enc_direct(renc *e, uint32_t v, int n) {
    while (n > 0) {
        int k = n > 8 ? 8 : n;
        n -= k;
        e->range >>= k;
        e->low += (uint64_t)((v >> n) & ((1u << k) - 1)) * e->range;
        RE_CARRY(e);
        while (e->range < (1u << 24)) { e->range <<= 8; re_shift(e); }
    }
}
static inline uint32_t dec_direct(rdec *d, int n) {
    uint32_t v = 0;
    while (n > 0) {
        int k = n > 8 ? 8 : n;
        n -= k;
        d->range >>= k;
        uint32_t q = d->code / d->range;
        if (q >> k) q = (1u << k) - 1;  /* flux corrompu seulement */
        d->code -= q * d->range;
        v = (v << k) | q;
        while (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | (d->p < d->end ? *d->p++ : 0); }
    }
    return v;
}

/* ------------------------------------------------------------------ entiers signes (information annexe) */
typedef struct { prob t[32]; prob sg; } imodel;
static void im_init(imodel *m) { for (int i = 0; i < 32; i++) m->t[i] = (prob){32768, 32768, 0}; m->sg = (prob){32768, 32768, 0}; }
static inline int bitlen(uint32_t u) { return u ? 32 - __builtin_clz(u) : 0; }
static void enc_int(renc *e, imodel *m, int32_t v) {
    uint32_t u = v < 0 ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
    int b = bitlen(u);              /* 0..31 ; arbre 5 decisions sur 0..31 */
    int node = 1;
    for (int i = 4; i >= 0; i--) { int bit = (b >> i) & 1; enc_bit(e, &m->t[node], bit); node = 2 * node + bit; }
    if (b >= 2) enc_direct(e, u - (1u << (b - 1)), b - 1);
    if (u) enc_bit(e, &m->sg, v < 0);
}
static int32_t dec_int(rdec *d, imodel *m) {
    int node = 1;
    for (int i = 4; i >= 0; i--) node = 2 * node + dec_bit(d, &m->t[node]);
    int b = node - 32;
    uint32_t u = b == 0 ? 0 : b == 1 ? 1 : (1u << (b - 1)) + dec_direct(d, b - 1);
    if (u && dec_bit(d, &m->sg)) return -(int32_t)u;
    return (int32_t)u;
}

/* ------------------------------------------------------------------ voisinages */
typedef struct { int q, dy, dx, res; } feat;   /* res 2 : apercu du plan q en (dy,dx) moins apercu au site N */   /* res : residu du plan q (sans retrait de N) */
/* voisins causaux du plan courant sur les lignes au-dessus (N est la reference, exclu) */
static const int ABOVE[][2] = {{-1, -1}, {-1, 1}, {-2, 0}, {-1, -2}, {-1, 2}, {-2, -1}, {-2, 1}, {-2, -2}, {-2, 2}, {-3, 0},
                               {-1, -3}, {-1, 3}, {-3, -1}, {-3, 1}, {-2, -3}, {-2, 3}, {-3, -2}, {-3, 2}, {-3, -3}, {-3, 3}, {-4, 0}, {-4, -1}, {-4, 1}};
#ifndef NABOVE0
#define NABOVE0 14
#endif
#ifndef NABOVE1
#define NABOVE1 10
#endif
#ifndef NCUR0
#define NCUR0 3
#endif
#ifndef NCUR1
#define NCUR1 2
#endif

#ifndef RG1
#define RG1 2
#endif
#ifndef RG0
#define RG0 2
#endif
#ifndef RGQ1
#define RGQ1 1
#endif
#ifndef RG_L1
#define RG_L1 3
#endif
typedef struct {
    int ncur;          /* nb de voisins sur la ligne courante : (0,-1) .. (0,-ncur) */
    int na;            /* nb de caracteristiques "ligne entiere" */
    feat a[MAXF];
    int nw;            /* nb de poids d'activite */
    int na0;           /* ligne 0 de la bande : WW-W, WWW-W puis plans precedents (lignes 0 et +1) */
    feat a0[MAXF];
} plan_desc;

static void make_desc(int p, plan_desc *D, int guide) {
    int gch = guide == 2;
    memset(D, 0, sizeof *D);
    D->ncur = p == 0 ? NCUR0 : NCUR1;
    int nab = p == 0 ? NABOVE0 : NABOVE1;
    for (int i = 0; i < nab; i++) D->a[D->na++] = (feat){p, ABOVE[i][0], ABOVE[i][1]};
    for (int q = 0; q < p; q++) {
        int rq = (q == 0 && p == 1) ? RG1 : (q == 0 ? RG0 : q == 1 ? RGQ1 : 1);
        for (int dy = -rq; dy <= rq; dy++)
            for (int dx = -rq; dx <= rq; dx++)
                if (abs(dy) + abs(dx) <= (rq > 1 ? RG_L1 : 2)) D->a[D->na++] = (feat){q, dy, dx};
    }
#if RESF
    for (int q = 0; q < p; q++) {
        D->a[D->na++] = (feat){q, 0, 0, 1};
#if RESF >= 2
        D->a[D->na++] = (feat){q, 0, 1, 1}; D->a[D->na++] = (feat){q, 1, 0, 1};
        D->a[D->na++] = (feat){q, 0, -1, 1}; D->a[D->na++] = (feat){q, -1, 0, 1};
#endif
    }
#endif
#if NLF
    if (p >= 1) { D->a[D->na++] = (feat){4, -1, -1, 0}; D->a[D->na++] = (feat){4, -1, 0, 0}; D->a[D->na++] = (feat){4, 0, -1, 0}; D->a[D->na++] = (feat){4, 0, 0, 0}; }
#endif
    if (guide && ((GPL >> p) & 1)) {
#if GS == 1
        static const int GO[4][2] = {{0, 0}, {0, -1}, {0, 1}, {1, 0}};
        for (int i = 0; i < 4; i++) D->a[D->na++] = (feat){p, GO[i][0], GO[i][1], 2};
#elif GS == 5
        for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++)
            if (!(dy == -1 && dx == 0) && abs(dx) + abs(dy) <= 3) D->a[D->na++] = (feat){p, dy, dx, 2};
#elif GS == 3
        for (int dy = -1; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++)
            if (!(dy == -1 && dx == 0) && abs(dx) + abs(dy) <= 2) D->a[D->na++] = (feat){p, dy, dx, 2};
#else
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++)
            if (!(dy == -1 && dx == 0)) D->a[D->na++] = (feat){p, dy, dx, 2};
#endif
    }
    if (gch && GCH && p >= 2) {
        static const int GO[4][2] = {{0, 0}, {0, -1}, {0, 1}, {1, 0}};
        for (int c = 0; c < 2; c++) for (int i = 0; i < GCH; i++) D->a[D->na++] = (feat){p, GO[i][0], GO[i][1], 3 + c};
    }
    D->na0 = 2;
    for (int q = 0; q < p; q++)
        for (int dy = 0; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) D->a0[D->na0++] = (feat){q, dy, dx};
    /* poids d'activite : const, |eN|, |eNW|, |eNE|, |eNN|, (|e_q|, M3_q) par q<p, |eW|, |eWW|, T(pred) */
    D->nw = 1 + NAA + 2 * p + 3 + (guide && GACT ? 1 : 0);   /* v7 : + gradient de l'apercu au site */
}

/* ------------------------------------------------------------------ bande */
typedef struct {
    prob z[NCTX], up[NCTX], su[NCTX][16], sd[NCTX][16];
    prob m1[NCTX][18];
    prob m2[NCTX][18][2];
#if M3BIT
    prob m3[NCTX][18][4];
#endif
    prob sign[9];
#if MIX
    prob z_2[NCTX], up_2[NCTX], su_2[NCTX][16], sd_2[NCTX][16];
    prob m1_2[NCTX][18];
    prob m2_2[NCTX][18][2];
#if M3BIT
    prob m3_2[NCTX][18][4];
#endif
    int32_t w_z[NCTX][2], w_up[NCTX][2], w_su[NCTX][2], w_sd[NCTX][2], w_m1[NCTX][2], w_m2[NCTX][2];
#if M3BIT
    int32_t w_m3[NCTX][2];
#endif
#endif
} pmodel;

typedef struct {
    int pw, bh, S;          /* largeur plan, hauteur bande, pas des tableaux */
    int maxv;
    int16_t *gd[4];         /* v7 : apercu JPEG echantillonne aux sites de chaque plan (avec marges) */
    int16_t *grow;          /* v7 : lignes de luminance de l'apercu couvrant la bande */
    int16_t *gcrow[2];      /* v7 : chromas (GCH) */
    int16_t *gc[2][2];      /* v7 : chromas aux sites des plans 2 et 3 */
    size_t gcap;
    int gya, gyb;
    int16_t *v[5], *r[4];   /* valeurs et residus, avec marges PAD ; v[4] : caracteristique non lineaire (NLF) */
    int32_t *m3[4];         /* somme 3x3 de |r| des plans termines */
    int32_t *part, *apart;
    int nbx, nby;
    int xs[64 + 1], ys[64 + 1];
    int32_t coef[64][64][MAXF + 4];   /* [by][bx][k] : k < ncur : ligne courante, puis na */
    int32_t w[MAXW];
    int32_t c0[MAXF];       /* ligne 0 : coefficients Q12 */
    int32_t noff[4];        /* decalage o du modele de bruit (ecart type ~ sqrt(pred - o)) par plan */
    int bidx;
    size_t ncap;            /* cellules allouees par tableau (reutilisation entre bandes) */
    int fresh;
    pmodel pm;
} band_t;

static uint16_t TSQ[65536];
static uint16_t GLUT[65536];
static void mix_tables(void);
static void init_tables(void) {
    static volatile int done = 0;
    if (done) return;
#if MIX
    mix_tables();
#endif
    /* GLUT : apercu (8 Y, signe sur 16 bits) -> valeur de guidage ; GLIN : ~lineaire (Y8^2 / 256, 14 bits) */
    for (int i = 0; i < 65536; i++) {
        int v = (int16_t)i;
        if (v < 0) v = 0;
        if (v > 2047) v = 2047;
        GLUT[i] = (uint16_t)(GLIN ? (v * v) >> 8 : v);
    }
    /* TSQ[v] = floor(sqrt(16 v)) en entier */
    for (int n = 0; n < 4096; n++) { int a = 0; while ((2 << a) <= n + 2) a++; SH[n] = (uint8_t)a; }
#if KTR
#ifndef KTA2
#define KTA2 16     /* 4 (1 + 2a) - 4 : a = 1/2 (Krichevsky-Trofimov) -> 4 ; 16 : a = 2 (meilleur, neutre a 0,002 % pres) */
#endif
    for (int n = 0; n < 4096; n++) {
        int den4 = 4 * n + 4 + KTA2;                                  /* 4 (n + 1 + 2a) */
        int r = (int)((4 * 32768 + den4 / 2) / den4);
        RTF[n] = (uint16_t)(r > (32768 >> RF) ? r : (32768 >> RF));
        RTS[n] = (uint16_t)(r > (32768 >> RS) ? r : (32768 >> RS));
        if (RTF[n] > 16384) RTF[n] = 16384;
        if (RTS[n] > 16384) RTS[n] = 16384;
    }
#endif
    uint32_t s = 0;
    for (uint32_t v = 0; v < 65536; v++) {
        uint32_t t = 16 * v;
        while ((s + 1) * (s + 1) <= t) s++;
        TSQ[v] = (uint16_t)s;
    }
    done = 1;
}

#ifdef DBGB
static inline int16_t *at16(void *av, int S, size_t ncap, int y, int x, int line) {
    int16_t *a = av;
    long i = (long)((y) + PAD) * S + (x) + PAD;
    if (x < -PAD || x >= S - PAD || i < 0 || (size_t)i >= ncap) { fprintf(stderr, "AT hors bornes ligne %d : y %d x %d S %d ncap %zu%c", line, y, x, S, ncap, 10); abort(); }
    return a + i;
}
#define AT(a, y, x) (*_Generic((a), int16_t *: at16, const int16_t *: at16c, int32_t *: at32, const int32_t *: at32c)((void *)(a), B->S, B->ncap, (y), (x), __LINE__))
static inline int16_t *at16c(void *a, int S, size_t n, int y, int x, int l) { return at16(a, S, n, y, x, l); }
static inline int32_t *at32(void *a, int S, size_t ncap, int y, int x, int line) {
    long i = (long)((y) + PAD) * S + (x) + PAD;
    if (x < -PAD || x >= S - PAD || i < 0 || (size_t)i >= ncap) { fprintf(stderr, "AT32 hors bornes ligne %d : y %d x %d%c", line, y, x, 10); abort(); }
    return (int32_t *)a + i;
}
static inline int32_t *at32c(void *a, int S, size_t n, int y, int x, int l) { return at32(a, S, n, y, x, l); }
#else
#define AT(a, y, x) ((a)[((y) + PAD) * B->S + (x) + PAD])
#endif

static void band_geom(band_t *B, int pw, int bh) {
    B->pw = pw; B->bh = bh; B->S = pw + 2 * PAD;
    B->nbx = (pw + BW / 2) / BW; if (B->nbx < 1) B->nbx = 1; if (B->nbx > 64) B->nbx = 64;
    B->nby = (bh + BH / 2) / BH; if (B->nby < 1) B->nby = 1; if (B->nby > 64) B->nby = 64;
    for (int i = 0; i <= B->nbx; i++) B->xs[i] = (int)((int64_t)pw * i / B->nbx);
    for (int i = 0; i <= B->nby; i++) B->ys[i] = (int)((int64_t)bh * i / B->nby);
}
static int band_alloc(band_t *B, int pw, int bh) {
    memset(B, 0, sizeof *B);
    B->pw = pw; B->bh = bh; B->S = pw + 2 * PAD;
    size_t n = (size_t)(bh + 2 * PAD) * B->S;
    B->ncap = n;
    for (int p = 0; p < 4; p++) {
        B->v[p] = calloc(n, 2); B->r[p] = calloc(n, 2); B->m3[p] = calloc(n, 4);
        if (!B->v[p] || !B->r[p] || !B->m3[p]) return -1;
    }
    B->v[4] = calloc(n, 2);
    if (!B->v[4]) return -1;
    for (int p = 0; p < 4; p++) { B->gd[p] = calloc(n, 2); if (!B->gd[p]) return -1; }
    if (GCH) for (int p = 0; p < 2; p++) for (int c = 0; c < 2; c++) { B->gc[p][c] = calloc(n, 2); if (!B->gc[p][c]) return -1; }
    B->part = calloc(B->S, 4); B->apart = calloc(B->S, 4);
    if (!B->part || !B->apart) return -1;
    band_geom(B, pw, bh);
    return 0;
}
/* v6 : une bande allouee par fil et reutilisee (encodage puis verification, bandes suivantes) au lieu d'un
 * calloc de ~23 Mo par bande et par passe ; remise a zero complete (etat identique a un calloc neuf, donc a
 * celui du decodeur de l'unpack). */
static void band_free(band_t *B);
static band_t *band_get(band_t **cache, int pw, int bh, int bhcap) {
    band_t *B = *cache;
    if (B && (B->S != pw + 2 * PAD || (size_t)(bh + 2 * PAD) * B->S > B->ncap)) { band_free(B); free(B); B = *cache = NULL; }
    if (!B) {
        B = malloc(sizeof *B);
        if (!B) return NULL;
        if (band_alloc(B, pw, bhcap > bh ? bhcap : bh)) { band_free(B); free(B); return NULL; }
        B->fresh = 1;
        *cache = B;
    }
    if (!B->fresh) {
        size_t n = B->ncap;
        band_t keep = *B;
        for (int p = 0; p < 4; p++) { memset(keep.v[p], 0, n * 2); memset(keep.r[p], 0, n * 2); memset(keep.m3[p], 0, n * 4); }
        memset(keep.v[4], 0, n * 2);
        for (int p = 0; p < 4; p++) memset(keep.gd[p], 0, n * 2);
        memset(keep.part, 0, (size_t)keep.S * 4); memset(keep.apart, 0, (size_t)keep.S * 4);
        memset(B, 0, sizeof *B);
        for (int p = 0; p < 5; p++) B->v[p] = keep.v[p];
        for (int p = 0; p < 4; p++) B->gd[p] = keep.gd[p];
        for (int p = 0; p < 4; p++) { B->r[p] = keep.r[p]; B->m3[p] = keep.m3[p]; }
        B->part = keep.part; B->apart = keep.apart; B->ncap = n;
        B->grow = keep.grow; B->gcap = keep.gcap;
        B->gcrow[0] = keep.gcrow[0]; B->gcrow[1] = keep.gcrow[1];
        for (int p = 0; p < 2; p++) for (int c = 0; c < 2; c++) { B->gc[p][c] = keep.gc[p][c]; if (keep.gc[p][c]) memset(keep.gc[p][c], 0, n * 2); }
    }
    B->fresh = 0;
    band_geom(B, pw, bh);
    return B;
}
static void band_free(band_t *B) {
    for (int p = 0; p < 4; p++) { free(B->v[p]); free(B->r[p]); free(B->m3[p]); }
    free(B->v[4]);
    for (int p = 0; p < 4; p++) free(B->gd[p]);
    free(B->grow); free(B->gcrow[0]); free(B->gcrow[1]);
    for (int p = 0; p < 2; p++) for (int c = 0; c < 2; c++) free(B->gc[p][c]);
    free(B->part); free(B->apart);
}

/* plan 0 : probabilites a 1/2 ; plans suivants : on garde le modele appris sur le plan precedent de la bande,
 * avec un compte plafonne a CARRY (il se readapte vite) */
static void pm_init(pmodel *m, int pl) {
    prob *p = (prob *)m;
#if MIX
    size_t n = offsetof(pmodel, w_z) / sizeof(prob);
    if (pl == 0) {
        int32_t *w = &m->w_z[0][0];
        size_t nw = (sizeof *m - offsetof(pmodel, w_z)) / sizeof(int32_t);
        for (size_t i = 0; i < nw; i++) w[i] = MW0;
    }
#else
    size_t n = sizeof *m / sizeof(prob);
#endif
    if (pl == 0 || CARRY < 0) { for (size_t i = 0; i < n; i++) p[i] = (prob){32768, 32768, 0}; return; }
    for (size_t i = 0; i < n; i++) {
        if (p[i].n > CARRY) p[i].n = CARRY;
        if (CARRYF) p[i].f = p[i].s;     /* la composante rapide repart de la lente */
    }
}

/* marges d'un plan termine : replication */
static void pad_full16(band_t *B, int16_t *a) {
    int pw = B->pw, bh = B->bh;
    for (int y = 0; y < bh; y++) {
        for (int k = 1; k <= PAD; k++) { AT(a, y, -k) = AT(a, y, 0); AT(a, y, pw - 1 + k) = AT(a, y, pw - 1); }
    }
    for (int k = 1; k <= PAD; k++) {
        memcpy(&AT(a, -k, -PAD), &AT(a, 0, -PAD), B->S * 2);
        memcpy(&AT(a, bh - 1 + k, -PAD), &AT(a, bh - 1, -PAD), B->S * 2);
    }
}
static void make_m3(band_t *B, int q) {
    int pw = B->pw, bh = B->bh;
    int16_t *r = B->r[q];
    int32_t *m = B->m3[q];
    for (int y = 0; y < bh; y++) {
        const int16_t *a = &AT(r, y - 1, 0), *b = &AT(r, y, 0), *c = &AT(r, y + 1, 0);
        int32_t *o = &AT(m, y, 0);
        for (int x = 0; x < pw; x++) {
            int s = 0;
            for (int dx = -1; dx <= 1; dx++) s += abs(a[x + dx]) + abs(b[x + dx]) + abs(c[x + dx]);
            o[x] = s;
        }
    }
}

/* caracteristique non lineaire (NLF) calculee sur le plan 0 termine : dans le carre (y..y+1, x..x+1),
 * moyenne de la diagonale la plus homogene (interpolation dirigee par les contours) */
static void make_nl(band_t *B) {
    int pw = B->pw, bh = B->bh;
    const int16_t *g = B->v[0];
    int16_t *o = B->v[4];
    for (int y = 0; y < bh; y++) {
        const int16_t *r0 = &AT(g, y, 0), *r1 = &AT(g, y + 1, 0);
        int16_t *t = &AT(o, y, 0);
        for (int x = 0; x < pw; x++) {
            int a = r0[x], bq = r0[x + 1], c = r1[x], d = r1[x + 1];
#if NLF == 2
            int dh = abs(a - bq) + abs(c - d), dv = abs(a - c) + abs(bq - d);
            t[x] = (int16_t)(dh < dv ? (a + bq + c + d + 2 - ((bq + d) - (a + c)) * 0) >> 2 : (a + bq + c + d + 2) >> 2);
#else
            t[x] = (int16_t)(abs(a - d) < abs(bq - c) ? (a + d + 1) >> 1 : (bq + c + 1) >> 1);
#endif
        }
    }
    pad_full16(B, o);
}

/* marges du plan courant en cours de codage (memes regles a l'encodage et au decodage) */
static inline void row_start(band_t *B, int16_t *a, int y) {
    int16_t v = y ? AT(a, y - 1, 0) : 0;
    for (int k = 1; k <= PAD; k++) AT(a, y, -k) = v;
}
static inline void row_done(band_t *B, int16_t *a, int y) {
    int pw = B->pw;
    for (int k = 1; k <= PAD; k++) AT(a, y, pw - 1 + k) = AT(a, y, pw - 1);
    if (y == 0) {
        for (int k = 1; k <= PAD; k++) AT(a, 0, -k) = AT(a, 0, 0);
        for (int k = 1; k <= PAD; k++) memcpy(&AT(a, -k, -PAD), &AT(a, 0, -PAD), B->S * 2);
    }
}

/* partie "ligne entiere" de la prediction, lignes y >= 1 */
static void pred_part(band_t *B, const plan_desc *D, int p, int y) {
    int by = 0;
    while (y >= B->ys[by + 1]) by++;
    const int16_t *N = &AT(B->v[p], y - 1, 0);
    int32_t *part = B->part;
    for (int bx = 0; bx < B->nbx; bx++) {
        int x0 = B->xs[bx], x1 = B->xs[bx + 1];
        const int32_t *c = B->coef[by][bx] + D->ncur;
        for (int x = x0; x < x1; x++) part[x] = 1 << (QC - 1);
        for (int k = 0; k < D->na; k++) {
            const feat *f = &D->a[k];
            int32_t ck = c[k];
            if (!ck) continue;
            if (f->res >= 3) {
                const int16_t *src = &AT(B->gc[f->q - 2][f->res - 3], y + f->dy, f->dx), *gn = &AT(B->gc[f->q - 2][f->res - 3], y - 1, 0);
                for (int x = x0; x < x1; x++) part[x] += ck * (src[x] - gn[x]);
                continue;
            }
            if (f->res == 2) {
                const int16_t *src = &AT(B->gd[f->q], y + f->dy, f->dx), *gn = &AT(B->gd[f->q], y - 1, 0);
                for (int x = x0; x < x1; x++) part[x] += ck * (src[x] - gn[x]);
                continue;
            }
            if (f->res) {
                const int16_t *src = &AT(B->r[f->q], y + f->dy, f->dx);
                for (int x = x0; x < x1; x++) part[x] += ck * src[x];
                continue;
            }
            const int16_t *src = &AT(B->v[f->q], y + f->dy, f->dx);
            for (int x = x0; x < x1; x++) part[x] += ck * (src[x] - N[x]);
        }
    }
}

/* partie "ligne entiere" de l'activite */
static inline int nsq(int pred, int o) { int t = pred - o; t = t < 0 ? 0 : t > 65535 ? 65535 : t; return TSQ[t]; }
static inline int16_t c16(int v) { return (int16_t)(v > 16383 ? 16383 : v); }
static void act_part(band_t *B, const plan_desc *D, int p, int y) {
    const int32_t *w = B->w;
    const int16_t *rN = &AT(B->r[p], y - 1, 0), *rNN = &AT(B->r[p], y - 2, 0);
    int32_t *ap = B->apart;
    int pw = B->pw;
    for (int x = 0; x < pw; x++) ap[x] = w[0] * 16;
    for (int k = 0; k < NAA; k++) {
        const int16_t *ra = &AT(B->r[p], y + AOFF[k][0], AOFF[k][1]);
        int32_t wk = w[1 + k];
        for (int x = 0; x < pw; x++) ap[x] += wk * abs(ra[x]);
    }
    (void)rN; (void)rNN;
    for (int q = 0; q < p; q++) {
        const int16_t *rq = &AT(B->r[q], y, 0);
        const int32_t *mq = &AT(B->m3[q], y, 0);
        int32_t wa = w[1 + NAA + 2 * q], wb = w[2 + NAA + 2 * q];
        for (int x = 0; x < pw; x++) ap[x] += wa * abs(rq[x]) + wb * mq[x];
    }
    if (D->nw > 4 + NAA + 2 * p) {
        int32_t wg = w[4 + NAA + 2 * p];
        const int16_t *g0 = &AT(B->gd[p], y, 0), *gu = &AT(B->gd[p], y - 1, 0), *gd = &AT(B->gd[p], y + 1, 0);
        for (int x = 0; x < pw; x++) ap[x] += wg * c16(abs(g0[x + 1] - g0[x - 1]) + abs(gd[x] - gu[x]));
    }
}

static inline int qlog(int32_t A) {
    if (A < 1) A = 1;
    int b = 31 - __builtin_clz((uint32_t)A);
    int idx;
#if NPO == 8
    idx = b >= 3 ? b * 8 + ((A >> (b - 3)) & 7) : b * 8;
    idx -= 8 * 8;
#elif NPO == 4
    idx = b >= 2 ? b * 4 + ((A >> (b - 2)) & 3) : b * 4;
    idx -= 8 * 4;
#else
    idx = b * 2 + (b >= 1 ? ((A >> (b - 1)) & 1) : 0);
    idx -= 8 * 2;
#endif
    return idx < 0 ? 0 : idx >= NCTX ? NCTX - 1 : idx;
}

static inline int mkctx(int32_t A) { return qlog(A); }
/* contexte combine passe a put_res / get_res : ctx | c2 << 8 (c2 : contexte du 2e modele melange) */
static inline int mkcf(int32_t A, int eW, int eN) {
    int ctx = qlog(A);
#if MIX
#if C2MODE == 0
    int32_t Lc = 2048 * (abs(eW) + abs(eN));
    int r = 2 * Lc < A ? 0 : Lc < A ? 1 : Lc < 2 * A ? 2 : 3;
    int c2 = (ctx >> 2) * 4 + r;
#else
    int c2 = ctx;
#endif
    return ctx | (c2 << 8);
#else
    (void)eW; (void)eN;
    return ctx;
#endif
}
static inline int sgn3(int v) { return (v > 0) - (v < 0); }

/* longueur binaire attendue selon le contexte (sert seulement a ordonner les decisions) */
#ifndef B0OFF
#define B0OFF 0
#endif
static inline int bmode(int ctx) { int b = (ctx >> 2) - 3 + B0OFF; return b < 0 ? 0 : b > 15 ? 15 : b; }
/* code / decode un residu : b = longueur binaire de |e| (0..16), codee autour de b0 = bmode(ctx) :
 * [b == b0 ?] [b > b0 ?] puis unaire ; mantisse : 1-2 bits adaptatifs, reste brut ; signe. */
#if MIX
/* melange logistique de deux modeles (contexte ctx et contexte c2), poids par famille de decision x ctx */
#include "logist.h"
#define STR dac_st   /* réciproque de la logistique (logist.h) */
#define SQT dac_sq   /* logistique, indice d + 2048 */
static void mix_tables(void) { dac_logist_init(); }
#ifndef MLR
#define MLR 6
#endif
#define MIXCORE(a, b, w)                                                       \
    int s1 = STR[pget(a) >> 4], s2 = STR[pget(b) >> 4];                         \
    int dot = (w[0] * s1 + w[1] * s2) >> 16;                                    \
    dot = dot < -2047 ? -2047 : dot > 2047 ? 2047 : dot;                        \
    int p12 = SQT[dot + 2048];                                                  \
    uint32_t pp = (uint32_t)p12 << 4;
#define MIXUPD(a, b, w, bit)                                                   \
    {                                                                          \
        int err = ((!(bit)) << 12) - p12;                                      \
        w[0] += (s1 * err * MLR) >> 10;                                        \
        w[1] += (s2 * err * MLR) >> 10;                                        \
        w[0] = w[0] < -(1 << 19) ? -(1 << 19) : w[0] > (1 << 19) ? (1 << 19) : w[0]; \
        w[1] = w[1] < -(1 << 19) ? -(1 << 19) : w[1] > (1 << 19) ? (1 << 19) : w[1]; \
        pupd(a, bit); pupd(b, bit);                                            \
    }
static inline void enc_mix(renc *e, prob *a, prob *b, int32_t *w, int bit) {
    MIXCORE(a, b, w)
    uint32_t bound = (e->range >> 16) * pp;
    uint32_t mask = 0u - (uint32_t)bit;
    e->low += bound & mask;
    RE_CARRY(e);
    e->range = (bound & ~mask) | ((e->range - bound) & mask);
    MIXUPD(a, b, w, bit)
    while (e->range < (1u << 24)) { e->range <<= 8; re_shift(e); }
}
static inline int dec_mix(rdec *d, prob *a, prob *b, int32_t *w) {
    MIXCORE(a, b, w)
    uint32_t bound = (d->range >> 16) * pp;
    int bit = d->code >= bound;
    uint32_t mask = 0u - (uint32_t)bit;
    d->code -= bound & mask;
    d->range = (bound & ~mask) | ((d->range - bound) & mask);
    MIXUPD(a, b, w, bit)
    while (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | (d->p < d->end ? *d->p++ : 0); }
    return bit;
}
#define CTXDEC int ctx = cf & 255, c2 = cf >> 8;
#define EB2(fl, idx, bit) enc_mix(e, &M->fl[ctx] idx, &M->fl##_2[c2] idx, M->w_##fl[ctx], bit)
#define DB2(fl, idx) dec_mix(d, &M->fl[ctx] idx, &M->fl##_2[c2] idx, M->w_##fl[ctx])
#else
#define CTXDEC int ctx = cf;
#define EB2(fl, idx, bit) enc_bit(e, &M->fl[ctx] idx, bit)
#define DB2(fl, idx) dec_bit(d, &M->fl[ctx] idx)
#endif
#define NOIDX
static inline void put_res(renc *e, pmodel *M, int cf, int sctx, int ev) {
    CTXDEC
    uint32_t u = ev < 0 ? -ev : ev;
    int b = bitlen(u);
    int b0 = bmode(ctx);
    EB2(z, NOIDX, b != b0);
    if (b != b0) {
        int upw = b > b0;
        if (b0 > 0 && b0 < 16) EB2(up, NOIDX, upw);
        if (upw) { for (int k = b0 + 1; k < 16; k++) { EB2(su, [k - b0 - 1], k != b); if (k == b) break; } }
        else { for (int k = b0 - 1; k > 0; k--) { EB2(sd, [b0 - 1 - k], k != b); if (k == b) break; } }
    }
    if (b >= 2) {
        int nb = b - 1;
        uint32_t m = u - (1u << nb);
        int b1 = (m >> (nb - 1)) & 1;
        EB2(m1, [b], b1);
        if (nb >= 2) {
            int b2 = (m >> (nb - 2)) & 1;
            EB2(m2, [b][b1], b2);
#if M3BIT
            if (nb >= 3) {
                EB2(m3, [b][b1 * 2 + b2], (m >> (nb - 3)) & 1);
                if (nb >= 4) raw_put(e, m, nb - 3);
            }
#else
            if (nb >= 3) raw_put(e, m, nb - 2);
#endif
        }
    }
    if (u) enc_bit(e, &M->sign[sctx], ev < 0);
}
static inline int get_res(rdec *d, pmodel *M, int cf, int sctx) {
    CTXDEC
    int b0 = bmode(ctx), b = b0;
    if (DB2(z, NOIDX)) {
        int upw = b0 == 0 ? 1 : b0 == 16 ? 0 : DB2(up, NOIDX);
        if (upw) { b = b0 + 1; while (b < 16 && DB2(su, [b - b0 - 1])) b++; }
        else { b = b0 - 1; while (b > 0 && DB2(sd, [b0 - 1 - b])) b--; }
    }
    uint32_t u;
    if (b < 2) u = (uint32_t)b;
    else {
        int nb = b - 1;
        int b1 = DB2(m1, [b]);
        uint32_t m = (uint32_t)b1;
        if (nb >= 2) {
            m = (m << 1) | (uint32_t)DB2(m2, [b][b1]);
#if M3BIT
            if (nb >= 3) {
                m = (m << 1) | (uint32_t)DB2(m3, [b][m & 3]);
                if (nb >= 4) m = (m << (nb - 3)) | raw_get(d, nb - 3);
            }
#else
            if (nb >= 3) m = (m << (nb - 2)) | raw_get(d, nb - 2);
#endif
        }
        u = (1u << nb) + m;
    }
    if (u && dec_bit(d, &M->sign[sctx])) return -(int)u;
    return (int)u;
}

#ifdef PROF
#include <x86intrin.h>
static volatile int64_t g_prof[8];
EXPORT void v4_prof(int64_t *o) { for (int i = 0; i < 8; i++) { o[i] = g_prof[i]; g_prof[i] = 0; } }
#define QT(i) do { uint64_t t_ = __rdtsc(); if (i) InterlockedExchangeAdd64((volatile LONG64 *)&g_prof[i], (int64_t)(t_ - q_prev)); q_prev = t_; } while (0)
#else
#define QT(i) (void)0
#endif
/* prediction de la ligne 0 d'une bande (pas de ligne au-dessus) */
static inline int row0_pred(const band_t *B, const plan_desc *D, int p, int x, const int16_t *vr) {
    int maxv = B->maxv, pred;
    const int16_t *g = &AT(B->v[0], 0, 0);
    if (x < 3 || !ROW0LS) {
        if (p == 0) pred = x ? vr[x - 1] : (maxv + 1) >> 1;
        else pred = x ? vr[x - 1] + g[x] - g[x - 1] : g[0];
    } else {
        int W = vr[x - 1];
        int32_t s = (1 << (QC - 1)) + B->c0[0] * (vr[x - 2] - W) + B->c0[1] * (vr[x - 3] - W);
        for (int k = 2; k < D->na0; k++) {
            const feat *f = &D->a0[k];
            s += B->c0[k] * (AT(B->v[f->q], f->dy, x + f->dx) - W);
        }
        pred = W + (s >> QC);
    }
    return pred < 0 ? 0 : pred > maxv ? maxv : pred;
}
/* code (enc=1) ou decode un plan d'une bande ; les coefficients et poids sont deja dans B */
static void code_plane(band_t *B, const plan_desc *D, int p, renc *E, rdec *R) {
    int pw = B->pw, bh = B->bh, maxv = B->maxv;
    int16_t *v = B->v[p], *r = B->r[p];
    const int16_t *v0 = B->v[0];
    pmodel *M = &B->pm;
    const int32_t *w = B->w;
    int32_t wW = w[1 + NAA + 2 * p], wWW = w[2 + NAA + 2 * p], wL = w[3 + NAA + 2 * p];
    /* residus du plan : remis a zero (marges comprises) */
    memset(r, 0, (size_t)(bh + 2 * PAD) * B->S * 2);
#ifdef PROF
    uint64_t q_prev = __rdtsc();
#endif
    for (int y = 0; y < bh; y++) {
        row_start(B, v, y);
        row_start(B, r, y);
        QT(0);
        act_part(B, D, p, y);
        QT(5);
        int16_t *vr = &AT(v, y, 0), *rr = &AT(r, y, 0);
        const int16_t *rN = &AT(r, y - 1, 0);
        if (y == 0) {
            for (int x = 0; x < pw; x++) {
                int pred = row0_pred(B, D, p, x, vr);
                int32_t A = B->apart[x] + wW * abs(rr[x - 1]) + wWW * abs(rr[x - 2]) + wL * nsq(pred, B->noff[p]);
                int ctx = mkcf(A, rr[x - 1], rN[x]);
                int sctx = (sgn3(rr[x - 1]) + 1) * 3 + sgn3(rN[x]) + 1;
                int ev;
                if (E) { ev = vr[x] - pred; put_res(E, M, ctx, sctx, ev); }
                else { ev = get_res(R, M, ctx, sctx); vr[x] = (int16_t)(pred + ev); }
                rr[x] = (int16_t)ev;
            }
        } else {
            pred_part(B, D, p, y);
            QT(6);
            const int16_t *N = &AT(v, y - 1, 0);
            int by = 0;
            while (y >= B->ys[by + 1]) by++;
            for (int bx = 0; bx < B->nbx; bx++) {
                const int32_t *c = B->coef[by][bx];
                int32_t c1 = c[0], c2 = D->ncur > 1 ? c[1] : 0, c3 = D->ncur > 2 ? c[2] : 0;
                for (int x = B->xs[bx]; x < B->xs[bx + 1]; x++) {
                    int n = N[x];
                    int32_t s = B->part[x] + c1 * (vr[x - 1] - n) + c2 * (vr[x - 2] - n) + c3 * (vr[x - 3] - n);
                    int pred = n + (s >> QC);
                    pred = pred < 0 ? 0 : pred > maxv ? maxv : pred;
                    int32_t A = B->apart[x] + wW * abs(rr[x - 1]) + wWW * abs(rr[x - 2]) + wL * nsq(pred, B->noff[p]);
                    int ctx = mkcf(A, rr[x - 1], rN[x]);
                    int sctx = (sgn3(rr[x - 1]) + 1) * 3 + sgn3(rN[x]) + 1;
                    int ev;
                    if (E) { ev = vr[x] - pred; put_res(E, M, ctx, sctx, ev); }
                    else { ev = get_res(R, M, ctx, sctx); vr[x] = (int16_t)(pred + ev); }
                    rr[x] = (int16_t)ev;
                }
            }
        }
        QT(7);
        row_done(B, v, y);
        row_done(B, r, y);
    }
    pad_full16(B, v);
    pad_full16(B, r);
    if (p < 3) make_m3(B, p);
}

#if HIST
static uint64_t g_hglob[4][64 * 128], g_sglob[4][18];   /* v8 : comptes par plan sur toute l'image (modele statique global) */
static double g_hist[64][4][4];
#endif
#if ROWSTAT
static double g_row[64][4][3];
#endif
/* Encodeur rapide : les residus r[p] (enc_residuals, marges finales) et les valeurs sont connus ; contexte et
 * signe calcules ligne par ligne sans chaine de dependance, puis boucle de codage seule.  Doit reproduire
 * exactement l'etat vu par code_plane au decodage (ligne 0 : marges du haut a zero). */
static void code_plane_enc(band_t *B, const plan_desc *D, int p, renc *E) {
    int pw = B->pw, bh = B->bh;
    int16_t *v = B->v[p], *r = B->r[p];
    pmodel *M = &B->pm;
    const int32_t *w = B->w;
    int32_t wW = w[1 + NAA + 2 * p], wWW = w[2 + NAA + 2 * p], wL = w[3 + NAA + 2 * p];
#if ROWSTAT
    uint8_t *rs_p = E->p, *rs_r = E->rp; double rs1 = 0;
#endif
#if HIST
    uint32_t *HC = calloc(64 * 128, 4), SC[18] = {0};
    uint32_t *HC2 = calloc(64 * 4 * 128, 4);
    int64_t hraw = 0;
    int32_t *AX = malloc(sizeof(int32_t) * pw);
#endif
    uint16_t *cx = malloc((size_t)pw * 3);
    uint8_t *sx = (uint8_t *)(cx + pw);
    /* ligne 0 : marges du haut et de gauche telles que le decodeur les voit (zeros) */
    int16_t *save = malloc((size_t)(PAD * B->S + PAD) * 2);
    memcpy(save, &AT(r, -PAD, -PAD), (size_t)PAD * B->S * 2);
    for (int k = 1; k <= PAD; k++) save[PAD * B->S + k - 1] = AT(r, 0, -k);
    memset(&AT(r, -PAD, -PAD), 0, (size_t)PAD * B->S * 2);
    for (int k = 1; k <= PAD; k++) AT(r, 0, -k) = 0;
    for (int y = 0; y < bh; y++) {
        act_part(B, D, p, y);
        const int16_t *vr = &AT(v, y, 0), *rr = &AT(r, y, 0), *rN = &AT(r, y - 1, 0);
        const int32_t *ap = B->apart;
        for (int x = 0; x < pw; x++) {
            int pred = vr[x] - rr[x];
            int32_t A = ap[x] + wW * abs(rr[x - 1]) + wWW * abs(rr[x - 2]) + wL * nsq(pred, B->noff[p]);
            cx[x] = (uint16_t)mkcf(A, rr[x - 1], rN[x]);
#if HIST
            {
                int ex = 0;
#if HX == 1
                if (A >= 16) { int bq = 31 - __builtin_clz((uint32_t)A); ex = (A >> (bq - 4)) & 3; }
#elif HX == 2
                int32_t Lc = 2048 * (abs(rr[x - 1]) + abs(rN[x]));
                ex = 2 * Lc < A ? 0 : Lc < A ? 1 : Lc < 2 * A ? 2 : 3;
#elif HX == 3
                ex = (rr[x - 1] >= 0) + 2 * (rN[x] >= 0);
#elif HX == 4
                if (p) { int32_t Lc = 4096 * abs(AT(B->r[p - 1], y, x)); ex = 2 * Lc < A ? 0 : Lc < A ? 1 : Lc < 2 * A ? 2 : 3; }
#elif HX == 5
                ex = (int)((int64_t)pred * 4 / (B->maxv + 1)); ex = ex < 0 ? 0 : ex > 3 ? 3 : ex;
#elif HX == 6
                int32_t Lc = 4096 * abs(rr[x - 1]);
                ex = 2 * Lc < A ? 0 : Lc < A ? 1 : Lc < 2 * A ? 2 : 3;
#endif
                AX[x] = ex;
            }
#endif
            sx[x] = (uint8_t)((sgn3(rr[x - 1]) + 1) * 3 + sgn3(rN[x]) + 1);
        }
        for (int x = 0; x < pw; x++) put_res(E, M, cx[x], sx[x], rr[x]);
#if HIST
        for (int x = 0; x < pw; x++) {
            int ev = rr[x]; uint32_t u = ev < 0 ? -ev : ev; int bb = bitlen(u);
            int nb = bb - 1, mt = 0, raw = 0;
            if (bb >= 2) { int k = nb < 3 ? nb : 3; mt = (int)((u >> (nb - k)) & ((1u << k) - 1)); raw = nb - k; }
            HC[(cx[x] & 255) * 128 + bb * 8 + mt]++;
            HC2[((cx[x] & 255) * 4 + AX[x]) * 128 + bb * 8 + mt]++;
            hraw += raw;
            if (u) SC[sx[x] * 2 + (ev < 0)]++;
        }
#endif
#if ROWSTAT
        if (y == 0) { rs1 = (double)(E->p - rs_p) + (double)(E->rp - rs_r) + E->csize; }
#endif
        if (y == 0) {
            memcpy(&AT(r, -PAD, -PAD), save, (size_t)PAD * B->S * 2);
            for (int k = 1; k <= PAD; k++) AT(r, 0, -k) = save[PAD * B->S + k - 1];
        }
    }
    free(save); free(cx);
#if ROWSTAT
    { double rs2 = (double)(E->p - rs_p) + (double)(E->rp - rs_r) + E->csize;
      g_row[B->bidx][p][0] += rs1; g_row[B->bidx][p][1] += rs2 - rs1; g_row[B->bidx][p][2] += bh - 1; }
#endif
#if HIST
    {
        double h = 0;
        for (int c = 0; c < 64; c++) {
            double t = 0;
            for (int s = 0; s < 128; s++) t += HC[c * 128 + s];
            for (int s = 0; s < 128; s++) if (HC[c * 128 + s]) h -= HC[c * 128 + s] * log2(HC[c * 128 + s] / t);
        }
        double h2 = 0;
        for (int c = 0; c < 256; c++) {
            double t = 0;
            for (int s = 0; s < 128; s++) t += HC2[c * 128 + s];
            for (int s = 0; s < 128; s++) if (HC2[c * 128 + s]) h2 -= HC2[c * 128 + s] * log2(HC2[c * 128 + s] / t);
        }
        g_hist[B->bidx][p][3] += h2;
        free(HC2); free(AX);
        double hs = 0;
        for (int c = 0; c < 9; c++) {
            double t = SC[2 * c] + SC[2 * c + 1];
            for (int s = 0; s < 2; s++) if (SC[2 * c + s]) hs -= SC[2 * c + s] * log2(SC[2 * c + s] / t);
        }
        g_hist[B->bidx][p][0] += h; g_hist[B->bidx][p][1] += (double)hraw; g_hist[B->bidx][p][2] += hs;
        for (int i = 0; i < 64 * 128; i++) if (HC[i]) __atomic_fetch_add(&g_hglob[p][i], (uint64_t)HC[i], __ATOMIC_RELAXED);
        for (int i = 0; i < 18; i++) if (SC[i]) __atomic_fetch_add(&g_sglob[p][i], (uint64_t)SC[i], __ATOMIC_RELAXED);
        free(HC);
    }
#endif
    pad_full16(B, v);
    pad_full16(B, r);
    if (p < 3) make_m3(B, p);
}

/* ------------------------------------------------------------------ ajustement (encodeur seulement) */
/* resout (A + ridge) x = b, n <= MAXF+..., par LDLt (double, operations de base seulement) */
static int solve_d(int n, const double *A, const double *b, double *x);
static int solve(int n, const int64_t *A, const int64_t *b, double *x) {
    double Ad[MAXF * MAXF], bd[MAXF];
    double tr = 0;
    for (int i = 0; i < n; i++) tr += (double)A[i * n + i];
    double ridge = RIDGE * tr / n + 1.0;
    for (int i = 0; i < n * n; i++) Ad[i] = (double)A[i];
    for (int i = 0; i < n; i++) { Ad[i * n + i] += ridge; bd[i] = (double)b[i]; }
    return solve_d(n, Ad, bd, x);
}
static int solve_d(int n, const double *A, const double *b, double *x) {
    double L[MAXF * MAXF], Dg[MAXF], z[MAXF];
    for (int j = 0; j < n; j++) {
        double d = A[j * n + j];
        for (int k = 0; k < j; k++) d -= L[j * MAXF + k] * L[j * MAXF + k] * Dg[k];
        if (!(d > 1e-9)) return -1;
        Dg[j] = d;
        for (int i = j + 1; i < n; i++) {
            double t = A[i * n + j];
            for (int k = 0; k < j; k++) t -= L[i * MAXF + k] * L[j * MAXF + k] * Dg[k];
            L[i * MAXF + j] = t / d;
        }
    }
    for (int i = 0; i < n; i++) {
        double t = b[i];
        for (int k = 0; k < i; k++) t -= L[i * MAXF + k] * z[k];
        z[i] = t;
    }
    for (int i = n - 1; i >= 0; i--) {
        double t = z[i] / Dg[i];
        for (int k = i + 1; k < n; k++) t -= L[k * MAXF + i] * x[k];
        x[i] = t;
    }
    return 0;
}
static inline int32_t qround(double v, double scale, int32_t lim) {
    double t = v * scale;
    t = t >= 0 ? t + 0.5 : t - 0.5;
    if (t > lim) t = lim;
    if (t < -lim) t = -lim;
    return (int32_t)t;
}

/* marges "finales" du plan courant (etat vu par le decodeur pour les lignes >= 1) */
static void pad_causal_final(band_t *B, int16_t *a) {
    for (int y = 0; y < B->bh; y++) { row_start(B, a, y); row_done(B, a, y); }
    for (int k = 1; k <= PAD; k++) AT(a, 0, -k) = AT(a, 0, 0);
    for (int k = 1; k <= PAD; k++) memcpy(&AT(a, -k, -PAD), &AT(a, 0, -PAD), B->S * 2);
}

/* Gram exact : G[i][j] (j <= i) += sum_k X[i][k] X[j][k], X int16 (|x| <= 16383), m multiple de 16.
 * Arithmetique entiere exacte : meme resultat avec ou sans AVX2 (le flux ne depend pas de -march). */
#ifdef __AVX2__
#include <immintrin.h>
/* accumule 8 sommes int32 (une par voie) de x_i . x_j sur au plus 48 elements, puis elargit en int64 */
#define G_WIDEN(acc, s32) acc = _mm256_add_epi64(_mm256_add_epi64(acc, _mm256_cvtepi32_epi64(_mm256_castsi256_si128(s32))),                                                  _mm256_cvtepi32_epi64(_mm256_extracti128_si256(s32, 1)))
static void gram_rows(const int16_t *X, int rows, int stride, int m, int64_t *G4) {
    for (int i0 = 0; i0 < rows; i0 += 4) {
        int ni = rows - i0 < 4 ? rows - i0 : 4;
        const int16_t *xi[4];
        for (int t = 0; t < 4; t++) xi[t] = X + (size_t)(i0 + (t < ni ? t : 0)) * stride;
        int jmax = i0 + ni - 1;
        for (int j = 0; j <= jmax; j++) {
            const int16_t *xj = X + (size_t)j * stride;
            __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0, a3 = a0;
            for (int k = 0; k < m; k += 48) {
                __m256i s0 = _mm256_setzero_si256(), s1 = s0, s2 = s0, s3 = s0;
                int ke = k + 48 < m ? k + 48 : m;
                for (int kk = k; kk < ke; kk += 16) {
                    __m256i vj = _mm256_loadu_si256((const __m256i *)(xj + kk));
                    s0 = _mm256_add_epi32(s0, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)(xi[0] + kk)), vj));
                    s1 = _mm256_add_epi32(s1, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)(xi[1] + kk)), vj));
                    s2 = _mm256_add_epi32(s2, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)(xi[2] + kk)), vj));
                    s3 = _mm256_add_epi32(s3, _mm256_madd_epi16(_mm256_loadu_si256((const __m256i *)(xi[3] + kk)), vj));
                }
                G_WIDEN(a0, s0); G_WIDEN(a1, s1); G_WIDEN(a2, s2); G_WIDEN(a3, s3);
            }
            __m256i *acc[4] = {&a0, &a1, &a2, &a3};
            for (int t = 0; t < ni; t++) {
                int i = i0 + t;
                if (j > i) continue;
                __m256i *g = (__m256i *)(G4 + ((size_t)i * rows + j) * 4);
                _mm256_storeu_si256(g, _mm256_add_epi64(_mm256_loadu_si256(g), *acc[t]));
            }
        }
    }
}
#else
static void gram_rows(const int16_t *X, int rows, int stride, int m, int64_t *G4) {
    for (int i = 0; i < rows; i++)
        for (int j = 0; j <= i; j++) {
            int64_t t = 0;
            for (int k = 0; k < m; k++) t += (int32_t)X[(size_t)i * stride + k] * X[(size_t)j * stride + k];
            G4[((size_t)i * rows + j) * 4] += t;
        }
}
#endif
static void fit_row0(band_t *B, const plan_desc *D, int p) {
    int n = D->na0, pw = B->pw;
    int64_t A[MAXF * MAXF], b[MAXF];
    memset(A, 0, sizeof(int64_t) * n * n); memset(b, 0, sizeof(int64_t) * n);
    const int16_t *vr = &AT(B->v[p], 0, 0);
    int32_t d[MAXF];
    for (int x = 3; x < pw; x++) {
        int W = vr[x - 1];
        d[0] = vr[x - 2] - W; d[1] = vr[x - 3] - W;
        for (int k = 2; k < n; k++) { const feat *f = &D->a0[k]; d[k] = AT(B->v[f->q], f->dy, x + f->dx) - W; }
        int32_t t = vr[x] - W;
        for (int i = 0; i < n; i++) {
            for (int j = 0; j <= i; j++) A[i * n + j] += (int64_t)d[i] * d[j];
            b[i] += (int64_t)d[i] * t;
        }
    }
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) A[i * n + j] = A[j * n + i];
    double x[MAXF];
    if (pw < 8 * n || solve(n, A, b, x)) memset(B->c0, 0, sizeof B->c0);
    else for (int i = 0; i < n; i++) B->c0[i] = qround(x[i], (1 << QC) >> CQS, (1 << 16) >> CQS) << CQS;
}
#if CLSEST
static double g_est[64][4][3];      /* [bande][plan] : bits approx. 1 classe, 2 classes, nb echantillons */
static inline int cls_dir(band_t *B, int p, int y, int x, int mode) {
    int dh, dv;
    if (p == 0) {
        const int16_t *c = &AT(B->v[0], y, 0), *n1 = &AT(B->v[0], y - 1, 0), *n2 = &AT(B->v[0], y - 2, 0);
        dh = abs(c[x - 1] - c[x - 2]) + abs(n1[x] - n1[x - 1]) + abs(n1[x] - n1[x + 1]);
        dv = abs(c[x - 1] - n1[x - 1]) + abs(n1[x] - n2[x]) + abs(n1[x + 1] - n2[x + 1]);
    } else {
        const int16_t *a = &AT(B->v[0], y - 1, 0), *c = &AT(B->v[0], y, 0), *d = &AT(B->v[0], y + 1, 0);
        dh = abs(c[x - 1] - c[x + 1]) + abs(a[x - 1] - a[x + 1]) + abs(d[x - 1] - d[x + 1]);
        dv = abs(a[x] - d[x]) + abs(a[x - 1] - d[x - 1]) + abs(a[x + 1] - d[x + 1]);
    }
    if (mode == 1) return dh > dv;
    return dh + dv;
}
static void gram_get(int n, const int64_t *G4, int64_t *A, int64_t *bb, double *yy) {
    for (int i = 0; i <= n; i++)
        for (int j = 0; j <= i; j++) {
            const int64_t *g = G4 + ((size_t)i * (n + 1) + j) * 4;
            int64_t t = g[0] + g[1] + g[2] + g[3];
            if (i < n) A[i * n + j] = A[j * n + i] = t; else if (j < n) bb[j] = t; else *yy = (double)t;
        }
}
/* SSE sur le sous-ensemble (Gram Gs) du predicteur x */
static double sse_sub(int n, const int64_t *Gs, const double *x) {
    int64_t A[MAXF * MAXF], bb[MAXF]; double yy;
    gram_get(n, Gs, A, bb, &yy);
    double s = yy;
    for (int i = 0; i < n; i++) {
        s -= 2 * x[i] * (double)bb[i];
        for (int j = 0; j < n; j++) s += x[i] * x[j] * (double)A[i * n + j];
    }
    return s > 1 ? s : 1;
}
static void solve_g(int n, const int64_t *G4, double *x) {
    int64_t A[MAXF * MAXF], bb[MAXF]; double yy;
    gram_get(n, G4, A, bb, &yy);
    if (solve(n, A, bb, x)) memset(x, 0, sizeof(double) * n);
}
static double sse_of(int n, const int64_t *G4, int stride_n1, double *bits_side) {
    /* G4 : Gram (n+1) avec cible en derniere ligne ; retourne SSE apres MC */
    int64_t A[MAXF * MAXF], bb[MAXF];
    int n1 = stride_n1;
    for (int i = 0; i <= n; i++)
        for (int j = 0; j <= i; j++) {
            const int64_t *g = G4 + ((size_t)i * n1 + j) * 4;
            int64_t t = g[0] + g[1] + g[2] + g[3];
            if (i < n) A[i * n + j] = A[j * n + i] = t; else bb[j] = t;
        }
    const int64_t *g = G4 + ((size_t)n * n1 + n) * 4;
    double yy = (double)(g[0] + g[1] + g[2] + g[3]);
    double x[MAXF + 4];
    (void)bits_side;
    if (solve(n, A, bb, x)) return yy;
    double s = yy;
    for (int i = 0; i < n; i++) s -= x[i] * (double)bb[i];
    return s > 1 ? s : 1;
}
#endif
/* gg (v8) : Gram des blocs du plan calcules par la carte graphique (np = (n+1)(n+2)/2 entiers par bloc, couples
 * (i, j <= i) dans l'ordre i(i+1)/2 + j) ; le premier bloc est toujours recalcule ici et compare (*gbad = 1 si ecart) */
static volatile int g_gpu_bad = 0;
int v4_gpu = 0;               /* v8 : 1 = Gram des MC sur la carte graphique si disponible (A2_GPU) */
static void fit_pred(band_t *B, const plan_desc *D, int p, const int64_t *gg) {
    int n = D->ncur + D->na;
    int npairs = (n + 1) * (n + 2) / 2;
    int16_t *v = B->v[p];
    int nblk = B->nby * B->nbx;
    int64_t *AA = calloc((size_t)nblk * n * n, sizeof(int64_t)), *bb = calloc((size_t)nblk * n, sizeof(int64_t));
    int *cn = calloc(nblk, sizeof(int));
    int MW = ((BW * 3 / 2 + 16) + 15) & ~15;          /* largeur max d'un bloc, multiple de 16 */
    int XRS = MW * KROWS;
    int16_t *XR = malloc(sizeof(int16_t) * (n + 1) * XRS);
    int64_t *G4 = malloc(sizeof(int64_t) * 4 * (n + 1) * (n + 1));
#if CLSEST
    int64_t *G4a = malloc(sizeof(int64_t) * 4 * (n + 1) * (n + 1)), *G4b = malloc(sizeof(int64_t) * 4 * (n + 1) * (n + 1));
    int16_t *XA = malloc(sizeof(int16_t) * (n + 1) * XRS), *XB = malloc(sizeof(int16_t) * (n + 1) * XRS);
    uint8_t *MK = malloc(XRS);
#endif
    for (int by = 0; by < B->nby; by++)
        for (int bx = 0; bx < B->nbx; bx++) {
            int64_t *A = AA + (size_t)(by * B->nbx + bx) * n * n, *b = bb + (size_t)(by * B->nbx + bx) * n;
            int y0 = B->ys[by] < 1 ? 1 : B->ys[by], y1 = B->ys[by + 1];
            int x0 = B->xs[bx], x1 = B->xs[bx + 1];
            int cnt = 0;
            int m = x1 - x0, m16 = (m + 15) & ~15;
            if (m16 > MW) m16 = MW, m = m < MW ? m : MW;
            const int64_t *gb = gg ? gg + (size_t)(by * B->nbx + bx) * npairs : NULL;
            if (gb && (by || bx)) {
                for (int i = 0; i <= n; i++)
                    for (int j = 0; j <= i; j++) {
                        int64_t t = gb[i * (i + 1) / 2 + j];
                        if (i < n) A[i * n + j] = A[j * n + i] = t; else if (j < n) b[j] = t;
                    }
                cn[by * B->nbx + bx] = y1 > y0 ? (y1 - y0) * m : 0;
                continue;
            }
            memset(G4, 0, sizeof(int64_t) * 4 * (n + 1) * (n + 1));
            int kr = 0;
#if CLSEST
            memset(G4a, 0, sizeof(int64_t) * 4 * (n + 1) * (n + 1));
            memset(G4b, 0, sizeof(int64_t) * 4 * (n + 1) * (n + 1));
            int64_t thr = 0, ncnt = 0, n1c = 0;
            if (CLSEST == 2) {
                for (int y = y0; y < y1; y++) for (int x = x0; x < x0 + m; x++) { thr += cls_dir(B, p, y, x, 2); ncnt++; }
                thr = ncnt ? thr / ncnt : 0;
            }
#endif
            for (int y = y0 + (FITSUB > 1 ? (by & 1) : 0); y < y1; y += FITSUB) {
                const int16_t *N = &AT(v, y - 1, 0), *cur = &AT(v, y, 0);
                /* KROWS lignes de caracteristiques mises bout a bout, puis produits scalaires exacts */
                for (int k = 0; k <= n; k++) {
                    const int16_t *src;
                    int16_t *o = XR + (size_t)k * XRS + kr * m16;
                    if (k < D->ncur) src = cur - (k + 1);
                    else if (k < n) {
                        const feat *f = &D->a[k - D->ncur];
                        if (f->res >= 2) {
                            const int16_t *gs, *gn;
                            if (f->res == 2) { gs = &AT(B->gd[f->q], y + f->dy, f->dx); gn = &AT(B->gd[f->q], y - 1, 0); }
                            else { gs = &AT(B->gc[f->q - 2][f->res - 3], y + f->dy, f->dx); gn = &AT(B->gc[f->q - 2][f->res - 3], y - 1, 0); }
                            for (int x = x0; x < x0 + m; x++) { int t = gs[x] - gn[x]; o[x - x0] = (int16_t)(t > 16383 ? 16383 : t < -16383 ? -16383 : t); }
                            for (int x = m; x < m16; x++) o[x] = 0;
                            continue;
                        }
                        if (f->res) {
                            src = &AT(B->r[f->q], y + f->dy, f->dx);
                            for (int x = x0; x < x0 + m; x++) { int t = src[x]; o[x - x0] = (int16_t)(t > 16383 ? 16383 : t < -16383 ? -16383 : t); }
                            for (int x = m; x < m16; x++) o[x] = 0;
                            continue;
                        }
                        src = &AT(B->v[f->q], y + f->dy, f->dx);
                    }
                    else src = cur;
                    for (int x = x0; x < x0 + m; x++) {
                        int t = src[x] - N[x];
                        o[x - x0] = (int16_t)(t > 16383 ? 16383 : t < -16383 ? -16383 : t);
                    }
                    for (int x = m; x < m16; x++) o[x] = 0;
                }
                cnt += m;
#if CLSEST
                for (int x = x0; x < x0 + m16; x++) {
                    int c = x < x0 + m ? (CLSEST == 1 ? cls_dir(B, p, y, x, 1) : cls_dir(B, p, y, x, 2) > thr) : 0;
                    MK[kr * m16 + x - x0] = (uint8_t)c;
                    n1c += c && x < x0 + m;
                }
#endif
                if (++kr == KROWS || y + FITSUB >= y1) {
                    gram_rows(XR, n + 1, XRS, kr * m16, G4);
#if CLSEST
                    for (int k = 0; k <= n; k++)
                        for (int i = 0; i < kr * m16; i++) {
                            int16_t t = XR[(size_t)k * XRS + i];
                            XA[(size_t)k * XRS + i] = MK[i] ? 0 : t;
                            XB[(size_t)k * XRS + i] = MK[i] ? t : 0;
                        }
                    gram_rows(XA, n + 1, XRS, kr * m16, G4a);
                    gram_rows(XB, n + 1, XRS, kr * m16, G4b);
#endif
                    kr = 0;
                }
            }
            for (int i = 0; i <= n; i++)
                for (int j = 0; j <= i; j++) {
                    const int64_t *g = G4 + ((size_t)i * (n + 1) + j) * 4;
                    int64_t t = g[0] + g[1] + g[2] + g[3];
                    if (i < n) A[i * n + j] = A[j * n + i] = t; else if (j < n) b[j] = t;   /* v8 : j == n (somme des carres de la cible) debordait de bb */
                    if (gb && gb[i * (i + 1) / 2 + j] != t) { g_gpu_bad = 1; gg = NULL; }
                }
            if (gb && cnt != (y1 > y0 ? (y1 - y0) * m : 0)) { g_gpu_bad = 1; gg = NULL; }
            cn[by * B->nbx + bx] = cnt;
#if CLSEST
            if (cnt > 8 * n && n1c > 4 * n && cnt - n1c > 4 * n) {
                double sa = sse_of(n, G4a, n + 1, NULL), sb = sse_of(n, G4b, n + 1, NULL);
                double na = (double)(cnt - n1c), nbb = (double)n1c;
                double xf[MAXF + 4];
                solve_g(n, G4, xf);
                double s1a = sse_sub(n, G4a, xf), s1b = sse_sub(n, G4b, xf);
                g_est[B->bidx][p][0] += 0.5 * na * log2(s1a / na) + 0.5 * nbb * log2(s1b / nbb);
                g_est[B->bidx][p][1] += 0.5 * na * log2(sa / na) + 0.5 * nbb * log2(sb / nbb);
                g_est[B->bidx][p][2] += n;     /* coefficients en plus */
            }
#endif
        }
    for (int by = 0; by < B->nby; by++)
        for (int bx = 0; bx < B->nbx; bx++) {
            int k = by * B->nbx + bx;
            int64_t *A = AA + (size_t)k * n * n, *b = bb + (size_t)k * n;
            int32_t *c = B->coef[by][bx];
            double x[MAXF + 4];
            int bad = cn[k] < 4 * n || solve(n, A, b, x);
            if (bad) {
                /* repli : coefficients du bloc precedent (ou W pur) */
                if (bx > 0) memcpy(c, B->coef[by][bx - 1], sizeof(int32_t) * n);
                else if (by > 0) memcpy(c, B->coef[by - 1][0], sizeof(int32_t) * n);
                else { memset(c, 0, sizeof(int32_t) * n); c[0] = 1 << QC; }
            } else {
                for (int i = 0; i < n; i++) c[i] = qround(x[i], (1 << QC) >> CQS, (1 << 16) >> CQS) << CQS;
            }
        }
    free(AA); free(bb); free(cn); free(XR); free(G4);
}

/* residus du plan p (lignes >= 1 avec les coefficients quantifies, ligne 0 par la regle simple) -> r[p] */
static void enc_residuals(band_t *B, const plan_desc *D, int p) {
    int pw = B->pw, bh = B->bh, maxv = B->maxv;
    int16_t *v = B->v[p], *r = B->r[p];
    const int16_t *vr0 = &AT(v, 0, 0);
    for (int x = 0; x < pw; x++) AT(r, 0, x) = (int16_t)(vr0[x] - row0_pred(B, D, p, x, vr0));
    for (int y = 1; y < bh; y++) {
        pred_part(B, D, p, y);
        const int16_t *N = &AT(v, y - 1, 0), *vr = &AT(v, y, 0);
        int by = 0;
        while (y >= B->ys[by + 1]) by++;
        for (int bx = 0; bx < B->nbx; bx++) {
            const int32_t *c = B->coef[by][bx];
            int32_t c1 = c[0], c2 = D->ncur > 1 ? c[1] : 0, c3 = D->ncur > 2 ? c[2] : 0;
            for (int x = B->xs[bx]; x < B->xs[bx + 1]; x++) {
                int n = N[x];
                int32_t s = B->part[x] + c1 * (vr[x - 1] - n) + c2 * (vr[x - 2] - n) + c3 * (vr[x - 3] - n);
                int pred = n + (s >> QC);
                pred = pred < 0 ? 0 : pred > maxv ? maxv : pred;
                AT(r, y, x) = (int16_t)(vr[x] - pred);
            }
        }
    }
    pad_causal_final(B, r);
}

/* (DERIVATIONS.md, section 2) : modele de bruit du capteur sigma^2(v) = g (v - o), o = noir - sigma_r^2 / g.
 * o est choisi parmi des candidats autour d'un bas percentile b0 des valeurs du plan : celui qui minimise l'erreur
 * quadratique de |e| ~ a + b sqrt(16 (pred - o)) (MC a deux parametres, lignes sous-echantillonnees). */
#ifndef NOFFC
#define NOFFC 0
#endif
static void choose_noff(band_t *B, int p) {
    B->noff[p] = 0;
    if (!NOFFC) return;
    int pw = B->pw, bh = B->bh, maxv = B->maxv;
    const int16_t *v = B->v[p], *r = B->r[p];
    uint32_t *h = calloc((size_t)maxv + 2, 4);
    if (!h) return;
    int64_t tot = 0;
    for (int y = 1; y < bh; y += 4) { const int16_t *vr = &AT(v, y, 0); for (int x = 0; x < pw; x++) { int t = vr[x]; t = t < 0 ? 0 : t > maxv ? maxv : t; h[t]++; tot++; } }
    int64_t acc = 0, lim = tot / 200;
    int b0 = 0;
    while (b0 < maxv && acc + h[b0] <= lim) acc += h[b0++];
    free(h);
    static const int DC[] = {-160, -112, -80, -56, -40, -28, -18, -10, -4, 0, 6, 14, 24, 36};
    enum { NC = sizeof DC / sizeof DC[0] + 1 };
    int oc[NC];
    for (int j = 0; j < NC - 1; j++) oc[j] = b0 + DC[j];
    oc[NC - 1] = 0;
    double S1[NC] = {0}, S2[NC] = {0}, SE[NC] = {0}, n = 0, E1 = 0, E2 = 0;
    for (int y = 1; y < bh; y += 2) {
        const int16_t *vr = &AT(v, y, 0), *rr = &AT(r, y, 0);
        int64_t s1[NC] = {0}, s2[NC] = {0}, se[NC] = {0}, e1 = 0, e2 = 0;
        for (int x = 0; x < pw; x++) {
            int pr = vr[x] - rr[x], ae = abs(rr[x]);
            ae = ae > 16383 ? 16383 : ae;
            e1 += ae; e2 += (int64_t)ae * ae;
            for (int j = 0; j < NC; j++) { int t = nsq(pr, oc[j]); s1[j] += t; s2[j] += (int64_t)t * t; se[j] += (int64_t)t * ae; }
        }
        n += pw; E1 += (double)e1; E2 += (double)e2;
        for (int j = 0; j < NC; j++) { S1[j] += (double)s1[j]; S2[j] += (double)s2[j]; SE[j] += (double)se[j]; }
    }
    double best = 0; int bj = NC - 1;
    for (int j = 0; j < NC; j++) {
        double det = n * S2[j] - S1[j] * S1[j];
        if (det <= 1e-9 * n * S2[j] || det <= 0) continue;
        /* gain de la regression = [E1 SE] M^-1 [E1 SE]^T, M = [[n S1][S1 S2]] */
        double g = (S2[j] * E1 * E1 - 2 * S1[j] * E1 * SE[j] + n * SE[j] * SE[j]) / det;
        if (g > best) { best = g; bj = j; }
    }
    (void)E2;
    B->noff[p] = oc[bj];
}
static void fit_act(band_t *B, const plan_desc *D, int p) {
    int nw = D->nw, R = nw + 1;
    int16_t *r = B->r[p], *v = B->v[p];
    int pw = B->pw, m = (pw + 15) & ~15, cnt = 0;
    choose_noff(B, p);
    int16_t *XR = calloc((size_t)R * m, sizeof(int16_t));
    int64_t *G4 = calloc((size_t)R * R * 4, sizeof(int64_t));
    for (int y = 1; y < B->bh; y += FITA) {
        int k = 0;
        int16_t *o;
        o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = 16;
        for (int a = 0; a < NAA; a++) {
            const int16_t *ra = &AT(r, y + AOFF[a][0], AOFF[a][1]);
            o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(ra[x]));
        }
        for (int q = 0; q < p; q++) {
            const int16_t *rq = &AT(B->r[q], y, 0);
            const int32_t *mq = &AT(B->m3[q], y, 0);
            o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(rq[x]));
            o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(mq[x] >> 3);
        }
        const int16_t *rr = &AT(r, y, 0), *vr = &AT(v, y, 0);
        o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(rr[x - 1]));
        o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(rr[x - 2]));
        o = XR + (size_t)(k++) * m;
        for (int x = 0; x < pw; x++) { int pr = vr[x] - rr[x]; o[x] = (int16_t)nsq(pr, B->noff[p]); }
        if (nw > 4 + NAA + 2 * p) {
            const int16_t *g0 = &AT(B->gd[p], y, 0), *gu = &AT(B->gd[p], y - 1, 0), *gd = &AT(B->gd[p], y + 1, 0);
            o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(g0[x + 1] - g0[x - 1]) + abs(gd[x] - gu[x]));
        }
        o = XR + (size_t)(k++) * m; for (int x = 0; x < pw; x++) o[x] = c16(abs(rr[x]));
        gram_rows(XR, R, m, m, G4);
        cnt += pw;
    }
    int64_t A[MAXW * MAXW], b[MAXW];
    for (int i = 0; i < R; i++)
        for (int j = 0; j <= i; j++) {
            const int64_t *g = G4 + ((size_t)i * R + j) * 4;
            int64_t t = g[0] + g[1] + g[2] + g[3];
            if (i < nw) A[i * nw + j] = A[j * nw + i] = t; else if (j < nw) b[j] = t;
        }
    free(XR); free(G4);
    double x[MAXW];
    /* ordre des poids dans B->w : const, voisins causaux (NAA), (|e_q|, M3_q) par q < p, W, WW, L */
    if (cnt < 4 * nw || solve(nw, A, b, x)) {
        memset(B->w, 0, sizeof B->w);
        B->w[0] = 4096; B->w[1] = 2048; B->w[1 + NAA + 2 * p] = 2048;
    } else {
        for (int q = 0; q < p; q++) x[2 + NAA + 2 * q] /= 8;   /* la caracteristique M3 etait divisee par 8 */
        for (int i = 0; i < nw; i++) B->w[i] = qround(x[i], 4096, 1 << 20);
    }
}

/* ------------------------------------------------------------------ information annexe */
static void side_io(band_t *B, const plan_desc *D, int p, renc *E, rdec *R, imodel *im) {
    int n = D->ncur + D->na;
    if (NOFFC) { if (E) enc_int(E, &im[0], B->noff[p]); else B->noff[p] = dec_int(R, &im[0]); }
    for (int i = 0; i < D->nw; i++) {
        if (E) enc_int(E, &im[0], B->w[i]); else B->w[i] = dec_int(R, &im[0]);
    }
    if (ROW0LS)
        for (int i = 0; i < D->na0; i++) {
            if (E) enc_int(E, &im[4], B->c0[i] >> CQS); else B->c0[i] = dec_int(R, &im[4]) << CQS;
        }
    for (int by = 0; by < B->nby; by++)
        for (int bx = 0; bx < B->nbx; bx++) {
            int32_t *c = B->coef[by][bx];
            const int32_t *ref = bx > 0 ? B->coef[by][bx - 1] : by > 0 ? B->coef[by - 1][0] : NULL;
            for (int k = 0; k < n; k++) {
                int32_t pr = ref ? ref[k] : 0;
                int ci = SIDEK ? 5 + k : 1 + (k < 3 ? k : 3);
                if (E) enc_int(E, &im[ci], (c[k] - pr) >> CQS); else c[k] = pr + (dec_int(R, &im[ci]) << CQS);
            }
        }
}

/* ------------------------------------------------------------------ bande : encodage / decodage */
typedef struct {
    const uint16_t *canvas;      /* encodage : entree ; decodage : sortie */
    uint16_t *canvas_out;
    int64_t yoff;                /* decodage : ligne du canevas correspondant a canvas_out[0] */
    int verif;                   /* encodage : chaque bande est redecodee et comparee */
    volatile long bad;
    const uint16_t *inv_v;
    int64_t stride;
    int W, H, pw, ph, nb, maxv;
    int ordre[4];
    const uint16_t *map;         /* valeur -> indice (encodage) */
    const uint16_t *inv;         /* indice -> valeur (decodage) */
    uint8_t **bufs;
    int64_t *lens;
    const uint8_t *in;
    volatile long next;
    int64_t stats[8];
    double tb[64][4];            /* trace : debut, fin encodage, fin verif, fil */
    const v4_guide *guide;       /* v7 : apercu (NULL : sans) */
    struct live_s *live;         /* verification en flux decale (PIPE) : etat publie par l'encodeur de chaque bande */
    volatile long vnext;
} job_t;
/* v6 PIPE : l'encodeur d'une bande publie, apres chaque plan, la longueur des octets definitifs de ses deux flux ;
 * un fil verificateur decode la bande en suivant l'encodeur avec un plan de retard (vraie redecompression, avec le
 * decodeur de l'unpack, comparee au canevas d'origine).  Lecture au-dela des octets publies = 0 -> ecart -> echec
 * de la verification (jamais d'acceptation a tort). */
typedef struct live_s { int prog; uint8_t *rc, *raw; size_t rcn, rawn; } live_t;
static inline void live_pub(live_t *L, size_t rcn, size_t rawn, int prog) {
    __atomic_store_n(&L->rcn, rcn, __ATOMIC_RELAXED);
    __atomic_store_n(&L->rawn, rawn, __ATOMIC_RELAXED);
    __atomic_store_n(&L->prog, prog, __ATOMIC_RELEASE);
}
static inline void a2_yield(void) {
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}
static int live_wait(live_t *L, int need) {
    int pr;
    while ((pr = __atomic_load_n(&L->prog, __ATOMIC_ACQUIRE)) < need && pr >= 0) a2_yield();
    return pr;
}

#ifdef _WIN32
#define STAT_ADD(J, i, v) InterlockedExchangeAdd64((volatile LONG64 *)&(J)->stats[i], (v))
#else
#define STAT_ADD(J, i, v) __sync_fetch_and_add(&(J)->stats[i], (v))
#endif
static int64_t g_stats[8];
EXPORT void v4_stats(int64_t *o) { memcpy(o, g_stats, sizeof g_stats); }
#ifdef PROF
#define PT(i) do { uint64_t t_ = __rdtsc(); if (i) InterlockedExchangeAdd64((volatile LONG64 *)&g_prof[i], (int64_t)(t_ - t_prev)); t_prev = t_; } while (0)
#else
#define PT(i) (void)0
#endif
/* v7 : lignes de luminance de l'apercu couvrant la bande (marges comprises) */
static int guide_band(job_t *J, band_t *B, int y0) {
    const v4_guide *G = J->guide;
    int ya = 2 * (y0 - PAD) - G->offy, yb = 2 * (y0 + B->bh + PAD - 1) + 1 - G->offy;
    ya = ya < 0 ? 0 : ya >= G->h ? G->h - 1 : ya;
    yb = yb < 0 ? 0 : yb >= G->h ? G->h - 1 : yb;
    size_t need = (size_t)(yb - ya + 1) * G->w;
    if (need > B->gcap) {
        free(B->grow); free(B->gcrow[0]); free(B->gcrow[1]);
        B->grow = malloc(need * 2);
        B->gcrow[0] = GCH ? malloc(need * 2) : NULL; B->gcrow[1] = GCH ? malloc(need * 2) : NULL;
        B->gcap = B->grow && (!GCH || (B->gcrow[0] && B->gcrow[1])) ? need : 0;
        if (!B->gcap) return -2;
    }
    B->gya = ya; B->gyb = yb;
    if (G->rows(G->ctx, 0, ya, yb + 1, B->grow)) return -3;
    if (GCH && G->nc == 3)
        for (int c = 0; c < 2; c++) if (G->rows(G->ctx, 1 + c, ya, yb + 1, B->gcrow[c])) return -3;
    return 0;
}
static inline const int16_t *grow_at(const job_t *J, const band_t *B, int Y) {
    Y = Y < B->gya ? B->gya : Y > B->gyb ? B->gyb : Y;
    return B->grow + (size_t)(Y - B->gya) * J->guide->w;
}
/* courbe apercu -> plan, par bande et par plan : 65 noeuds K[k] (Y8 = 32 k), moyenne des valeurs du plan par tranche
 * (encodeur), transmise ; interpolation lineaire entiere -> table 2048 entrees */
#define GKN 65
static void glut_build(const int32_t *K, int32_t *lut) {
    for (int v = 0; v < 2048; v++) { int k = v >> 5, t = v & 31; lut[v] = (K[k] * (32 - t) + K[k + 1] * t + 16) >> 5; }
}
static void glut_fit(const job_t *J, const band_t *B, int p, int y0, int32_t *K) {
    const v4_guide *G = J->guide;
    int64_t s[GKN] = {0}, c[GKN] = {0};
    int k = J->ordre[p], oy = k >> 1, ox = k & 1;
    for (int y = 0; y < B->bh; y++) {
        const int16_t *src = grow_at(J, B, 2 * (y0 + y) + oy - G->offy);
        const int16_t *vr = &AT(B->v[p], y, 0);
        for (int x = 0; x < B->pw; x++) {
            int X = 2 * x + ox - G->offx;
            X = X < 0 ? 0 : X >= G->w ? G->w - 1 : X;
            int v = src[X];
            v = v < 0 ? 0 : v > 2047 ? 2047 : v;
            int kk = (v + 16) >> 5;
            s[kk] += vr[x]; c[kk]++;
        }
    }
    int last = -1;
    for (int i = 0; i < GKN; i++) {
        if (c[i] >= 8) {
            K[i] = (int32_t)((s[i] + c[i] / 2) / c[i]);
            if (last < 0) for (int j = 0; j < i; j++) K[j] = K[i];
            else for (int j = last + 1; j < i; j++) K[j] = (int32_t)(K[last] + (int64_t)(K[i] - K[last]) * (j - last) / (i - last));
            last = i;
        }
    }
    if (last < 0) for (int i = 0; i < GKN; i++) K[i] = 0;
    else for (int j = last + 1; j < GKN; j++) K[j] = K[last];
}
static void guide_plane(job_t *J, band_t *B, int p, int y0, const int32_t *K) {
    const v4_guide *G = J->guide;
    int32_t lut[2048];
    if (GLIN == 2) glut_build(K, lut);
    else for (int v = 0; v < 2048; v++) lut[v] = GLIN ? (v * v) >> 8 : v;
    int pw = B->pw, bh = B->bh;
    int k = J->ordre[p], oy = k >> 1, ox = k & 1;
    for (int y = -PAD; y < bh + PAD; y++) {
        const int16_t *src = grow_at(J, B, 2 * (y0 + y) + oy - G->offy);
        int16_t *o = &AT(B->gd[p], y, 0);
        for (int x = -PAD; x < pw + PAD; x++) {
            int X = 2 * x + ox - G->offx;
            X = X < 0 ? 0 : X >= G->w ? G->w - 1 : X;
            int v = src[X];
            v = v < 0 ? 0 : v > 2047 ? 2047 : v;
            o[x] = (int16_t)lut[v];
        }
    }
    if (GCH && p >= 2 && G->nc == 3)
        for (int c = 0; c < 2; c++)
            for (int y = -PAD; y < bh + PAD; y++) {
                int Y = 2 * (y0 + y) + oy - G->offy;
                Y = Y < B->gya ? B->gya : Y > B->gyb ? B->gyb : Y;
                const int16_t *src = B->gcrow[c] + (size_t)(Y - B->gya) * G->w;
                int16_t *o = &AT(B->gc[p - 2][c], y, 0);
                for (int x = -PAD; x < pw + PAD; x++) {
                    int X = 2 * x + ox - G->offx;
                    X = X < 0 ? 0 : X >= G->w ? G->w - 1 : X;
                    o[x] = src[X];
                }
            }
}
static void knots_io(int32_t *K, renc *E, rdec *R, imodel *m) {
    for (int i = 0; i < GKN; i++) {
        int32_t pr = i ? K[i - 1] : 0;
        if (E) enc_int(E, m, K[i] - pr); else K[i] = pr + dec_int(R, m);
        if (K[i] < 0) K[i] = 0;
        if (K[i] > 32767) K[i] = 32767;
    }
}

/* v8 : prepare et lance le calcul des Gram d'une bande sur la carte ; NULL si impossible (calcul sur processeur) */
static int64_t *gpu_band(job_t *J, band_t *B, size_t *goff, int pfrom) {
    int pw = B->pw, bh = B->bh, S = B->S, gsz = (bh + 2 * PAD) * S;
    int MW = ((BW * 3 / 2 + 16) + 15) & ~15;
    const int CH = 2048;                       /* pixels par groupe de la carte */
    int32_t *ft = calloc(4 * 128, 4);
    int cap = 4 * B->nby * B->nbx * (BW * 3 / 2 * (B->bh + 1) / CH + 2), ng = 0;
    int32_t *blk = malloc(sizeof(int32_t) * 8 * cap);
    int16_t *V = malloc((size_t)4 * pw * bh * 2), *GD = calloc((size_t)4 * gsz, 2);
    int64_t *out = NULL;
    size_t tot = 0;
    int ok = ft && blk && V && GD;
    for (int p = 0; ok && p < 4; p++) {
        plan_desc D;
        make_desc(p, &D, J->guide ? (J->guide->nc == 3 ? 2 : 1) : 0);
        int n = D.ncur + D.na;
        if (n + 1 > 100) { ok = 0; break; }
        ft[p * 128] = n;
        for (int k = 0; k < n; k++) {
            int ty, q, dy, dx;
            if (k < D.ncur) { ty = 0; q = p; dy = 0; dx = -(k + 1); }
            else {
                const feat *f = &D.a[k - D.ncur];
                if (f->res != 0 && f->res != 2) { ok = 0; break; }
                ty = f->res; q = f->q; dy = f->dy; dx = f->dx;
            }
            ft[p * 128 + 1 + k] = (ty << 24) | (q << 16) | ((dy + 8) << 8) | (dx + 8);
        }
        int np = (n + 1) * (n + 2) / 2;
        goff[p] = tot;
        for (int by = 0; by < B->nby; by++)
            for (int bx = 0; bx < B->nbx; bx++) {
                int x0 = B->xs[bx], m = B->xs[bx + 1] - x0;
                if (m > MW) m = MW;
                int y0 = B->ys[by] < 1 ? 1 : B->ys[by], y1 = B->ys[by + 1];
                int npx = y1 > y0 ? (y1 - y0) * m : 0;
                for (int s = 0; s < npx && ok && p >= pfrom; s += CH) {
                    if (ng >= cap) { ok = 0; break; }
                    int32_t *e = blk + 8 * ng++;
                    e[0] = p; e[1] = x0; e[2] = m; e[3] = y0; e[4] = y1; e[5] = (int32_t)tot; e[6] = s; e[7] = s + CH < npx ? s + CH : npx;
                }
                tot += (size_t)np;
            }
        for (int y = 0; y < bh; y++) memcpy(V + ((size_t)p * bh + y) * pw, &AT(B->v[p], y, 0), (size_t)pw * 2);
        if (J->guide) memcpy(GD + (size_t)p * gsz, B->gd[p], (size_t)gsz * 2);
    }
    if (ok && ng && tot < (1u << 30)) {
        out = malloc(sizeof(int64_t) * (tot + 1));
        if (out && gpu_gram(V, GD, pw, bh, S, gsz, ft, blk, ng, out, tot)) { free(out); out = NULL; }
#ifdef FAUTE_GPU
        if (out) out[goff[pfrom] + 3] += 1;        /* essai : carte incoherente */
#endif
    }
    free(ft); free(blk); free(V); free(GD);
    return out;
}
static int64_t encode_band(job_t *J, int b, uint8_t **outp, band_t **cache) {
    live_t *lv = J->live ? &J->live[b] : NULL;
    int y0 = (int)((int64_t)J->ph * b / J->nb), y1 = (int)((int64_t)J->ph * (b + 1) / J->nb);
    band_t *B = band_get(cache, J->pw, y1 - y0, J->ph / J->nb + 2);
    if (!B) return -2;
    B->maxv = J->maxv;
    B->bidx = b < 64 ? b : 63;
#ifdef PROF
    uint64_t t_prev = __rdtsc();
#endif
    for (int p = 0; p < 4; p++) {
        int k = J->ordre[p], oy = k >> 1, ox = k & 1;
        for (int y = 0; y < B->bh; y++) {
            const uint16_t *src = J->canvas + (int64_t)(2 * (y0 + y) + oy) * J->stride + ox;
            int16_t *dst = &AT(B->v[p], y, 0);
            if (J->map) for (int x = 0; x < J->pw; x++) dst[x] = (int16_t)J->map[src[2 * x]];
            else for (int x = 0; x < J->pw; x++) dst[x] = (int16_t)src[2 * x];
        }
    }
    size_t cap = (size_t)B->bh * B->pw * 4 * 3 + 65536;
    uint8_t *buf = malloc(cap), *rbuf = malloc(cap);
    if (!buf || !rbuf) { free(buf); free(rbuf); if (lv) live_pub(lv, 0, 0, -1); return -2; }
    if (lv) { lv->rc = buf + 4; lv->raw = rbuf; }
    renc E;
    re_init(&E, buf + 4, cap - 4);
    E.rp = rbuf; E.rend = rbuf + cap; E.racc = 0; E.rn = 0;
    imodel im[NIM];
    for (int i = 0; i < NIM; i++) im_init(&im[i]);
    if (J->guide && guide_band(J, B, y0)) { free(buf); free(rbuf); if (lv) live_pub(lv, 0, 0, -1); return -2; }
    int32_t KK[4][GKN];
    int kdone = 0;
    int64_t *GG = NULL;
    size_t goff[4] = {0, 0, 0, 0};
    int gtry = v4_gpu && FITSUB == 1 && !CLSEST;
    for (int p = 0; p < 4; p++) {
        if (gtry && !GG && !g_gpu_bad && gpu_poll()) {
            /* v8 : Gram des plans restants de la bande sur la carte (courbes et plans d'apercu calcules d'abord) */
            if (J->guide) for (int q = p; q < 4; q++) { glut_fit(J, B, q, y0, KK[q]); guide_plane(J, B, q, y0, KK[q]); }
            kdone = 1;
            GG = gpu_band(J, B, goff, p);
            gtry = 0;
        }
        plan_desc D;
        make_desc(p, &D, J->guide ? (J->guide->nc == 3 ? 2 : 1) : 0);
        int32_t *K = KK[p];
        if (J->guide && !kdone) { glut_fit(J, B, p, y0, K); guide_plane(J, B, p, y0, K); }
        PT(0); pad_causal_final(B, B->v[p]);
        fit_pred(B, &D, p, GG ? GG + goff[p] : NULL);
        if (GG && g_gpu_bad) { free(GG); GG = NULL; }
        if (ROW0LS) fit_row0(B, &D, p);
        PT(1);
        enc_residuals(B, &D, p); PT(2);
        fit_act(B, &D, p); PT(3);
        size_t s0 = (size_t)(E.p - buf) + E.csize;
        if (J->guide && GLIN == 2) knots_io(K, &E, NULL, &im[5]);
        side_io(B, &D, p, &E, NULL, im);
        STAT_ADD(J, p, (int64_t)((size_t)(E.p - buf) + E.csize - s0));
        pm_init(&B->pm, p);
        code_plane_enc(B, &D, p, &E); PT(4);
        if (p == 0 && NLF) make_nl(B);
#ifdef FAUTE_PIPE
        if (p == 1 && b == 5) buf[4 + 1000] ^= 4;     /* essai : octet corrompu apres coup */
#endif
        if (lv && !E.err) live_pub(lv, (size_t)(E.p - (buf + 4)), (size_t)(E.rp - rbuf), p + 1);
    }
    free(GG);
    size_t len = re_flush(&E, buf + 4);
    raw_flush(&E);
    size_t rlen = (size_t)(E.rp - rbuf);
    if (E.err || 4 + len + rlen > cap) {
        if (lv) { live_pub(lv, 0, 0, -1); *outp = buf; } else { free(rbuf); free(buf); }   /* liberes apres les verificateurs */
        return -2;
    }
    if (lv) live_pub(lv, len, rlen, 5);
    put32le(buf, (uint32_t)len);
    memcpy(buf + 4 + len, rbuf, rlen);
    if (!lv) free(rbuf);               /* sinon libere apres la verification (v4_encode) */
    *outp = buf;
    return (int64_t)(4 + len + rlen);
}

static int decode_band(job_t *J, int b, band_t **cache, live_t *lv) {
    int y0 = (int)((int64_t)J->ph * b / J->nb), y1 = (int)((int64_t)J->ph * (b + 1) / J->nb);
    band_t *B = band_get(cache, J->pw, y1 - y0, J->ph / J->nb + 2);
    if (!B) return -2;
    B->maxv = J->maxv;
    if (J->guide && guide_band(J, B, y0)) return -3;
    rdec R;
    if (lv) {
        if (live_wait(lv, 2) < 0) return -3;
        rd_init(&R, lv->rc, __atomic_load_n(&lv->rcn, __ATOMIC_RELAXED));
        R.rp = lv->raw; R.rend = lv->raw + __atomic_load_n(&lv->rawn, __ATOMIC_RELAXED); R.racc = 0; R.rn = 0;
    } else {
        if (J->lens[b] < 4) return -3;
        uint32_t rcl = get32le(J->bufs[b]);
        if (4 + (int64_t)rcl > J->lens[b]) return -3;
        rd_init(&R, J->bufs[b] + 4, rcl);
        R.rp = J->bufs[b] + 4 + rcl; R.rend = J->bufs[b] + J->lens[b]; R.racc = 0; R.rn = 0;
    }
    imodel im[NIM];
    for (int i = 0; i < NIM; i++) im_init(&im[i]);
    for (int p = 0; p < 4; p++) {
        plan_desc D;
        make_desc(p, &D, J->guide ? (J->guide->nc == 3 ? 2 : 1) : 0);
        if (lv) {      /* attendre que l'encodeur ait fini le plan suivant (ou tout), puis etendre les bornes */
            if (live_wait(lv, p >= 2 ? 5 : p + 2) < 0) return -3;
            R.end = lv->rc + __atomic_load_n(&lv->rcn, __ATOMIC_RELAXED);
            R.rend = lv->raw + __atomic_load_n(&lv->rawn, __ATOMIC_RELAXED);
        }
        if (J->guide) {
            int32_t K[GKN] = {0};
            if (GLIN == 2) knots_io(K, NULL, &R, &im[5]);
            guide_plane(J, B, p, y0, K);
        }
        side_io(B, &D, p, NULL, &R, im);
        pm_init(&B->pm, p);
        code_plane(B, &D, p, NULL, &R);
        if (p == 0 && NLF) make_nl(B);
    }
    for (int p = 0; p < 4; p++) {
        int k = J->ordre[p], oy = k >> 1, ox = k & 1;
        for (int y = 0; y < B->bh; y++) {
            uint16_t *dst = J->canvas_out + ((int64_t)(2 * (y0 + y) + oy) - J->yoff) * J->stride + ox;
            const int16_t *src = &AT(B->v[p], y, 0);
            if (J->inv) for (int x = 0; x < J->pw; x++) dst[2 * x] = J->inv[(uint16_t)src[x]];
            else for (int x = 0; x < J->pw; x++) dst[2 * x] = (uint16_t)src[x];
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ fils */
typedef struct { job_t *J; int enc; } targ;

#ifdef _WIN32
static long atomic_next(volatile long *p) { return InterlockedIncrement(p) - 1; }
#else
static long atomic_next(volatile long *p) { return __sync_fetch_and_add(p, 1); }
#endif

/* auto-verification : la bande est decodee dans un tampon et comparee au canevas d'origine */
static void verif_band(job_t *J, int b, band_t **cache, live_t *lv) {
    int y0 = (int)((int64_t)J->ph * b / J->nb), y1 = (int)((int64_t)J->ph * (b + 1) / J->nb);
    job_t V = *J;
    size_t rows = (size_t)2 * (y1 - y0);
    uint16_t *s = malloc(rows * (size_t)J->W * 2 + 2);
    if (!s) { J->bad = 1; return; }
    V.canvas_out = s; V.stride = J->W; V.yoff = 2 * (int64_t)y0; V.inv = J->inv_v; V.map = NULL;
    if (decode_band(&V, b, cache, lv)) J->bad = 1;
    else
        for (size_t r = 0; r < rows; r++)
            if (memcmp(s + r * J->W, J->canvas + (int64_t)(2 * y0 + r) * J->stride, (size_t)J->W * 2)) { J->bad = 1; break; }
    free(s);
}
static void work(job_t *J, int enc) {
    band_t *cache = NULL;
    if (enc == 2) {                 /* verificateur en flux decale */
        for (;;) {
            long b = atomic_next(&J->vnext);
            if (b >= J->nb) break;
            verif_band(J, (int)b, &cache, &J->live[b]);
            if (b < 64) J->tb[b][2] = a2_now();
        }
        if (cache) { band_free(cache); free(cache); }
        return;
    }
    for (;;) {
        long b = atomic_next(&J->next);
        if (b >= J->nb) break;
        if (enc) {
            if (b < 64) J->tb[b][0] = a2_now();
            J->lens[b] = encode_band(J, (int)b, &J->bufs[b], &cache);
            if (b < 64) J->tb[b][1] = a2_now();
            if (J->verif && !J->live && J->lens[b] > 0) verif_band(J, (int)b, &cache, NULL);
            if (b < 64) J->tb[b][2] = a2_now();
        }
        else J->lens[b] = decode_band(J, (int)b, &cache, NULL);
    }
    if (cache) { band_free(cache); free(cache); }
}
#ifdef _WIN32
static DWORD WINAPI thr(LPVOID a) { targ *t = a; work(t->J, t->enc); return 0; }
#else
static void *thr(void *a) { targ *t = a; work(t->J, t->enc); return NULL; }
#endif
static void run(job_t *J, int enc, int nthreads) {
    if (nthreads < 1) nthreads = 1;
    if (nthreads > 64) nthreads = 64;
    if (nthreads > J->nb) nthreads = J->nb;
    targ t = {J, enc}, tv = {J, 2};
    int nv = enc && J->live ? nthreads : 0;     /* fils verificateurs (en plus des encodeurs) */
    J->next = 0; J->vnext = 0;
#ifdef _WIN32
    HANDLE h[128];
    for (int i = 0; i < nthreads; i++) h[i] = CreateThread(NULL, 0, thr, &t, 0, NULL);
    for (int i = 0; i < nv; i++) h[nthreads + i] = CreateThread(NULL, 0, thr, &tv, 0, NULL);
    WaitForMultipleObjects(nthreads + nv, h, TRUE, INFINITE);
    for (int i = 0; i < nthreads + nv; i++) CloseHandle(h[i]);
#else
    pthread_t h[128];
    for (int i = 0; i < nthreads; i++) pthread_create(&h[i], a2_attr(), thr, &t);
    for (int i = 0; i < nv; i++) pthread_create(&h[nthreads + i], a2_attr(), thr, &tv);
    for (int i = 0; i < nthreads + nv; i++) pthread_join(h[i], NULL);
#endif
}

/* ------------------------------------------------------------------ table des niveaux */
/* bitmap des valeurs utilisees, codee bit a bit (contexte : bit precedent) */
static size_t enc_table(const uint8_t *used, int vmax, uint8_t *out, size_t cap) {
    renc E;
    re_init(&E, out, cap);
    prob p[2] = {{32768, 32768, 0}, {32768, 32768, 0}};
    int prev = 0;
    for (int v = 0; v <= vmax; v++) { enc_bit(&E, &p[prev], used[v]); prev = used[v]; }
    return re_flush(&E, out);
}
static void dec_table(const uint8_t *in, size_t n, int vmax, uint8_t *used) {
    rdec R;
    rd_init(&R, in, n);
    prob p[2] = {{32768, 32768, 0}, {32768, 32768, 0}};
    int prev = 0;
    for (int v = 0; v <= vmax; v++) { used[v] = (uint8_t)dec_bit(&R, &p[prev]); prev = used[v]; }
}

/* ------------------------------------------------------------------ histogramme parallele */
typedef struct { const uint16_t *c; int W, H; int64_t stride; int nt; uint8_t *tab; volatile long next; } hjob;
static void hwork(hjob *h) {
    for (;;) {
        long t = atomic_next(&h->next);
        if (t >= h->nt) break;
        uint8_t *u = h->tab + (size_t)t * 65536;
        for (int y = (int)((int64_t)h->H * t / h->nt); y < (int)((int64_t)h->H * (t + 1) / h->nt); y++) {
            const uint16_t *row = h->c + (int64_t)y * h->stride;
            for (int x = 0; x < h->W; x++) u[row[x]] = 1;
        }
    }
}
#ifdef _WIN32
static DWORD WINAPI hthr(LPVOID a) { hwork(a); return 0; }
#else
static void *hthr(void *a) { hwork(a); return NULL; }
#endif
static uint8_t *histo_par(const uint16_t *c, int W, int H, int64_t stride, int nthreads) {
    int nt = nthreads < 1 ? 1 : nthreads > 16 ? 16 : nthreads;
    hjob h = {c, W, H, stride, nt, calloc((size_t)nt * 65536, 1), 0};
#ifdef _WIN32
    HANDLE th[16];
    for (int i = 0; i < nt; i++) th[i] = CreateThread(NULL, 0, hthr, &h, 0, NULL);
    WaitForMultipleObjects(nt, th, TRUE, INFINITE);
    for (int i = 0; i < nt; i++) CloseHandle(th[i]);
#else
    pthread_t th[16];
    for (int i = 0; i < nt; i++) pthread_create(&th[i], a2_attr(), hthr, &h);
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
#endif
    for (int t = 1; t < nt; t++)
        for (int v = 0; v < 65536; v++) h.tab[v] |= h.tab[(size_t)t * 65536 + v];
    return h.tab;
}
static void choisir_ordre(const uint16_t *c, int W, int H, int64_t stride, int32_t *ordre);

/* ------------------------------------------------------------------ API */
/* Flux : "A2V4", u32 W, H, nb, vmax, maxv, ordre[4] (octets), u32 taille table, table, nb x u32, bandes. */
int v4_verif = 0;
int v4_trace = 0;
double v4_t0 = 0;
EXPORT int64_t v4_encode(const uint16_t *canvas, int W, int H, int64_t stride, const int32_t *ordre_in, int nb, int nthreads,
                         uint8_t *out, int64_t cap, const v4_guide *guide) {
    init_tables();
    if (W % 2 || H % 2 || W < 16 || H < 16) return -1;
    int pw = W / 2, ph = H / 2;
    int32_t ord_[4];
    const int32_t *ordre = ordre_in;
    if (ordre[0] < 0) { choisir_ordre(canvas, W, H, stride, ord_); ordre = ord_; }
    if (nb < 1) nb = 1;
    if (nb > ph / 8) nb = ph / 8 > 0 ? ph / 8 : 1;
    /* histogramme */
    uint8_t *used = histo_par(canvas, W, H, stride, nthreads);
    int vmax = 0, nused = 0;
    for (int v = 0; v < 65536; v++) if (used[v]) { vmax = v; nused++; }
    uint16_t *map = NULL;
    int maxv = vmax;
    if (vmax > 32767) { free(used); return -5; }
    if ((int64_t)nused * 10 < (int64_t)9 * (vmax + 1)) {
        map = malloc(65536 * 2);
        int k = 0;
        for (int v = 0; v <= vmax; v++) { map[v] = (uint16_t)k; k += used[v]; }
        maxv = nused - 1;
    }
    if (maxv < 1) maxv = 1;
    uint8_t *p = out;
    memcpy(p, "A2V4", 4); p += 4;
    uint32_t hdr[5] = {(uint32_t)W, (uint32_t)H, (uint32_t)nb, (uint32_t)vmax, (uint32_t)(map ? 1 : 0) | (guide ? 2u : 0u)};
    memcpy(p, hdr, 20); p += 20;
    for (int i = 0; i < 4; i++) *p++ = (uint8_t)ordre[i];
    uint32_t tl = 0;
    uint8_t *tlp = p; p += 4;
    if (map) tl = (uint32_t)enc_table(used, vmax, p, (size_t)(out + cap - p));
    memcpy(tlp, &tl, 4); p += tl;
    job_t J;
    memset(&J, 0, sizeof J);
    J.canvas = canvas; J.stride = stride; J.W = W; J.H = H; J.pw = pw; J.ph = ph; J.nb = nb; J.maxv = maxv; J.map = map;
    J.guide = guide;

    J.verif = v4_verif;
    uint16_t *invv = NULL;
    if (map && J.verif) {
        invv = calloc(65536, 2);
        if (!invv) J.verif = 0;
        else for (int v = 0; v <= vmax; v++) if (used[v]) invv[map[v]] = (uint16_t)v;
        J.inv_v = invv;
    }
    free(used);
    for (int i = 0; i < 4; i++) J.ordre[i] = ordre[i];
    J.bufs = calloc(nb, sizeof(uint8_t *));
    J.lens = calloc(nb, sizeof(int64_t));
    if (J.verif && PIPE) J.live = calloc((size_t)nb, sizeof(live_t));
    double tr0 = a2_now();
    run(&J, 1, nthreads);
    if (J.live) { for (int b = 0; b < nb; b++) free(J.live[b].raw); free(J.live); J.live = NULL; }
    if (v4_trace) {
        double se = 0, sv = 0, mx = 0;
        for (int b = 0; b < nb && b < 64; b++) {
            se += J.tb[b][1] - J.tb[b][0]; sv += J.tb[b][2] - J.tb[b][1];
            if (J.tb[b][2] - tr0 > mx) mx = J.tb[b][2] - tr0;
            if (v4_trace > 1) fprintf(stderr, "  bande %2d : %.3f -> %.3f enc, -> %.3f verif\n", b, J.tb[b][0] - v4_t0, J.tb[b][1] - v4_t0, J.tb[b][2] - v4_t0);
        }
#ifdef PROF
        { double f = 1.0 / 3.2e9; fprintf(stderr, "prof (fil-s @3.2GHz) : fit_pred %.3f resid %.3f fit_act %.3f code_enc %.3f | dec act %.3f pred %.3f code %.3f\n",
            g_prof[1] * f, g_prof[2] * f, g_prof[3] * f, g_prof[4] * f, g_prof[5] * f, g_prof[6] * f, g_prof[7] * f); }
#endif
        fprintf(stderr, "coeur : pre %.3fs, bandes %.3f..%.3f, somme enc %.3f verif %.3f (fil-s)\n", tr0 - v4_t0, tr0 - v4_t0, mx + tr0 - v4_t0, se, sv);
        fprintf(stderr, "coeur : info annexe par plan %lld %lld %lld %lld octets\n", (long long)J.stats[0], (long long)J.stats[1], (long long)J.stats[2], (long long)J.stats[3]);
#if ROWSTAT
        for (int p = 0; p < 4; p++) {
            double a = 0, c = 0, s = 0;
            for (int b = 0; b < 64; b++) { a += g_row[b][p][0]; c += g_row[b][p][1]; s += g_row[b][p][2]; }
            fprintf(stderr, "  plan %d : lignes 0 %.0f o (%d bandes), ligne moyenne %.0f o, surcout lignes 0 %.0f o\n", p, a, nb, c / s * nb / nb * (s / nb > 0 ? 1 : 0), a - c / s * nb);
        }
#endif
#if HIST
        {
            double h = 0, r = 0, s = 0, h2 = 0;
            for (int b = 0; b < 64; b++) for (int p = 0; p < 4; p++) { h += g_hist[b][p][0]; r += g_hist[b][p][1]; s += g_hist[b][p][2]; h2 += g_hist[b][p][3]; }
            fprintf(stderr, "  entropie statique par (bande, plan, ctx) : amplitude %.0f o, brut %.0f o, signe %.0f o, total %.0f o ; amplitude avec extra %.0f o (gain %.0f)\n", h / 8, r / 8, s / 8, (h + r + s) / 8, h2 / 8, (h - h2) / 8);
            /* v8 : tables statiques GLOBALES par plan (deux passes, une seule table par plan pour toute l'image) :
             * entropie + cout des tables (cellules non nulles : ~10 bits chacune) */
            double hg = 0, cells = 0;
            for (int p = 0; p < 4; p++) {
                for (int c = 0; c < 64; c++) {
                    double t = 0;
                    for (int k = 0; k < 128; k++) t += (double)g_hglob[p][c * 128 + k];
                    for (int k = 0; k < 128; k++) if (g_hglob[p][c * 128 + k]) { double v = (double)g_hglob[p][c * 128 + k]; hg -= v * log2(v / t); cells++; }
                }
                for (int c = 0; c < 9; c++) {
                    double t = (double)(g_sglob[p][2 * c] + g_sglob[p][2 * c + 1]);
                    for (int k = 0; k < 2; k++) if (g_sglob[p][2 * c + k]) { double v = (double)g_sglob[p][2 * c + k]; hg -= v * log2(v / t); }
                }
            }
            fprintf(stderr, "  tables statiques globales : %.0f o + brut %.0f o + tables ~%.0f o = %.0f o%c", hg / 8, r / 8, cells * 10 / 8, hg / 8 + r / 8 + cells * 10 / 8, 10);
        }
#endif
#if CLSEST
        for (int p = 0; p < 4; p++) {
            double a = 0, c = 0, s = 0;
            for (int b = 0; b < 64; b++) { a += g_est[b][p][0]; c += g_est[b][p][1]; s += g_est[b][p][2]; }
            fprintf(stderr, "  estim. plan %d : 1 classe %.0f o, 2 classes %.0f o (gain %.0f o, coef en plus %.0f)\n", p, a / 8, c / 8, (a - c) / 8, s);
        }
#endif
    }
    int64_t res = 0;
    uint8_t *lp = p; p += 4 * nb;
    for (int b = 0; b < nb; b++) {
        if (J.lens[b] < 0) { res = J.lens[b]; break; }
        if (p + J.lens[b] > out + cap) { res = -2; break; }
        uint32_t l = (uint32_t)J.lens[b];
        memcpy(lp + 4 * b, &l, 4);
        memcpy(p, J.bufs[b], (size_t)l);
        p += l;
    }
    for (int b = 0; b < nb; b++) free(J.bufs[b]);
    memcpy(g_stats, J.stats, sizeof g_stats);
    free(J.bufs); free(J.lens); free(map); free(invv);
    if (!res && J.bad) res = -7;           /* auto-verification en echec */
    return res ? res : (int64_t)(p - out);
}

EXPORT void *v4_alloc(int64_t n) { return malloc((size_t)(n > 0 ? n : 1)); }
EXPORT void v4_free(void *p) { free(p); }

/* ordre des plans : les deux positions CFA les plus semblables (les verts) d'abord (sous-echantillonnage 1/32) */
static void choisir_ordre(const uint16_t *c, int W, int H, int64_t stride, int32_t *ordre) {
    int64_t best = -1;
    int gi = 1, gj = 2;
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++) {
            int64_t sum = 0;
            for (int y = 0; y + 2 < H; y += 32)
                for (int x = 0; x + 2 < W; x += 32)
                    sum += abs((int)c[(int64_t)(y + (i >> 1)) * stride + x + (i & 1)] - (int)c[(int64_t)(y + (j >> 1)) * stride + x + (j & 1)]);
            if (best < 0 || sum < best) { best = sum; gi = i; gj = j; }
        }
    int k = 0;
    ordre[k++] = gi; ordre[k++] = gj;
    for (int i = 0; i < 4; i++) if (i != gi && i != gj) ordre[k++] = i;
}

/* infos du flux : W, H */
EXPORT int v4_info(const uint8_t *in, int64_t n, int32_t *wh) {
    if (n < 32 || memcmp(in, "A2V4", 4)) return -3;
    uint32_t hdr[5];
    memcpy(hdr, in + 4, 20);
    wh[0] = (int32_t)hdr[0]; wh[1] = (int32_t)hdr[1];
    return 0;
}

EXPORT int v4_decode(const uint8_t *in, int64_t n, uint16_t *canvas, int64_t stride, int nthreads, const v4_guide *guide) {
    init_tables();
    if (n < 32 || memcmp(in, "A2V4", 4)) return -3;
    uint32_t hdr[5];
    memcpy(hdr, in + 4, 20);
    int W = (int)hdr[0], H = (int)hdr[1], nb = (int)hdr[2], vmax = (int)hdr[3], hasmap = (int)hdr[4] & 1;
    if (((hdr[4] & 2) != 0) != (guide != NULL)) return -3;     /* apercu requis / absent */
    const uint8_t *p = in + 24;
    job_t J;
    memset(&J, 0, sizeof J);
    for (int i = 0; i < 4; i++) J.ordre[i] = *p++;
    uint32_t tl;
    memcpy(&tl, p, 4); p += 4;
    uint16_t *inv = NULL;
    int maxv = vmax;
    if (hasmap) {
        uint8_t *used = calloc(65536, 1);
        dec_table(p, tl, vmax, used);
        inv = calloc(65536, 2);
        int k = 0;
        for (int v = 0; v <= vmax; v++) if (used[v]) inv[k++] = (uint16_t)v;
        maxv = k - 1;
        free(used);
    }
    if (maxv < 1) maxv = 1;
    p += tl;
    J.canvas_out = canvas; J.stride = stride; J.W = W; J.H = H; J.pw = W / 2; J.ph = H / 2; J.nb = nb; J.maxv = maxv;
    J.guide = guide;

    J.inv = inv;
    J.bufs = calloc(nb, sizeof(uint8_t *));
    J.lens = calloc(nb, sizeof(int64_t));
    const uint8_t *lp = p;
    p += 4 * nb;
    int res = 0;
    for (int b = 0; b < nb; b++) {
        uint32_t l;
        memcpy(&l, lp + 4 * b, 4);
        if (p + l > in + n) { res = -3; break; }
        J.bufs[b] = (uint8_t *)p;
        J.lens[b] = l;
        p += l;
    }
    if (!res) {
        run(&J, 0, nthreads);
        for (int b = 0; b < nb; b++) if (J.lens[b] < 0) res = (int)J.lens[b];
    }
    free(J.bufs); free(J.lens); free(inv);
    return res;
}
