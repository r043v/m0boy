# SG-1000 : rendu vidéo Vulkan

Le projet PC généré (`--system sg1000 --target pc`) sait composer l'image du
TMS9918A avec un shader de calcul (`targets/sg1000/video/tms9918.comp`). Le
renderer SDL reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
demande le backend Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile à l'identique sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture de ligne vit dans `targets/sg1000/video/sg_capture.c` et le
  runtime marque ses écritures VRAM par blocs de 256 octets
  (`SG_VIDEO_CAPTURE`) ; `m0_vcapture.c` n'a pas été modifié.
- Les écritures en cours de ligne ne sont pas représentées, seulement l'état
  au début de chaque ligne visible. Un seul processus capture une machine à la
  fois ; le chargement d'un état ou une réinitialisation remarque tous les
  blocs.

## Fonctionnement

1. À chaque ligne visible, `sg1000_vdp_catchup` appelle
   `sg_capture_line` : les huit registres VDP, les blocs VRAM modifiés depuis
   la ligne précédente et la palette (16 mots RGB565) sont mis dans la
   capture.
2. `m0_vk_composite` envoie ces blocs à la mémoire vidéo du GPU et lance le
   shader par tranches de lignes ; `tms9918.comp` restitue Graphics I/II,
   texte, multicolore et les sprites exactement comme `ref_line`.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/sg1000/runtime/tms9918.c`) est l'oracle. Le
test `sg1000_vulkan` (`targets/sg1000/tests/sg_vulkan_test.c`) compare pixel
à pixel 36 trames synthétiques (VRAM, registres et sprites aléatoires dans
tous les modes, écritures en cours d'image, changements de table de
sprites). `tests/test_pc_target.py` génère le projet PC, le construit avec et
sans en-têtes Vulkan, et compare l'image `--video vulkan` à celle du renderer
SDL sur la cartouche synthétique.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; le pilote
Vulkan n'a pas été essayé sur GPU matériel ni avec un écran réel.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `sg_video_bench`
(clang, Release), 600 trames. La scène est générée : Graphics II pleine,
carte de tuiles, sprites, 24 écritures VRAM en cours de trame et tuiles,
carte et sprites animés à chaque trame. Le coût de la même scène avec des
lignes jetées (`none`) est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (rendu des lignes et recopie de la trame) | 739 000 |
| Capture (registres, blocs modifiés, palette) | 52 500 |
| Rapport | 14,1 |

Mémoire vidéo transmise : environ 7 960 octets par trame (VRAM entière la
première trame, puis uniquement les blocs marqués et la palette).

Ce que ces chiffres ne comptent pas : le pilote Vulkan (enregistrement et
soumission des commandes), la composition elle-même (sur lavapipe elle
s'exécute sur le CPU), la présentation et le marquage des écritures.

Reproduire :

```
ninja -C build sg_video_bench
perf stat -e instructions:u build/bin/sg_video_bench none 600
perf stat -e instructions:u build/bin/sg_video_bench soft 600
perf stat -e instructions:u build/bin/sg_video_bench capture 600
```

## Temps du fil d'émulation et décision (27/12/2026)

`sg_video_bench soft|capture|vulkan 1200` : temps CPU du seul fil d'émulation (`CLOCK_THREAD_CPUTIME_ID`, meilleur
de trois passes, machine chargée par d'autres travaux) ; lavapipe compose sur d'autres fils, comme le ferait
un GPU. Instructions du fil principal (`perf stat -i`), scène `none` comprise.

| Par trame | Logiciel | Capture seule | Vulkan (capture et pilote) |
| --- | ---: | ---: | ---: |
| Temps CPU | 0,06 à 0,11 ms | 0,006 ms | 0,022 ms |
| Instructions | 797 000 | — | 222 000 |

**Décision** : Vulkan gagne environ 0,04 à 0,09 ms par trame, moins de 1 % d'une trame. Le backend reste proposé ; SDL
reste le défaut (l'agrandissement de la texture est déjà fait par le GPU). Le rendu logiciel n'a pas été changé
(environ 16 instructions par pixel).

Identité à l'échelle 1 : le test compare désormais beaucoup plus de trames aléatoires, et le nombre de tours
est son argument ; passage long du 27/12/2026 : 3000 trames, toutes identiques (lavapipe).
