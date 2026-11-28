/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: interface commune des LECTEURS de formats RAW.
 * Un lecteur analyse le fichier et decrit :
 *   - le plan capteur a confier au coeur (canevas uint16 + parametres a2_plane) et les plages du fichier
 *     qu'il occupe ("trous" de genre CAPTEUR / TUILE_LJ92), qu'il sait regenerer exactement a partir du canevas ;
 *   - les apercus JPEG (genre JPEG : la passe entropique seulement ; l'en-tete reste dans le squelette).
 * Tout le reste du fichier (le squelette) est garde octet pour octet par le conteneur.
 * Identifiants de lecteur ecrits dans l'archive : 1 = TIFF/ARW (Sony), 2 = JPEG isole. Lecteurs futurs : DNG, NEF, CR2...
 */
#ifndef A2_LECTEUR_H
#define A2_LECTEUR_H
#include <stdint.h>
#include <stddef.h>
#include "coeur.h"

enum { TROU_CAPTEUR = 0, TROU_LJ92 = 1, TROU_JPEG = 2 };
enum { CAPT_AUCUN = 0, CAPT_BRUT16 = 1, CAPT_LJ92 = 2, CAPT_CRAW = 3 };   /* CRAW : Sony "RAW compresse" (octets, craw.c) */
enum { LECTEUR_TIFF = 1, LECTEUR_JPEG = 2 };

typedef struct {
    uint64_t off, len;
    int kind;
    uint64_t aux;          /* LJ92 : longueur de l'en-tete de tuile ; JPEG : off - debut du JPEG */
} a2_trou;

typedef struct {
    int lecteur;
    int capteur;           /* CAPT_* */
    a2_plane plan;
    int big;               /* BRUT16 : octets de poids fort d'abord */
    int nx, TW, TH;        /* LJ92 */
    uint16_t *canvas;      /* W x H (pas W) */
    int canvas_owned;
    a2_trou *trous;
    int ntrous, captrous;
    /* candidats JPEG (debut, longueur) trouves par l'analyse */
    uint64_t *jpg;
    int njpg;
    /* v7 : apercu de guidage du capteur (debut, longueur du JPEG dans le fichier ; decalage capteur -> apercu) */
    int g_on;
    uint64_t g_jo, g_jn;
    int g_offx, g_offy;
} a2_layout;

/* analyse + extraction du capteur ; 0 si le lecteur prend le fichier en charge */
int tiff_analyse(const uint8_t *d, size_t n, a2_layout *L, int nthreads);
/* reinsere le capteur (canevas) dans out d'apres les trous ; 0 si succes */
int tiff_restaure(uint8_t *out, size_t n, const a2_layout *L, int nthreads);
/* lecteur JPEG : fichier JPEG isole (la passe entropique est confiee a jpg.c) */
int jpeg_analyse(const uint8_t *d, size_t n, a2_layout *L);
void layout_free(a2_layout *L);
int layout_add(a2_layout *L, uint64_t off, uint64_t len, int kind, uint64_t aux);
#endif
