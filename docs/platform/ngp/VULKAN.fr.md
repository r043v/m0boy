# Neo Geo Pocket : rendu vidéo Vulkan

Le projet PC généré (`--system ngp --target pc`) sait composer l'image du
K2GE avec un shader de calcul (`targets/ngp/video/ngp_k2ge.comp`). Le
renderer SDL reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/ngp/video/ngp_capture.c` ; le runtime marque
  ses écritures de tuiles, cartes de défilement, palette et VRAM des sprites
  par blocs de 256 octets (`NGP_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été
  modifié.
- La capture suit 160×152 lignes. Les écritures en cours de ligne ne sont pas
  représentées ; un chargement d'état ou une réinitialisation remarque tous
  les blocs.

## Fonctionnement

1. À chaque ligne visible, `ngp_capture_line` enregistre la fenêtre, les
   défilements, l'offset des sprites, le drapeau de plan, la couleur de fond,
   la couleur hors fenêtre, le mode monochrome et les LUT de compatibilité
   K1GE, plus les blocs modifiés des quatre RAM et la palette d'index des
   sprites.
2. `m0_vk_composite` envoie ces blocs au GPU et lance `ngp_k2ge.comp`, qui
   restitue le plan de fond, le plan avant, les 64 sprites chaînés, la
   fenêtre, le mode couleur 12 bits, le mode monochrome avec sa compatibilité
   par niveaux et la négation de palette exactement comme `draw_scanline`.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/ngp/runtime/ngp_gfx.c`, `draw_scanline`) est
l'oracle. Le test `ngp_vulkan` (`targets/ngp/tests/ngp_vulkan_test.c`)
compare pixel à pixel 12 trames synthétiques (tuiles, cartes, palettes,
sprites, fenêtre, défilements et registres aléatoires, modes couleur et
monochrome, négation, écritures en cours d'image). Le projet PC généré a été
vérifié de son côté avec et sans Vulkan sur la cartouche synthétique de
`tests/ngp_fixture.py`.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `ngp_video_bench`
(clang, Release), 600 trames. La scène générée affiche deux plans et
32 sprites animés, avec tuiles, carte, palette et défilement modifiés en
cours de trame. Le coût de la même scène avec des lignes jetées (`none`) est
soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (K2GE et trame RGB565) | 2 563 700 |
| Capture (registres, blocs modifiés, palette des sprites) | 71 100 |
| Rapport | 36,0 |

Mémoire vidéo transmise : environ 2 066 octets par trame (toutes les RAM la
première trame, puis uniquement les blocs modifiés et la palette des
sprites).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build ngp_video_bench
perf stat -e instructions:u build/bin/ngp_video_bench none 600
perf stat -e instructions:u build/bin/ngp_video_bench soft 600
perf stat -e instructions:u build/bin/ngp_video_bench capture 600
```

## Temps du fil d'émulation et décision (27/12/2026)

`ngp_video_bench soft|capture|vulkan 1200` : temps CPU du seul fil d'émulation (`CLOCK_THREAD_CPUTIME_ID`, meilleur
de trois passes, machine chargée par d'autres travaux) ; lavapipe compose sur d'autres fils, comme le ferait
un GPU. Instructions du fil principal (`perf stat -i`), scène `none` comprise.

| Par trame | Logiciel | Capture seule | Vulkan (capture et pilote) |
| --- | ---: | ---: | ---: |
| Temps CPU | 0,18 ms | 0,009 ms | 0,020 ms |
| Instructions | 1 824 000 | — | 231 000 |

**Décision** : Vulkan gagne environ 0,16 ms par trame, soit 1 % d'une trame. Le backend reste proposé ; SDL reste
le défaut (l'agrandissement de la texture est déjà fait par le GPU).

Rendu logiciel : les trois couleurs d'une rangée viennent directement du groupe de palette converti une fois par
ligne, et les plans ne visitent que les 21 tuiles visibles : 2 596 000 à 1 824 000 instructions par trame
(-30 %, 0,25 à 0,18 ms), mêmes sommes de contrôle. Le tableau « Coût CPU » plus haut décrit l'ancien rendu.

**Palette de compatibilité (corrigé le 27/12/2026)** : en mode monochrome, le bit 13 de l'attribut (P.C) choisit
la moitié de la LUT **et** la moitié des 16 couleurs de compatibilité du plan (un niveau de LUT fait 3 bits, et la
table de la palette K2GE réserve 16 entrées par plan). Rendu logiciel et shader corrigés ensemble ; c'est une
déduction de la table de la palette, non mesurée sur console.

Identité à l'échelle 1 : le test compare désormais beaucoup plus de trames aléatoires, et le nombre de tours
est son argument ; passage long du 27/12/2026 : 2000 trames, toutes identiques (lavapipe).
