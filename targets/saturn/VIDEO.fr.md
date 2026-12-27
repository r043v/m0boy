# Affichage Saturn

Depuis la racine du dépôt, avec une image disque et un BIOS compatibles
conservés hors du dépôt, lancer la fenêtre avec les commandes suivantes.

```sh
cmake --build build --target saturn_host
build/bin/saturn_host "$CUE" --bios "$BIOS" --window
```

La fenêtre conserve le format 4:3 lors des changements de résolution.
Un passage de 352 × 224 à 704 × 224 double le nombre de points horizontaux
sans élargir la scène. Les captures conservent leurs dimensions natives.

## Comparer les moteurs

- Par défaut, la fenêtre utilise Vulkan si disponible.
- `DEEPEEL_SATURN_VDP1_VULKAN=0` confie les sprites au CPU et conserve la
  composition Vulkan. Cette combinaison permet d’isoler le dessin VDP1.
- `DEEPEEL_SATURN_VIDEO=software` confie aussi la composition au CPU.
- `DEEPEEL_SAT_SOUND_WRITE=1` active les écritures différées en RAM son
  comme dans deepeel. Garder la même valeur pour comparer deux rejeux.
- `DEEPEEL_SATURN_MAX_FRAMES=N` quitte la boucle de jeu après N trames
  (mesures, dumps d’état en fenêtré via `SATURN_STATE_DUMP`).
- `DEEPEEL_SAT_VAUDIT=1` cumule, côté hôte, le temps passé dans
  l’émulation, la présentation, les scans de transfert, les attentes de
  fence et les reprises du tampon image, et imprime les totaux à la
  fermeture (section suivante).
- `DEEPEEL_SATURN_CAPTURE_FRAMES="300,600"` avec
  `DEEPEEL_SATURN_CAPTURE_PREFIX=dir/prefix` écrit à chaque trame listée
  deux PPM : `prefix-gpuNNN.ppm` (composition Vulkan,
  `saturn_vulkan_capture`, fenêtre 320 × 224) et `prefix-swNNN.ppm`
  (rendu logiciel sur la même vue VBlank-in), pour comparer les pixels.

## Audit de la voie Vulkan (20 décembre 2026)

Relevés sur NiGHTS (BIOS réel, attract puis jeu, 1 500 trames en fenêtre,
`DEEPEEL_NO_PACE=1`, RADV Rembrandt — iGPU UMA, gouverneur powersave : les
temps mural varient, les compteurs internes `DEEPEEL_SAT_VAUDIT` sont la
référence). Ce qui suit décrit l’état **avant** le travail du jour, puis ce
qui a bougé.

Ce que la voie Vulkan gardait sur le CPU par trame, avant :

1. **Scan de transfert VDP2** (`upload_changed` sur 512 KiB de VRAM + 4 KiB
   de CRAM + 512 o de registres) : 45–58 µs par trame mesurés, dont la
   quasi-totalité est le `memcmp` des pages non modifiées (1 à 3 pages de
   4 KiB changent par trame). Les pages sales partent par régions
   concaténées ; pas de re-téléversement complet.
2. **Journal de vue VBlank** (`saturn_display_begin`/`end` autour du
   transfert) : 14 à 26 octets annulés/restaurés par trame en moyenne
   (maximum observé 10 841 sur une trame de chargement), soit ~0,1 µs par
   entrée : coût moyen négligeable.
3. **Scan VDP1 à chaque départ de liste** : 512 KiB comparés (~15–45 µs)
   pour ne téléverser que les pages sales de la VRAM commande (973 pages
   sur 538 listes ici).
4. **Marche de chronométrage VDP1** : reste volontairement sur CPU — elle
   porte les coûts cycles exacts (16 par fetch + coût pixel du
   rasteriseur) et l’interruption Draw End ; en mode GPU elle ne trace
   plus les pixels mais parcourt exactement les mêmes pas.
5. **Reprises du tampon image** : quand le SH-2 relit $05C80000, une
   copie GPU→CPU de 256 KiB. Avant correction, le mapping iGPU choisi
   était `DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT` sans `HOST_CACHED` :
   la lecture CPU du mapping non caché tombait à ~0,25 Mo/s — **deux
   reprises valaient 0,8 à 2,0 s par run** (mesuré). C’était le plus gros
   coût CPU caché de la voie.
6. **Fenêtres, sprite window, composition** : tout est déjà dans
   `vdp2.comp` côté GPU ; le CPU ne fait que téléverser.
7. **Présentation** : 0,15–0,33 ms hôte par trame (acquire + submit +
   present), attentes de fence cumulées 5–108 ms par run : la composition
   GPU chevauche déjà l’émulation de la trame suivante, le CPU ne bloque
   que sur la fin de compose (~0,1–0,4 ms) aux points d’échange.

Ce qui a été déplacé vers le GPU ou corrigé :

- **Mapping hôte caché sur iGPU** : l’ordre d’essai de `open_buffer`
  préfère désormais `HOST_CACHED` (avec puis sans `DEVICE_LOCAL`) avant le
  variant non caché. Sur UMA la mémoire hôte cachée est pleine vitesse
  côté GPU ; les reprises passent de ~1 s à ~0,03 ms les 256 KiB.
- **Effacement VDP1 rejoué sur GPU** : l’effacement automatique (EWLR/EWRR
  + EWDR, quirk de la rangée en do-while, wrap 256 du mode 8bpp+rotation)
  est enregistré au hook d’échange puis rejoué dans `vdp1.comp` (mode
  Erase, un appel par rangée) **dans la soumission suivante qui touche le
  slot** — départ de liste ou composition de la trame —, toutes deux déjà
  derrière la fence : l’échange ne paie plus aucune attente. Le remplissage
  CPU reste l’autorité (l’état doit rester exact) ; le slot GPU suit sans
  recopier 256 KiB par trame.
- **Initialisation du slot depuis son contenu** : `vdp1.comp` initialise
  ses lignes depuis le tampon image GPU existant au lieu de zéro — les
  pixels non dessinés et les mélanges « demi-fond » lisent le contenu
  réellement effacé, et un slot non résident démarre d’une copie du tampon
  CPU. Avant, le shader écrasait tout à 0x0000 : les dumps d’état différaient
  de 207 488 octets (zones jamais affichées à 0xFFFF chez le CPU).
- **Règles de résidence/synchronisation** : l’effacement garde le slot
  résident (le GPU est l’autorité du contenu dessiné) ; un OVERWRITE du bus
  synchronise d’abord le slot puis rend le tampon au CPU ; une reprise sur
  un slot avec effacement en attente rejoue le remplissage avant la copie.
- **Géométrie de compose sur les registres VBlank-in** : la taille du
  cadre et le bit d’affichage venaient des registres de fin de trame alors
  que le shader lit l’instantané de la vue ; un jeu qui change le dot-clock
  en VBlank (NiGHTS passe en 352 points) produisait une compose
  désalignée. Les deux lisent désormais la même source.
- **Fuite d’objet** : `allocate_buffer` détruit désormais son `VkBuffer`
  quand aucun type de mémoire ne convient (un `VkBuffer` fuyait à
  l’initialisation ; la validation Khronos le signalait).

Preuves (commandes exactes dans l’historique de session) :

- **État machine identique** : dumps `SATURN_STATE_DUMP` après 1 500
  trames en fenêtre — Vulkan complet (A) vs `DEEPEEL_SATURN_VDP1_VULKAN=0`
  (B) vs `DEEPEEL_SATURN_VIDEO=software` (C) : B == C octet pour octet,
  A == B à un octet près, `vdp1_gpu` (offset 4 224 274), marqueur hôte du
  chemin GPU, invisible de la machine. Avant correction : 207 488 octets
  de framebuffer différaient entre A et B.
- **Pixels** : captures `n-gpuNNN.ppm` vs `n-swNNN.ppm` aux trames 600,
  900, 1000, 1100, 1200, 1300, 1400 — identiques en 600, et (fenêtre
  commune 320 × 224) en 900, 1000, 1100, 1400 ; différences en 1200
  (6 337 px) et 1300 (2 177 px) confinées aux rangées 59–168, la bande
  RBG0 du jeu (tables de coefficients par point, que seul Vulkan
  applique). Le rendu logiciel suit les registres de fin de trame : en
  jeu il sort 352 × 224 quand la compose Vulkan sort les 320 × 224 de la
  vue VBlank-in. (Une mesure intermédiaire montrait 24 % de différence en
  trame 300 ; elle venait de la géométrie de compose encore prise sur les
  registres de fin de trame — corrigée depuis, la trame 300 est
  identique.)
- **Validation Khronos** : 400 trames avec `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`
  : zéro VUID après la correction de fuite (une fuite signalée avant).
- **Mur, médianes de 5 runs de 1 500 trames** (même session, charge de
  fond variable) : Vulkan complet 21,5 s → 19,9 s ; `task-clock` sous
  perf 22,3 s → 19,5 s ; `instructions:u` quasi identiques (~179 G, le
  travail CPU d’émulation ne change pas — le gain est du temps rendu, pas
  des instructions). `DEEPEEL_SATURN_VDP1_VULKAN=0` (20,2 s) et
  `software` (23,7 s) ne bougent pas hors du bruit : leurs chemins ne
  changent pas.
- **Construction du projet généré** : `m0recomp --system saturn
  --target desktop` avec le profil de la campagne (9 448 mots) génère un
  projet qui construit avec `SATURN_LTO=ON` + `M0BOY_LTO=ON`
  (`-flto`/`-flto=auto` au lien) et `M0BOY_ARCH=auto` → `-march=x86-64-v3`
  (vérifié : `-flto -O3 -march=x86-64-v3 -ffp-contract=off` dans les
  commandes, code AVX2 dans le binaire). `SATURN_PBO` (GENERATE|USE) est
  câblé de la même façon ; non exercé ici.

Ce qui reste délibérément sur le CPU :

- La marche de chronométrage VDP1 (coûts cycles exacts, contractuel).
- Le scan `memcmp` des 516 KiB VDP2 par trame (~50 µs) : sans crochet
  d’écriture sur le bus (hors périmètre autorisé), c’est le détecteur de
  pages sales ; il ne téléverse que le nécessaire.
- Le journal de vue VBlank (annulation/restauration CPU) : 14–26 entrées
  par trame en moyenne sur NiGHTS, ~0,1 ms sur la pire trame observée —
  le reporter dans le transfert coûterait plus que ça ne gagne.
- Un fil de présentation (double tampon d’instantanés VRAM/CRAM/registres
  + framebuffer) a été écarté : la présentation ne coûte que 0,15–0,33 ms
  hôte par trame et la compose chevauche déjà l’émulation ; le fil
  ajouterait une copie d’instantané de ~770 Ko par trame pour gagner
  moins que l’attente résiduelle (~0,1–0,4 ms). Si la compose GPU devient
  un jour bloquante (voir ci-dessous), c’est là qu’il faut revenir.
- La capture (`capture.comp`) garde sa fenêtre fixe 320 × 224 (contrat de
  `SATURN_VULKAN_CAPTURE_BYTES`) : au-delà, elle emballe la sous-fenêtre
  gauche de la compose.

Piste suivante identifiée, non engagée : la compose `vdp2.comp` coûte
~10–11 ms GPU par cadre composé sur cet iGPU (mesuré par l’attente que
paierait un travail soumis à l’échange de trame, ~11,3 ms après la
présentation). Le shader relit ~40 mots de registres par pixel et évalue
RBG0 par point ; une pré-passe qui calcule les constantes de trame
(actifs, priorités, fenêtres, motifs de cycles) dégagerait la majorité du
temps GPU — mais restructurer le shader remet en cause la preuve
octet-octé, donc c’est documenté plutôt que fait.

### Complément du 20 décembre (relecture) : `SATURN_VDP1_ERASE`

La relecture du commit a relevé que `SATURN_VDP1_WRITE` servait à trois
choses : l’effacement automatique (`saturn_devices.c`), chaque octet que le
bus range dans la fenêtre tampon ($05C80000, `saturn_bus.c`) et l’annonce
« le rasteriseur logiciel va dessiner ici » d’une liste refusée par le
périphérique vidéo (`saturn_vdp.c`). Le chemin Vulkan ne rejouait l’effacement
que sur WRITE et conservait la résidence du slot : après un octet écrit par le
bus, l’octet restait dans le tableau CPU sans jamais rejoindre le slot (le
dessin GPU suivant repeignait par-dessus et la reprise READ écrasait l’octet) ;
après une liste refusée, le slot restait résident avec son ancien contenu.
NiGHTS ne traverse aucun de ces chemins en 1 500 trames, d’où des dumps justes.

Correction : `SaturnVdp1Access` gagne `SATURN_VDP1_ERASE`, émis par le seul
site d’effacement automatique. Le backend Vulkan fait alors : ERASE = enregistre
le remplissage GPU et garde le slot résident (comportement précédent) ; READ,
WRITE et OVERWRITE rejouent d’abord un effacement en attente puis tirent le slot
dans le tableau CPU s’il n’est pas synchronisé ; WRITE et OVERWRITE rendent
ensuite la résidence au tableau CPU (le prochain départ GPU le téléverse), comme
avant le commit. Le wrapper de la fenêtre ne rejoue l’effacement que sur ERASE.
Les dumps A/B/C de la section précédente ont été refaits après correction :
B == C, A == B hors le marqueur `vdp1_gpu`.

## Listes de dessin et composition

Le VDP1 aligne les cibles de saut sur 32 octets. Un appel imbriqué conserve
la première adresse de retour. Les sommets sont signés sur 13 bits et
l’origine locale sur 11 bits. Pour une liste instantanée, les moteurs CPU
et Vulkan détectent les cycles en suivant l’adresse de commande et le
retour éventuel. Le plafond de 8 192 commandes demeure. Sur CPU, le
découpage des segments préserve les codes de fin de texture et le pixel
voisin d’une diagonale.

Le rendu logiciel applique les fenêtres rectangulaires ou par ligne,
la transformation affine du fond RBG0 et l’addition des couleurs des
fonds. Ces fonctions couvrent la scène testée dans NiGHTS. Pour les
tables de coefficients de rotation, RBG1 ou le mélange pondéré, utiliser
Vulkan. Le rendu logiciel ne couvre pas encore ces effets.

## VDP1 en Vulkan derrière le fil de dessin (23 décembre 2026)

`DEEPEEL_SATURN_VDP1_VULKAN` choisit qui dessine le VDP1 dans la fenêtre : `0` le CPU, sur un second fil ;
`1` le GPU, alimenté par ce même fil (défaut depuis le 24 décembre 2026, sauf si Vulkan est lui-même calculé par le CPU) ; `list` l'ancien shader, qui lit lui‑même la liste de commandes.

- **Fonctionnement** (`video/saturn_vulkan_vdp1.h`) : le fil lit les commandes et remet les formes au GPU par lots,
  quatre en vol au plus. Une page de VRAM modifiée après avoir servi ferme le lot. La machine n'attend que si le SH‑2
  lit ou écrit le tampon d'image.
- **Shaders** : `vdp1_rows.comp` calcule une fois les extrémités de chaque ligne de quad ; `vdp1_shapes.comp` dessine
  par blocs de 64×8 pixels ; `vdp1_draw.glsl` porte le tracé, partagé avec `vdp1.comp`.
- **Exactitude** : `tests/saturn_vdp1_gpu_test.c` compare tous les pixels au tracé logiciel sur des listes
  aléatoires, avec écritures en VRAM pendant le tracé, effacements et accès au tampon. 0 écart avec Radeon (RADV) et
  avec llvmpipe. Les anciens écarts venaient des lignes parcourues à l'envers hors du clip (`swapped`), oubliées.
- **Coût** (NiGHTS, observation de l'outil sur Radeon intégrée) : 1,1 ms de GPU par lot, contre 4,6 au premier essai.
  Le gain vient du calcul (moins de divisions et de lignes visitées, tuiles de 8 colonnes, formes rangées par bloc) ;
  passer la VRAM en mémoire locale du GPU n'a rien changé.
- **À la taille d'origine, égalité** (24 décembre 2026, NiGHTS, 9 000 trames sans limite, fenêtre 320 × 240, trois passages
  alternés) : 15,1 / 13,4 / 18,9 s avec le CPU, 14,3 / 14,2 / 18,5 s avec le GPU, 30 à 35 s avec `list`.
- `DEEPEEL_SAT_VAUDIT=1` donne le temps GPU de chaque partie des lots. Sur un écran virtuel (Xvfb, `MESA_VK_WSI_DEBUG=sw`), `pump`
  et `present` d'une grande fenêtre comptent aussi la copie de l'image par la connexion X : `pump` passe de 0,01 ms par trame en
  320 × 240 à 0,57 ms en 1920 × 1080.

## Image agrandie : `SATURN_SCALE` (23 décembre 2026)

`SATURN_SCALE=2` à `8` fait dessiner à la fenêtre 2 à 8 points par point Saturn, dans chaque sens ;
`SATURN_SCALE=window` choisit le facteur d'après la hauteur du bureau, `SATURN_SCALE=auto` le change en cours de jeu
d'après la charge du GPU (voir « Qualité maximale »). Par défaut : 1, l'image de la console.

- **Ce qui gagne en finesse** : les polygones et les lignes de texture du VDP1, le tramage, les fonds agrandis ou tournés
  du VDP2 (défilement, zoom, RBG). Les textures gardent leurs texels carrés, sauf avec
  `SATURN_FILTER=1`. Les fenêtres, tables de lignes et mosaïques
  restent au point de la console.
- **La machine ne voit rien** : chaque lot est dessiné deux fois, dans le tampon d'image exact du VDP1, que le SH‑2
  relit, et dans une copie agrandie, pour l'œil seulement. Ce que le bus écrit dans le tampon est reporté point par point.
- **Mêmes shaders** : `SCALE` est une constante de spécialisation ; à 1, le code et les pixels ne changent pas. Un quad
  va du début de son premier point à la fin de son dernier, donc deux voisins restent jointifs.
- L'option fait passer le dessin du VDP1 au GPU (`DEEPEEL_SATURN_VDP1_VULKAN=1`) ; sans Vulkan elle est sans effet.
- **Lots bornés** : un pilote réinitialise un GPU occupé trop longtemps par un même envoi. `large_cost()` estime le prix de
  chaque forme (ses points, et pour un quad croisé ou replié toutes ses lignes) et coupe les lots en conséquence.
- **Lignes proches** : dans un quad convexe, une tuile de 8 × 8 points trouve par dichotomie les seules lignes de texture qui
  la touchent (`nearRows()`, `vdp1_draw.glsl`) au lieu de les parcourir toutes. Même code à ×1, donc couvert par les tests
  d'égalité avec le tracé logiciel. Les formes trop fines, croisées ou repliées gardent le parcours complet.
- **Tests** : `saturn_vdp1_gpu_large` (×3) vérifie rectangles, effacements et écritures du bus dans l'image agrandie, et
  que l'image exacte reste celle du tracé logiciel.
- **Coût** (NiGHTS, 6 000 premières trames du film, fenêtre cachée sans limiteur, Radeon intégrée, observations de
  l'outil) : 26,6 s à ×1 (VDP1 sur le CPU), 29,9 s à ×2, 42,7 s à ×3, 58,6 s à ×4, soit 226, 201, 141 et 102 images/s.
- **Codes de fin de texture** : `vdp1_rows.comp` cherche une fois par ligne la colonne où le second code arrête le tracé ;
  avant, chaque tuile reparcourait la ligne depuis son début, au point de bloquer le GPU à ×3 sur un seul quad géant.
  Les listes aléatoires se dessinent 7 fois plus vite à ×2.
- Avec `DEEPEEL_SATURN_CAPTURE_FRAMES`, l'image agrandie est écrite dans `prefix-xN-NNN.ppm`.

### Dessin depuis la forme du dessus (24 décembre 2026)

`vdp1_shapes.comp` parcourt la liste d'un bloc en partant de la dernière forme et s'arrête quand ses 8 points ont leur couleur.
Une forme semi-transparente (bit 0 de PMOD) a besoin de ce qui est dessous : le parcours s'arrête à elle, et le reste est dessiné
dans l'ordre de la liste pour les points encore libres. Les tests `saturn_vdp1_gpu*` donnent la même image que le processeur.

Présentation par trame, 1920 × 1080, qualité max, film NiGHTS, meilleur temps des essais (machine chargée par un autre programme,
mesures dispersées) : ×2 3,91 → 3,57 ms, ×3 7,34 → 6,44 ms, ×5 9,78 → 9,35 ms. ×2 et ×5 : 4 essais de 1 800 trames ;
×3 : 4 essais de 2 500 trames.

### Image agrandie dessinée par le GPU (24 décembre 2026)

L'image propre de la machine reste calculée au point près par les shaders de calcul, car le jeu peut la relire. L'image agrandie
et l'image intermédiaire de `SATURN_SMOOTH`, elles, ne servent qu'à l'œil : le GPU les dessine avec son propre rastériseur
(`video/saturn_vulkan_raster.h`, `shaders/vdp1_raster.vert`, `vdp1_raster.frag`).

- Une image RGBA de 8 bits par composante, une couche par image. Une couleur est stockée en RVB avec un alpha de 1/2, un code de
  palette en deux octets avec un alpha nul. Les trois cas du VDP1 deviennent ainsi trois modes de mélange fixes : opaque,
  demi-transparence, ombre. La demi-luminance est une division dans le shader.
- Une forme est une instance de deux triangles ; un quad croisé ou creux est une grille de 8 × 8. Le texel vient de l'inverse du
  plaquage bilinéaire du VDP1, donc sans la cassure entre les deux triangles.
- `vdp1_stops.comp` cherche d'avance le second code de fin de chaque rangée de texture.
- `vdp1_store` apporte ce que le bus a écrit ; les effacements sont des rectangles.
- Chaque bord est élargi d'un peu moins d'un demi-point agrandi : sans cela, des points manquaient entre deux quads voisins.

`SATURN_RASTER=0`, ou une file Vulkan sans dessin, reprend les shaders de calcul. Les images des deux chemins ne sont pas
identiques (bords, filtrage sur 8 bits au lieu de 5) : sur onze captures ×3 de NiGHTS, l'écart moyen est de 0 à 3,7 sur 255.

NiGHTS, 3 000 trames, fenêtre 1920 × 1080, qualité maximale, Radeon intégrée, en secondes :

| | ×3 avant | ×3 après | ×6 avant | ×6 après |
|---|---|---|---|---|
| image agrandie | 4,57 | 0,33 | 20,5 | 0,94 |
| image intermédiaire | 4,60 | 0,33 | 20,2 | 0,94 |
| fonds et composition | 9,2 | 11,0 | 29,3 | 36,8 |
| total | 30,2 | 24,8 | 80,9 | 51 à 53 |

La composition coûte plus cher en lisant une image qu'un tampon ; la compression de l'image n'y est pour rien
(`RADV_DEBUG=nodcc` ne change rien).

### Essai abandonné : garder les fonds décodés

Décoder chaque fond une fois à la taille d'origine, puis relire ce résultat dans l'image agrandie, est plus lent : 9,8 s au lieu de
9,0 à 9,15 s en ×3, et 31,0 s au lieu de 28,8 s en ×6. Le décodage n'est donc pas le coût principal de la composition.

## Désentrelacement : `SATURN_DEINTERLACE` (26 décembre 2026)

En double densité (TVMD bits 6‑7 = 3) avec le dessin entrelacé du VDP1 (FBCR DIE), chaque frame buffer ne porte que les lignes
d'une trame, et les sprites sont doublés en hauteur. `SATURN_DEINTERLACE=1` (éteint par défaut) reprend les lignes de l'autre
trame à l'image précédente, conservée par la vidéo (l'autre buffer est alors en cours de redessin). Les lignes restent doublées
à la première image, quand la même trame est dessinée deux fois de suite ou quand une image n'a pas été composée. Un objet qui
bouge montre un effet de peigne. L'image agrandie (`SATURN_SCALE`, `SATURN_WIDE`) est tissée aussi : ses sprites sont alors ceux du tracé logiciel, aux points
de la machine (deux fois plus gros horizontalement qu'un sprite agrandi par le GPU), les fonds restant à l'échelle. Le VDP1 sur
le GPU n'a pas le dessin entrelacé : avec ou sans cette option, les listes dessinées avec DIE le sont par le logiciel.

## Qualité maximale : `SATURN_QUALITY=max` (23 décembre 2026)

`SATURN_QUALITY=max` allume tout ce qui suit d'un coup ; chaque option posée à part l'emporte.

| Option | Avec `max` | Effet |
|---|---|---|
| `SATURN_SCALE` | `auto` | de ×1 à ×8, selon ce que la scène coûte au GPU |
| `SATURN_WIDE` | `window` | les marges prennent la forme du bureau |
| `SATURN_FILTER` | `1` | les textures du VDP1 et les fonds du VDP2 sont mélangés entre texels voisins |
| `SATURN_MESH` | `alpha` | le tramage mesh devient une vraie transparence |
| `SATURN_VDP2_SCALE` | `2` | les fonds à ×2 au plus, les sprites à l'échelle de l'image |
| `SATURN_SMOOTH` | `1` | 60 images par seconde, une trame de latence (`SATURN_SMOOTH=0` pour s'en passer) |
| `SATURN_UPSCALE` | `1` | l'image est agrandie à la taille de la fenêtre le long de ses contours |

- **Facteur automatique** (`follow_load()`) : le temps GPU est suivi en permanence. Au-dessus de 180 % d'une trame sur 2 trames, ou de 130 % sur 4,
  il descend tout de suite, d'autant de crans que nécessaire. Sinon, toutes les 20 trames : deux mesures de suite au-dessus de
  90 % font baisser d'un cran ; sous 55 % pendant un moment, il essaie un cran de plus. On n'extrapole pas la hausse, car un
  GPU peu chargé baisse son horloge et paraît plus lent. ×1 est flou dans une grande fenêtre : il ne sert que si ×2 dépasse 100 %.
  Un essai raté double l'attente avant le suivant. Le plafond est un point dessiné par point de la fenêtre, arrondi au-dessus
  (×5 en 1080 lignes), ou deux jusqu'à ×4 dans une petite fenêtre. Avant, le plafond était de 2 points et la réaction de 40 trames : ×7 atteint dans une grande
  fenêtre, puis 181 à 224 % à la première scène lourde.
  Le facteur ne change qu'au début d'une image du VDP1 ; ce qu'elle contenait est repris de l'image exacte.
- **Dernière passe** (`shaders/present.frag`) : noyau de 4 × 4 pixels, allongé dans le sens du contour, borné aux quatre
  pixels voisins (pas de halo). Tout se fait sur le GPU, à chaque image, sans texture préparée. Elle ne sert que si l'image
  est agrandie et tient dans la fenêtre ; sinon la copie simple d'avant revient.
- L'état de la machine et les pixels que le SH‑2 relit ne changent pas.
- **Test** : `saturn_vdp1_gpu_quality` change de facteur à chaque image, avec filtre, image large et images intermédiaires.
- **Fonds filtrés** (`filtered()`, `vdp2.comp`) : chaque plan visible mélange ses quatre texels les plus proches, NBG et RBG. Un texel
  transparent, d'une autre priorité ou d'un autre calcul de couleur garde la couleur du centre : les contours ne bougent pas.
  Une mosaïque reste carrée. Un plan tourné est aussi interpolé entre deux lignes. Seuls les plans affichés, un ou deux par point,
  sont filtrés.
- **Fonds moins chers** : les accès VRAM se comptent bit à bit et non créneau par créneau, et un plan qui ne peut pas dépasser le sprite
  posé dessus n'est plus lu. NiGHTS, 3 000 trames, ×3, Radeon intégrée, présentation par trame, trois essais, machine chargée :
  6,5 / 6,9 / 7,6 ms avant, 8,8 / 6,8 / 6,6 ms avec le filtre. L'écart se perd dans la dispersion.
- **Test** : `saturn_vdp2_gpu` compose des scènes aléatoires (plans, cases, bitmaps, zooms, tables de lignes, rotation, fenêtres,
  décalages de couleur) avec le tracé logiciel et avec Vulkan : aucun pixel ne diffère. Il a fait corriger le tracé logiciel,
  qui bornait le zoom à 3,99 et l'ignorait pour les fonds à cases. Les effets du VDP2 que le tracé logiciel connaît sont
  listés dans « Effets d'écran du VDP2 ». `saturn_vdp2_gpu_test N 1 hash` compare deux versions du shader.
- Reste à faire : les sommets du VDP1 restent sur la grille de la console.

Mesures (NiGHTS, fenêtre cachée de 640 × 480 sans limiteur, Radeon intégrée, observations de l'outil) :

| Essai | Avant `nearRows()` | Après |
|---|---|---|
| ×2, 2 001 trames, dessin sur le GPU | 4,56 s | 3,55 s |
| ×4, 2 001 trames, dessin sur le GPU | 15,6 s | 10,4 s |

Sur 4 001 trames : ×4 fixe, 47,7 s avec ou sans la dernière passe, qui n'agit pas ici car l'image dépasse la fenêtre ;
`auto`, 38,7 s (103 images par seconde), entre ×2 et ×4 dans les scènes de jeu. Prix de la passe en Vulkan logiciel, à ×1 :
environ 1 ms par trame.

## Effets d'écran du VDP2 (27 décembre 2026)

`saturn_vdp2_effects` compose des scènes construites dont les couleurs attendues viennent du manuel VDP2 (ST-058-R2) ;
`saturn_vdp2_gpu` vérifie ensuite que le logiciel et Vulkan donnent les mêmes points sur des scènes aléatoires. Le tracé
logiciel a deux compositeurs compilés à part : le simple, et le général, pris seulement quand un registre demande un effet.

- **Calcul de couleur** (chapitre 12) : par taux (image du dessus ou seconde image, `CCRTMD`) ou par addition, conditions des
  sprites (`SPCTL`, `CCRS`), fenêtre de calcul, calcul étendu. La condition « bit de poids fort » d'un sprite regarde la
  donnée couleur (mémoire couleur), pas le mot du sprite (le shader se trompait). L'écran du fond n'a pas de bit
  d'activation : le bit 15 de `CCCTL` est celui de la gradation.
- **Ombres** (chapitre 14) : ombre normale (tous types, donc la priorité des types 8 à F est lue), ombre de sprite et
  ombre transparente par le bit de poids fort (types 2 à 7, `TPSDSL`), `SDCTL`, après le calcul de couleur et le décalage.
  Le shader corrigé aussi : l'ombre venait avant le décalage, une ombre transparente dessinait la couleur 0, une ombre de
  sprite cachée et un sprite de priorité 0 assombrissaient les fonds, comme une ombre coupée par la fenêtre.
- **Priorité et calcul spéciaux** (11.2 et 12.3) : par écran, par caractère, par point (codes spéciaux A et B) et, pour le
  calcul, par le bit de poids fort de la couleur.
- **Écran de ligne** (7.1 et 11.3) : couleur unique ou par ligne, `LNCLEN`, son taux (`LCCCRT`) et le calcul étendu.
- **Mosaïque** (4.11) : par écran, verticale et horizontale sur NBG0 à NBG3, horizontale seule sur les plans tournés, taille
  verticale doublée en double entrelacement, sans défilement vertical par cellule. Le shader corrigé sur ces trois points.
- **Absent du tracé logiciel** : la gradation (`BOKEN`).

## Image large : `SATURN_WIDE` (23 décembre 2026)

`SATURN_WIDE=16:9` montre 58 points de plus de chaque côté d'une image de 352 ; un nombre seul donne les points voulus,
`window` les tire de la forme du bureau, au plus 80 (le tampon du VDP1 a 512 colonnes). Se combine avec `SATURN_SCALE`. Par défaut : 0, l'image de la console.

- **La machine reste exacte** : comme pour l'image agrandie, seule la copie faite pour l'œil a des marges. `MARGIN` est
  une constante de spécialisation des mêmes shaders ; à 0, rien ne change.
- **VDP1** : tout est décalé de la marge ; un découpage qui touche un bord de l'écran laisse passer sa marge.
- **VDP2** : les plans continuent dans les marges. Une fenêtre qui touche un bord couvre sa marge ; une fenêtre réduite à
  la première ou à la dernière colonne, façon courante de la fermer, devient vide (sinon : un trait vertical dans l'image).
- **Le jeu** n'envoie pas ce qu'il croit hors champ. Les fichiers `games/*.edits` retouchent ses tests, voir ci-dessous.
- **Limites** : les menus et le bandeau restent au centre ; ce que le jeu laisse hors de l'écran peut apparaître dans les
  menus ; l'effacement en mode rotation n'est pas élargi ; sans Vulkan, l'option est sans effet.
- **Test** : `saturn_vdp1_gpu_wide` (×2, 16:9), rectangles jusque dans la marge gauche, effacements et écritures du bus.

### Retouches d'un jeu (`games/*.edits`)

Un fichier `saturn-edits-v1` se passe à `m0recomp` avec les profils. Chaque ligne : adresse, mot attendu, puis le C qui
remplace l'instruction, ou qui la suit après `@`. Le mot attendu empêche d'appliquer la retouche à un autre code ; l'outil
annonce « edits X of Y ». `port_wide` est la marge en points : à 0, `games/nights.edits` (20 retouches) rejoue le film
complet de NiGHTS à l'identique (69 106 trames comparées).

## Tramage en vraie transparence : `SATURN_MESH=alpha`

Les jeux simulent la transparence avec le mode « mesh » du VDP1 (un point sur deux). `SATURN_MESH=alpha`, compris dans
`SATURN_QUALITY=max`, dessine ces formes en entier dans une seconde cible de rendu de l'image agrandie ; `vdp2.comp` mélange
à moitié ce point avec ce qui est visible dessous, sprite ou fond. Les codes de palette restent exacts, et l'image que le
jeu relit ne change pas. Demande le rastériseur, `SATURN_SCALE` à 2 ou plus, et la fonction Vulkan `independentBlend`.
Une ombre en mesh garde son tramage, et deux formes mesh superposées ne montrent que la dernière.

## Fonds moins fins que les sprites : `SATURN_VDP2_SCALE`

`SATURN_VDP2_SCALE=2`, compris dans `SATURN_QUALITY=max`, calcule les fonds du VDP2 à deux points par point au plus ; les
sprites gardent l'échelle de l'image. Chaque invocation cherche les fonds une fois puis pose les sprites sur tous les points
de sortie de son point de fond (`vdp2.comp`, `SPLIT`). Sans l'option, les fonds suivent l'échelle de l'image.

NiGHTS, 6 000 trames, 1920 × 1080, Radeon intégrée, shader spécialisé prêt (observations de l'outil) : qualité max, 69 s
avant contre 50 s (composition 38 s contre 20 s). À ×3, les images à fonds ×2 et ×3 diffèrent de 0 à 2,4 sur 255 en moyenne
sur quatre captures. La mémoire vidéo va dans le tas du GPU, même intégré (3 à 8 % de moins sur la composition) ;
`SATURN_VRAM=host` la laisse dans la mémoire du processeur.

## Shader spécialisé prêt dès le premier lancement (25 décembre 2026)

Le shader spécialisé demandait 2,5 s et environ 200 Mo par combinaison de registres : le lecteur montait à 3,4 Go, et
rien n'était prêt avant la fin d'un passage. `reg()` était un `switch` à 47 cas recopié à chaque appel. Une lecture à
adresse connue nomme maintenant sa constante (`R0EC()`), les autres lisent le registre : 16 combinaisons en 2,8 s au
total, pic à 290 Mo. Les réglages vus sont gardés par jeu (`m0boy/saturn-shaders/<titre>` dans le cache de l'utilisateur,
`SATURN_FIXED_LIST`) et compilés à l'ouverture de la fenêtre, sur 4 fils au plus.

NiGHTS, 6 000 trames, 1920 × 1080, Radeon intégrée, depuis un cache vide, premier / troisième lancement :

| | avant | après |
|---|---|---|
| qualité max | 81 s / 69 s | 48 s / 47 s |
| `SATURN_SCALE=3` | 38 s / 40 s | 31 s / 31 s |

## 60 images par seconde : `SATURN_SMOOTH` (23 décembre 2026)

`SATURN_SMOOTH=1` (combinable avec `SATURN_SCALE` et `SATURN_WIDE`) affiche une image intermédiaire entre deux images d'un jeu
qui n'en dessine qu'une sur deux. Seul l'écran change : la machine garde ses pixels, son rythme et son état. Le prix est une
trame de latence (1/60 s) : à l'échange des tampons du VDP1 on montre l'image à mi-chemin, à la trame suivante celle du jeu.
Un jeu déjà à 60 images par seconde n'est pas touché.

- **VDP1** (`video/saturn_smooth.h`, sans GPU, testé par `saturn_smooth`) : chaque forme de la liste est retrouvée dans la
  liste précédente par sa texture, sa couleur, ses modes et sa taille, puis par sa place, en suivant l'élan qu'elle avait. Les
  sommets au même endroit bougent ensemble : les faces d'un modèle restent jointes, y compris celles qui viennent
  d'apparaître. Une forme non retrouvée, ou qui bougerait de plus de 64 points en moyenne, est dessinée à sa place finale.
- Les faces d'un modèle se ressemblent souvent, et l'une prend la place de l'autre quand il tourne. Une paire n'est donc gardée
  que si le choix est le meilleur dans les deux sens, si la face ne se retourne pas, ne se déforme pas trop, et si aucune
  voisine n'est presque aussi proche. Un sommet inconnu, ou sur lequel les faces ne sont pas d'accord, suit le reste de sa face.
  Avant, une image sur deux montrait des faces tordues (pyramides des notes, objets qui tournent) : 13 images isolées sur
  9 000 trames filmées dans une fenêtre de 1920 × 1080, puis 1 sur 4 000 après correction.
- Cette liste intermédiaire est dessinée dans un second jeu de tampons agrandis, avec les mêmes shaders, dans la même
  soumission. Si elle ne tient pas dans les tables, l'image intermédiaire de cette trame est abandonnée.
- **VDP2** : NiGHTS écrit ses défilements une trame après l'échange du VDP1. Chaque défilement (NBG0 à NBG3) et chaque table
  de rotation est donc suivi seul : une valeur restée deux trames ou plus passe par la mi-chemin. Un saut reste un saut.
- Ce qui n'est pas interpolé : couleurs, palettes, Gouraud, tables de défilement par ligne et coefficients de rotation.

NiGHTS, 6 000 trames du film, Radeon intégrée, sans limiteur : 44 s en ×2, 16:9 et `SATURN_SMOOTH=1` (137 images par
seconde) ; état du jeu identique à l'octet, trame par trame, à celui de la fenêtre ordinaire.

## Coût GPU des fonds (24 décembre 2026)

`DEEPEEL_SAT_VAUDIT=1` sépare maintenant le temps GPU par poste : effacement, lignes, dessin natif, dessin agrandi, image
intermédiaire, relecture, puis `layers` (fonds VDP2), `last` (dernier agrandissement) et `copy`.

NiGHTS, 3 000 trames, fenêtre 1920 × 1080, qualité max, ×3, Radeon intégrée (RADV Rembrandt), poste `layers` :

| Essai | ms par trame |
|---|---|
| complet | 3,0 |
| sans mélange avec les texels voisins (`filtered`) | 1,8 |
| sans ligne intermédiaire de rotation | 2,6 |
| fond en rotation seul | 1,3 |
| sans aucun fond | 0,3 |

- `vdp2.comp` n'a plus qu'un exemplaire de chaque grande fonction, et ne dessine plus un fond qui serait caché. Le code est
  plus court d'environ un tiers, mais le gain mesuré est faible à ×3 (environ 2 %) et nul à ×6 : la taille du code n'était pas la cause.
  Images identiques à l'ancien shader sur 39 instants de NiGHTS (natif, agrandi, logiciel).
- Seules les pages modifiées sont envoyées au GPU, mais chaque point agrandi refait toute la recherche (registres, carte,
  cellule, texel, palette), soit 9 fois par point Saturn à ×3 et 36 fois à ×6.
- Sur ces 3 000 trames, la VRAM change dans 1 516 trames (5 Ko en moyenne sur 512), la palette dans 851, les registres dans 2 104.
- Garder les fonds décodés sur le GPU, en taille native, a été essayé : plus lent. Abandonné.

### Shader compilé pour les réglages en cours

`vdp2.comp` relisait à chaque point 47 registres de réglage (fonds actifs, formats, ordre, fenêtres…) qui valent pour toute
l'image. Un jeu n'a que quelques combinaisons : 13 sur les 3 000 trames mesurées. `saturn_vulkan_fixed.h` compile donc le shader
avec ces registres en constantes (`-DFIXED`) ; le compilateur retire tout ce qui ne sert pas.

- Une combinaison vue 8 images est compilée par un fil à part ; le shader général dessine en attendant. Il reste aussi utilisé
  au-delà de 256 combinaisons.
- Un registre qui change en cours d'image reste lu à chaque ligne ; les autres sont figés quand même.
- La compilation prend environ 1,6 s par combinaison la première fois ; le pilote (RADV) la garde ensuite sur le disque.
- Défilements, palettes, rotations, couleurs et taux de mélange restent lus en mémoire : ils changent sans cesse.
- `SATURN_FIXED=0` : shader général seul. `SATURN_FIXED=now` : compile et attend (tests). `DEEPEEL_SAT_VAUDIT=1` donne les comptes.

| 3 000 trames, 1920 × 1080, cache du pilote rempli | `layers` avant | `layers` après | total avant | total après |
|---|---|---|---|---|
| ×3 | 11,5 s | 8,4 s | 25,6 s | 22,4 s |
| ×6 | 37,0 s | 24,4 s | 52,7 s | 39,8 s |

Au tout premier lancement, le gain est partiel (×3 : 11,0 s ; ×6 : 28,5 s), d'autant que le banc va plus vite que le jeu.
Rien n'est propre à un jeu : la clé est la valeur des registres. Autres disques, lecteur générique, 1 500 trames, ×3 :

| Disque | `layers` général | `layers` figé |
|---|---|---|
| 240p Test Suite | 7,4 s | 5,1 s |
| Sonic boss tech demo | 5,2 s | 3,6 s |
| Sweeper (704 × 480 entrelacé) | 19,5 s | 9,5 s |
| Telocation | 6,4 s | 4,4 s |
| Utenyaa | 5,8 s | 3,4 s |
| Clockwork Knight - Pepperouchau's Adventure | 3,6 s | 2,3 s |

Sur ces disques non recompilés, l'émulation des SH-2 prend 80 % du temps : c'est là qu'est le prochain gain.

Images identiques octet par octet au shader général : 14 captures de NiGHTS (×3) et 100 scènes aléatoires (Vulkan logiciel).

### Fonds à un point par point d'écran quand l'image est la même

Sans plan en rotation ni filtre, et pour NBG0 et NBG1 sans zoom, fraction de défilement ni défilement par ligne ou par
colonne, tous les points de fond d'un point d'écran sont identiques. Le processeur le voit dans les registres de l'image
(`fixed_unit`) et demande au shader spécialisé un seul point de fond par point d'écran ; les sprites gardent l'échelle
entière. Images identiques sur NiGHTS, Clockwork Knight, Utenyaa et la suite 240p ; composition GPU ×3 sur 2 500 trames :
Utenyaa 3,0 → 0,7 s, 240p 2,7 → 0,7 s, rien à gagner quand un plan tourne. `SATURN_VDP2_AUTO=0` : comme avant.

La même règle vaut fond par fond quand un plan tourne : le shader reçoit le masque des fonds plats (`UNIT`), traite alors un
point d'écran entier et cherche chacun de ces fonds une seule fois, le plan en rotation restant fin. NiGHTS, 6 000 trames
en ×3 : composition 3,15 → 2,9 s, images identiques.

### Une seule passe jusqu'à la fenêtre

L'image va du tampon où elle est composée à la fenêtre par un fragment shader (`present.vert` / `present.frag`) : au point le
plus proche quand elle est agrandie, bilinéaire quand elle est réduite, le long des contours avec `SATURN_UPSCALE`. Plus
d'image intermédiaire ni de tampon recopié dans la fenêtre. NiGHTS, 6 000 trames en 1920×1080, ×3 : copie GPU 2,6 → 0,9 s ;
avec `SATURN_UPSCALE`, total inchangé.

### Dessin natif du VDP1 : effacements matériels, et `SATURN_VDP1_NATIVE=gpu`

Le VDP1 est dessiné deux fois : agrandi par le rastériseur du GPU (ce qu'on voit) et en résolution native par un compute
shader, au point près, pour ce que la machine relit. Dans ce dessin natif, les effacements sont maintenant des
remplissages matériels (`vkCmdFillBuffer`, mêmes mots ; le shader reste pour le 8bpp en rotation) : 0,66 → 0,34 s.

`SATURN_VDP1_NATIVE=gpu` (non par défaut) supprime ce second dessin : l'image native est lue sur l'image matérielle, un
point par point de la machine (`vdp1_native.comp`), seulement quand on la demande (relecture ou écriture par le bus,
capture, image composée en natif). L'image affichée est strictement la même ; ce que **le jeu relit** diffère sur les
textures déformées (choix des texels, mélanges). NiGHTS, 6 000 trames, 1920×1080, ×3 : 25,5 → 23,6 s.

### Dessin en compute : tuiles de 4 points et paquets de 32

Le coût du tracé natif venait de la divergence : un paquet de 64 couvrait 8 lignes, qui n'ont pas les mêmes rangées à
parcourir. Une invocation tient maintenant 4 points au lieu de 8 (`vdp1_shapes.comp`), et le dessin demande des paquets de
32 (`VK_EXT_subgroup_size_control`, quand le GPU en fait de plus larges ; `SATURN_VDP1_WAVE=0` : au choix du pilote). Les
autres shaders gardent le choix du pilote : la composition perdait 15 % en paquets de 32. Radeon 680M, NiGHTS 6 000 trames :
dessin 4,0 → 2,9 s, mêmes points. Sans effet mesuré : divisions entières remplacées (le pilote les traite déjà bien),
tuiles de 16 ou 32 points (plus lentes).

### Distance d'affichage (`SATURN_FAR`)

`SATURN_FAR=200` (pour cent, de 100 à 1000, port natif) recule la distance au-delà de laquelle un jeu **retouché** ne
dessine plus ses modèles. NiGHTS : limites lues en `GBR+0x310` et `+0x314`, 19 lectures retouchées. À 100, le film complet
est identique ; à 200, le jeu traite plus d'objets (+4,4 % de formes sur 8 000 trames) et son déroulement s'écarte du film
dès la trame 442. Le moteur fournit `port_far()` ; les adresses sont à trouver jeu par jeu.

## Ordre mémorisé des faces (`SATURN_ORDER_HOLD=1`)

Le VDP1 n'a pas de tampon de profondeur : deux faces de profondeur voisine peuvent échanger leur ordre d'une image à
l'autre, ce qui clignote (vu aussi dans Saturnus et Ymir : chaussure arrière, mèches et bouche sur l'écran « Dreams »
de NiGHTS). L'option, désactivée par défaut, apparie les faces à celles de l'image précédente et garde, pour chaque
paire qui se chevauche, l'ordre majoritaire des dernières images ; un vrai changement passe après trois images
(`runtime/saturn_vdp1_order.h`). Elle réécrit la liste en VRAM : jamais dans une comparaison avec une référence.

Mesuré sur 16 images de « Dreams » : les pixels en aller-retour baissent d'environ un quart, en logiciel (0,044 → 0,033 %
de l'écran) comme en Vulkan (0,048 → 0,036 %), et la face saumon de la chaussure arrière disparaît. Le reste n'est pas
résolu ; l'option n'a pas été essayée en niveau, et elle n'a pas de test propre.

## VDP1 : écarts au manuel Sega corrigés (27 décembre 2026)

Référence : *VDP1 User's Manual* (ST-013-R3). Tests : `tests/saturn_vdp1_manual_test.c` (logiciel, attendus tirés du
manuel) et `saturn_vdp1_gpu_test` (mêmes pixels en Vulkan).

- **MSB ON** (`MON`, bit 15 de `CMDPMOD`, p. 97) : la commande met le bit 15 du point déjà présent dans le tampon
  d'image et n'écrit pas sa couleur ; les texels transparents et les codes de fin ne touchent rien ; la trame (mesh)
  s'applique. Sans effet particulier en 8 bits par point (le manuel l'interdit). Dans l'image agrandie dessinée par le
  GPU, un code de palette marqué est un point d'alpha 1/255 (mélange `MAX` sur le seul canal alpha), que
  `vdp2.comp`, `vdp1_native.comp` et la relecture CPU reconnaissent.
- **Gouraud en modes 6 et 7** (p. 95) : la teinte est appliquée, puis la demi-luminance (6) ou la demi-transparence (7,
  seulement sur un point de fond au bit 15 posé, sinon le point teinté est écrit tel quel). Seul le mode 4 teintait.
  Le temps compté par commande n'a pas changé (la lecture de la table n'est facturée qu'en mode 4, faute de mesure).
- **Gouraud des lignes et polylignes** (p. 64, p. 141) : la table donne une couleur par sommet (A et B pour une ligne,
  A à D pour les quatre côtés d'une polyligne), interpolée le long de chaque segment, avec les mêmes rampes que les
  quadrilatères. Le temps de lecture de la table n'est pas compté, faute de mesure. Le tracé des segments lui-même n'a
  pas changé.
- **`COPR` et `MODR`** (p. 54-58) : `COPR` reçoit l'adresse/8 de chaque commande lue et garde celle de la commande de
  fin (ou la dernière lue après un arrêt forcé par `ENDR`) ; `LOPR`, qui le recopie à l'échange des tampons, devient
  donc exact. `MODR` relit les registres en écriture seule, avec la version 1 du VDP1 en bits 15-12.
- **`EDSR` à la mise sous tension** : le « before-frame end » était posé dans l'octet haut (`$0100`, bit inutilisé) au
  lieu de `BEF` (`$0001`). Le manuel ne donne pas la valeur à la mise sous tension ; on garde l'intention d'origine.
