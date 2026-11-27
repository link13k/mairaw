/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: carte graphique via OpenCL charge dynamiquement (voir gpu.c) */
#ifndef A2_GPU_H
#define A2_GPU_H
#include <stdint.h>
#include <stddef.h>
extern int gpu_trace;
int gpu_ready(void);           /* 1 si une carte OpenCL est prete (A2_GPU=0 : jamais) */
void gpu_disable(void);
void gpu_start(void);           /* initialisation en tache de fond */
int gpu_poll(void);             /* 1 si prete (ne bloque pas) */        /* resultat incoherent : carte abandonnee pour la suite */
/* Gram entiers exacts des blocs MC d'une bande (4 plans) : V = 4 plans de pw x bh (interieur), GD = 4 plans d'apercu
 * de gsz valeurs (avec marges, pas S) ; ft = 4 x 128 descripteurs ;
 * blk = nblk groupes x (plan, x0, m, y0, y1, decalage de sortie, premier pixel, fin) ; out = nout entiers 64 bits.  0 si succes. */
int gpu_gram(const int16_t *V, const int16_t *GD, int pw, int bh, int S, int gsz, const int32_t *ft,
             const int32_t *blk, int nblk, int64_t *out, size_t nout);
#endif
