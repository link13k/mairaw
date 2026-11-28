# DERIVATIONS (Agent_6, salle blanche)

Chaque methode est demontree ici avant d'etre codee. Sources permises seulement : mathematiques, manuels, articles,
normes. Aucun code tiers n'a ete lu. Les numeros de section sont cites dans les commentaires `agent6 (...)` du code.

Notations : e = x - x^ le residu entier d'un pixel ; s l'echelle de sa loi ; y dans {0, 1} un bit a coder ;
p = P(y = 1) (ou P(y = 0), precise a chaque fois) ; st(p) = ln(p / (1 - p)) la reciproque de la logistique.

---

## 1. Prediction par moindres carres sous un modele de bruit du capteur

**Modele.** Pour un pixel i d'un bloc, x_i = theta' f_i + eps_i, f_i les voisins (centres sur N), eps_i independants,
de variance sigma_i^2 = g (v_i - o) + tau^2 : bruit de photons (poissonien, variance proportionnelle au nombre
d'electrons, donc au niveau v_i au-dessus du noir, de gain g), bruit de lecture (constant, absorbe dans
o = noir - sigma_lecture^2 / g) et erreur de texture tau^2.

**Vraisemblance gaussienne.** -ln L = sum_i (x_i - theta' f_i)^2 / (2 sigma_i^2) + cte. Le gradient nul donne
les moindres carres ponderes : theta = (F' W F)^-1 F' W x, W = diag(1 / sigma_i^2).
Avec sigma_i constant on retrouve les MC ordinaires (Gauss), ce que fait le coeur : theta = (F'F + lambda I)^-1 F'x
(lambda = 1e-5 trace / n, regularisation de Tikhonov), sommes entieres exactes, LDLt, coefficients quantifies Q12.

**Vraisemblance de Laplace.** -ln L = sum_i |x_i - theta' f_i| / s_i : la condition d'optimum est un point fixe des
MC ponderes avec W = diag(1 / (s_i |e_i|)) (moindres carres iterativement reponderes).

**Decision.** Non code. Dans un bloc de 128 x 256 sites d'un meme plan, sigma_i varie peu sauf dans les zones tres
texturees, ou tau^2 domine. Bornes mesurees : la ponderation par les vrais |e_i| (IRLS, la plus favorable) ne gagne
que 0,03 % (journal d'Agent_2), et la forme exacte de sigma(v) n'apporte que 0,004 % au contexte (section 2, E1).

## 2. Parametre d'echelle des residus

**Modele.** e ~ Laplace discrete d'echelle s : E|e| = s (a 1/2 pres), Var|e| = s^2. L'estimateur du maximum de
vraisemblance de s a partir de n observations de meme echelle est leur moyenne de |e| : il est lineaire.

**Estimateur.** A_i = w' phi_i, phi_i = (1, |e| des 8 voisins causaux, |e| et somme 3x3 des |e| des plans deja codes,
|e_W|, |e_WW|, terme de bruit, gradient de l'apercu). w = argmin sum (|e_i| - w' phi_i)^2 (MC ordinaires,
estimateur sans biais de E|e| si le modele est lineaire), poids Q12 transmis par bande et par plan.
Contexte : k = floor(4 log2 A) borne a [0, 63] (4 pas par octave, assez fin : une erreur d'echelle de 2^(1/8) coute
D = ln r + 1/r - 1 = 0,004 nat au pire).

**Terme de bruit (E1).** D'apres la section 1, l'ecart type du bruit est sqrt(g) sqrt(v - o) : terme
t_i = floor(sqrt(16 (pred_i - o))). o est inconnu (noir, gain et bruit de lecture) : candidats o_j = b0 + d_j autour
du 0,5e centile b0 des valeurs du plan, et o = 0 (forme d'origine). On garde celui qui maximise la part expliquee
de la regression |e| ~ a + b t : avec M = [[n, S1], [S1, S2]], S1 = sum t, S2 = sum t^2, E1 = sum |e|,
SE = sum t |e|, gain = (S2 E1^2 - 2 S1 E1 SE + n SE^2) / (n S2 - S1^2).
Mesure : -0,004 %, encodeur +0,1 s : desactive (NOFFC=0) ; le reste du vecteur phi capte deja le niveau.

## 3. Loi des residus

Le codage actuel est la regle de la chaine P(e) = P(b) P(mantisse | b) P(signe | b), b = longueur binaire de |e| :
- b est code par des decisions binaires autour de b0(k) (le mode de P(b) pour une loi de Laplace d'echelle 2^(k/4)
  tombe pres de log2 s, d'ou b0 = k/4 - 3) : [b = b0], [b > b0], puis unaire ;
- 3 bits de tete de la mantisse adaptatifs (la densite de Laplace varie d'un facteur e^(-2^(b-1)/s) sur l'octave),
  les suivants bruts : sur un sous-intervalle de largeur 2^(b-4), le rapport des densites extremes est
  exp(-2^(b-4) / s) ~ e^(-1/8) pour |e| ~ s, et la perte d'un codage uniforme est ~ (2^(b-4) / s)^2 / 24 nat,
  soit < 0,001 bit ;
- le signe, conditionne par les signes de W et N.
Chaque decision a sa probabilite adaptative par contexte k : c'est une loi non parametrique, corrigee en ligne.
Une loi parametrique (Laplace / logistique discretisee d'echelle continue) ne gagnerait que la finesse de l'echelle
(< 0,03 %, section 2) et l'apprentissage (< 0,03 % : a priori appris d'Agent_2). Non code ; l'entropie statique du
contexte affine x4 (Agent_2, v6) borne le gain a 0,01-0,17 % avant cout d'apprentissage.

## 4. Compteurs de probabilite : estimateur bayesien avec oubli

**Estimateur.** Bit de Bernoulli de parametre q, loi a priori Beta(a, a). Apres n bits dont k uns, la loi a
posteriori est Beta(k + a, n - k + a), de moyenne p_n = (k + a) / (n + 2a). Recurrence exacte :
p_{n+1} = (k + y + a) / (n + 1 + 2a) = p_n + (y - p_n) / (n + 1 + 2a).
a = 1/2 : estimateur de Krichevsky-Trofimov ; a = 1 : regle de Laplace.

**Oubli.** Source non stationnaire : on escompte chaque observation passee d'un facteur lambda. Le compte effectif
tend vers 1 / (1 - lambda), donc le taux r_n = 1 / (n + 1 + 2a) tend vers le plancher 1 - lambda :
r_n = max(1 / (n + 1 + 2a), 2^-R).

**Deux vitesses.** Deux estimateurs (R = 7 rapide, R = 10 lent) ; la prediction est leur moyenne, le melange a
poids egaux (en probabilite) de deux hypotheses d'oubli.

**Entiers.** p sur 16 bits, cible t = PLO ou PHI (p borne a [16, 65519]), taux en Q15 :
RT[n] = arrondi(4 * 32768 / (4n + 4 + 8a)) borne a [32768 >> R, 16384] ; p += ((t - p) RT[n]) >> 15.
Coeur : a = 2 (KTA2 = 8a = 16, meilleur des essais, neutre a 0,002 % pres). rc.h (cm.c, jpg.c) : deja de cette
forme, a = 1/4 (taux 2^16 / (n + 1,5)).

## 5. Melange logistique et calibration

### 5.1 Melangeur (cm.c)
**Modele.** p = sigma(sum_i w_i x_i), x_i = st(p_i) (logits des modeles), sigma la logistique (logist.h).
**Perte.** L = -y ln p - (1 - y) ln(1 - p) ; dL/dw_i = -(y - p) x_i (car dsigma = sigma (1 - sigma)).
**Descente de gradient stochastique** : w_i += eta (y - p) x_i.
**Pas.** Conditions de Robbins-Monro (sum eta = infini, sum eta^2 fini) : pas decroissant au debut, puis plancher
eta_inf pour suivre la non-stationnarite : eta_n = eta_inf (1 + A / (1 + n / N)), n = nombre de mises a jour du
jeu de poids. Entiers : err = ((y << 12) - p12) (6 + 6 A N / (N + n)), w_i += (x_i err) >> 14 ; A = 8, N = 128.

### 5.2 Calibration lineaire par morceaux (APM, cm.c)
**Modele.** f(s) = P(y = 1 | st(p) = s, c), lineaire par morceaux sur 33 noeuds equidistants de s (pas 128 sur
[-2048, 2048]) : f(s) = (1 - t) a_j + t a_{j+1}, avec les fonctions chapeau phi_j(s) = 1 - t, phi_{j+1}(s) = t.
**Estimation (retenue).** Approximation stochastique de la moyenne conditionnelle a noyau
a_j = E[y phi_j(s)] / E[phi_j(s)] : a_j += eta phi_j(s) (y - a_j) (point fixe : E[phi_j (y - a_j)] = 0), eta = 2^-6.
**Variante essayee.** Gradient de (y - f(s))^2 / 2 : a_j += eta (y - f(s)) phi_j(s) (moindres carres en ligne) :
+0,02 % sur le banc cm, rejetee. Prediction finale (p + 3 f) / 4.

## 6. Codeur d'intervalle et hachage

### 6.1 Codeur (coeur.c renc/rdec, rc.h)
**Principe** (codage arithmetique, intervalle emboite). Etat [low, low + range), low entier de 32 bits (et un bit de
retenue), range dans [2^24, 2^32). Le message deja code est le nombre B . low (B : octets emis, base 256).
**Bit.** bound = floor(range / 2^16) p16 ; une valeur garde [low, low + bound), l'autre [low + bound, low + range).
Les deux sous-intervalles sont non vides car 1 <= p16 <= 65535 et range >= 2^24.
**Renormalisation.** Tant que range < 2^24 : emettre l'octet de poids fort de low, low = (low mod 2^24) 2^8,
range = range 2^8.
**Retenue.** low + bound peut depasser 2^32 : il faut ajouter 1 au nombre B. On le fait directement dans le tampon :
les octets 0xFF terminaux deviennent 0x00 et le premier octet < 0xFF est incremente. Terminaison : les intervalles
sont emboites dans l'intervalle initial [0, 2^32 - 1), donc B . low + range <= 1 (en fraction) : le nombre B + 1 ne
deborde jamais, il existe un octet < 0xFF.
**Fin.** On choisit V dans [low, low + range - 1] avec le plus d'octets nuls terminaux : V = plafond(low / 2^k) 2^k
pour le plus grand k multiple de 8 tel que V <= low + range - 1 ; on emet les (32 - k) / 8 octets de tete de V.
Le decodeur complete le flux par des zeros.
**Decodeur.** code = valeur lue - low (4 octets au depart), invariant 0 <= code < range ; meme calcul de bound,
bit = [code >= bound] (ou l'inverse selon la convention de p), meme renormalisation avec lecture d'un octet.
**Bits equiprobables.** range = floor(range / 2^k), low += v range : meme argument.

### 6.3 Hachage (cm.c)
Hachage multiplicatif de Fibonacci (Knuth) : z = (a 2^32 + b) K mod 2^64, K = 0x9E3779B97F4A7C15 (entier impair
le plus proche de 2^64 / phi, phi le nombre d'or). Le bit j de z ne depend que des bits <= j de l'entree : les
bits de poids FORT dependent de toute l'entree, on ne garde donc que ceux-la (index = h >> (32 - taille)).
Second tour z' = (z_haut xor z_bas xor (z << 32)) K pour melanger les entrees qui ne different que dans les bits
hauts. Remplace des constantes et une finalisation reprises d'un hachage tiers.

## 7. Modele des coefficients JPEG (jpg.c)

### 7.1 Echelle d'un coefficient interieur
Les amplitudes |A|, |L|, |AL| du meme coefficient dans les blocs haut, gauche et haut-gauche sont trois
observations bruitees de l'echelle locale. Estimateur lineaire sans biais a poids proportionnels a la correlation
avec le bloc courant, rho^d (d = 1, 1, sqrt 2) : pour rho = 1/2, (0,5 ; 0,5 ; 0,354) / 1,354 x 32 = (12 ; 12 ; 8).
(Un predicteur de champ separable AR(1), rho |A| + rho |L| - rho^2 |AL|, est essaye : +0,007 % ; il predit une
valeur, pas une echelle, et le poids negatif rend l'estimation instable.) Contexte = longueur binaire de m / 8.

### 7.2 Bords et DC par continuite des fonctions de base
La DCT inverse 1D (T.81, A.3.3) d'une colonne de frequence horizontale u donne, pour la ligne y,
f(y) = sum_v C(v) / 2 X(v, u) cos((2y + 1) v pi / 16), C(0) = 1 / sqrt 2, C(v) = 1 sinon.
Continuite au bord haut : la ligne y = 0 du bloc courant prolonge la ligne y = 7 du bloc du dessus A.
Comme cos(15 v pi / 16) = (-1)^v cos(v pi / 16), en ecrivant L_v = C(v) cos(v pi / 16) :
f_X(0) - f_A(7) = sum_v L_v (X(v, u) - (-1)^v A(v, u)) = 0, d'ou la seule inconnue X(0, u) :
X(0, u) = [sum_v (-1)^v L_v A(v, u) - sum_{v >= 1} L_v X(v, u)] / L_0, en valeurs dequantifiees (Q(v, u) X).
LW = 4096 L_v = (2896, 4017, 3784, 3406, 2896, 2276, 1567, 799). Meme formule pour le bord gauche (role de u et v
echange) et pour le DC (u = 0 : continuite haut ; v = 0 : continuite gauche ; moyenne des deux).
(Variante « gradient », continuite de la pente : moins bonne, mesure d'Agent_2.)

### 7.3 Binarisation
Regle de la chaine : on code d'abord le nombre de non nuls de l'interieur 7x7 (il termine le parcours zigzag et
fournit le contexte « non nuls restants »), puis chaque valeur par exposant unaire, signe, mantisse ; les bords
par leur nombre de non nuls puis leurs valeurs (contexte : la prediction 7.2) ; le DC par son ecart a la prediction.

### 7.4 Bords codes en residu (essai rejete)
Si X = alpha p + bruit, coder r = X - round(alpha p) est optimal quand la loi de X sachant p est centree sur alpha p
avec un bruit independant de p. Ici la prediction p (7.2) sert mieux de contexte (seau de |p|, signe de p) que de
centre : la loi conditionnelle est multimodale (X souvent nul quand |p| est moyen). Mesure : +1,2 a +2,5 %.

### 7.5 Melange de modeles pour les coefficients
Pour chaque decision binaire des coefficients (exposant unaire de l'interieur, des bords et du DC, arbres des
nombres de non nuls), deux ou trois modeles a contextes differents donnent p_1, p_2 (, p_3) ; la prediction est
le melange logistique de 5.1 : p = sigma(w_1 st(p_1) + w_2 st(p_2) + w_3 st(p_3) + w_0), w appris par gradient de la
perte logarithmique, pas eta_n = eta (1 + 8 / (1 + n / 128)), eta = 8 x 2^-14 (en unites p12 x st), poids initiaux
(0,79 ; 0,21 ; 0 ; 0), un jeu de poids par famille de decisions et rang de l'exposant.
Contextes ajoutes (information deja decodee) :
- interieur : voisins (u-1, v) et (u, v-1) du meme bloc, zone de frequence (u + v), seau de l'echelle 7.1 ;
- non nuls 7x7 : non nuls du bloc haut et du bloc gauche separes (le 1er modele n'a que leur moyenne) ;
- non nuls d'un bord : non nuls de l'autre bord (deja code), energie sum |p_k| de la prediction 7.2 ;
- valeurs d'un bord : activite sum_v |X(v, u)| de la meme frequence dans l'interieur du bloc ;
- DC : nombre de non nuls de l'interieur et des bords (texture : la continuite predit moins bien).
Un contexte fin non encore vu part de la probabilite du contexte grossier (a priori hierarchique).
- (v3) DC : longueurs binaires des residus DC des blocs haut et gauche (energie d'erreur locale, comme 2) ;
- (v3) signes : un 2e modele par signe, melange : interieur = signes de A et L au meme coefficient (correlation
  des phases d'une meme frequence entre blocs voisins) ; bords = signe de N au meme coefficient et du premier
  coefficient interieur de la meme frequence ; DC = signe de pt - pl et signes des residus DC voisins ;
- (v3) mantisses : 2 bits de tete melanges avec un modele indexe par l'echelle (seau de m 7.1, de |p| 7.2, ou
  desaccord ux du DC) : dans une octave [2^(e-1), 2^e), la pente de la densite depend du rapport 2^e / echelle.

## 8. RAW compressé de Sony (compression TIFF 32767)

**Modèle du format.** Une ligne est une suite de blocs de 128 bits (petit-boutiste). Un bloc porte 16 pixels de
même couleur (une colonne sur deux d'une plage de 32) : max (11 bits), min (11), indice du max (4), indice du
min (4), puis 14 écarts de 7 bits pour les autres positions, dans l'ordre des indices. Un pixel vaut
min + (écart << s), où s est le plus petit entier de [0, 4] tel que (max − min) < 128 · 2^s.

**Bijection.** 11 + 11 + 4 + 4 + 14 × 7 = 128 : les champs couvrent exactement le bloc. Coder les champs
(et non les pixels) reproduit donc chaque octet, quel que soit le contenu, même un bloc « illogique ». Les pixels
reconstruits ne servent qu'à fabriquer les contextes : une erreur de modèle coûte des bits, jamais l'exactitude.

**Prédiction.** Pour le min et l'étendue r = max − min : prédicteur médian sur les blocs de même couleur à gauche
(b − 2), au-dessus (ligne − 2) et en haut à gauche. Pour un écart : on prédit le pixel par
p = (2 · med(g, h, hg) + g + hd) / 4 (g gauche, h haut, hg haut-gauche, hd haut-droite, même couleur), borné à
[min, max], puis on le ramène à l'échelle des écarts : ê = arrondi((p − min) / 2^s), borné à [0, 127]. On code
le résidu écart − ê.

**Prédiction entre couleurs (flux version 2).** Le capteur est une mosaïque de Bayer 2 × 2 (deux verts, un rouge,
un bleu). La ligne r − 1, déjà décodée, porte les autres couleurs. Deux prédicteurs s'ajoutent à p1 (ci-dessus) :
p2 = moyenne des deux voisins diagonaux de la ligne r − 1 (de même couleur pour les verts) et p3 = g + (a − ag),
où a et ag sont les pixels de la ligne r − 1 à la colonne du pixel et deux colonnes à gauche (la variation d'une
couleur voisine corrige la prédiction horizontale). Pour chacune des 4 positions du motif 2 × 2, on tient une erreur
absolue moyenne à oubli exponentiel E_k (facteur 31/32) de chaque prédicteur ; la prédiction est la moyenne pondérée
par w_k = 1 / E_k² (pondération inverse de la variance si l'erreur est laplacienne d'échelle E_k). Le codec n'a pas
besoin de connaître l'ordre des couleurs du capteur : les poids l'apprennent. Le contexte d'activité ajoute
min_k E_k. Gain mesuré : −0,6 % à −3,2 % de plus selon le boîtier. Les flux de version 1 (MaiRaw 0.3) restent
décodés par la méthode d'origine.

**Codage.** Résidu signé binarisé (nul ? signe, exposant d'Elias-gamma en unaire, premier bit de mantisse), chaque
décision avec une probabilité adaptative (section 4) et le codeur d'intervalle (section 6). Contextes : pour un
écart, (s, ⌊log2⌋ de l'activité locale |g − hg| + |h − hg| ramenée à l'échelle 2^s) ; pour le min, l'écart
entre voisins ; pour l'étendue, l'étendue prédite ; indices du max et du min par arbre binaire de 4 bits,
conditionnés par l'indice du max du bloc de gauche (pour le max) et par le max (pour le min).

**Parallélisme déterministe.** L'image est coupée en 16 bandes indépendantes (nombre fixe : le flux ne dépend pas
du nombre de fils). Chaque bande est décodée et comparée à l'original avant d'être acceptée.

**Mesures (photos CC0 de raw.pixls.us).** A7 IV −22 %, A7R V −25 %, A6400 −23 %, A7 III −15 % sur le fichier
entier (version 2), environ 0,9 s par fichier.
