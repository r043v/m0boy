# MSX : rendu vidéo Vulkan

Le projet PC généré (`--system msx --target pc`) utilise le même TMS9918A,
le même runtime SG-1000 (`SG_MSX`) et donc le même shader de calcul que le
SG-1000 (`targets/sg1000/video/tms9918.comp`). Le renderer SDL reste le
défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet MSX comme dans le projet
  SG-1000, et ne sont compilées que si CMake trouve les en-têtes Vulkan et
  `glslangValidator` (`m0_vulkan.cmake` du projet, bloc
  `needs vulkan glslang` de `m0boy.build`). Sans eux, le projet compile sans
  Vulkan.
- Sans périphérique Vulkan utilisable, le projet reprend le renderer SDL.
- La capture `targets/sg1000/video/sg_capture.c` est partagée : VRAM, palette
  fixe TMS9918A, huit registres VDP par ligne ; le marquage des écritures
  VRAM (`SG_VIDEO_CAPTURE`) est celui du runtime SG-1000. `m0_vcapture.c`
  n'a pas été modifié.
- Le rendu reste sur 256×192 ; les écritures en cours de ligne ne sont pas
  représentées. Un seul processus capture une machine à la fois ; un
  chargement d'état ou une réinitialisation remarque tous les blocs.

## Fonctionnement

À chaque ligne visible, `sg_capture_line` enregistre les huit registres VDP,
les blocs VRAM modifiés depuis la ligne précédente et la palette (16 mots
RGB565). `m0_vk_composite` les envoie au GPU et `tms9918.comp` restitue les
modes Graphics I/II, texte, multicolore et les sprites exactement comme le
renderer logiciel. L'image n'est relue que pour `--ppm` et l'empreinte
finale.

## Vérification

Le renderer logiciel (`targets/sg1000/runtime/tms9918.c`) est l'oracle. Le
test `msx_vulkan` (`targets/sg1000/tests/msx_vulkan_test.c`) pilote les ports
VDP 98/99 d'une cartouche MSX minimale et compare pixel à pixel 36 trames
synthétiques (tous les modes TMS, sprites, écritures en cours d'image).
`tests/test_pc_target.py` génère le projet MSX, le construit avec et sans
en-têtes Vulkan, et compare l'image `--video vulkan` à celle du renderer SDL.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `msx_video_bench`
(clang, Release), 600 trames. Même scène TMS9918A générée que le banc
SG-1000 : Graphics II pleine, carte, sprites, écritures VRAM en cours de
trame et animation par trame ; le coût `none` (lignes jetées) est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (rendu des lignes et recopie de la trame) | 748 000 |
| Capture (registres, blocs modifiés, palette) | 52 700 |
| Rapport | 14,2 |

Mémoire vidéo transmise : environ 7 960 octets par trame.

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
(sur lavapipe elle s'exécute sur le CPU), la présentation et le marquage des
écritures.

Reproduire :

```
ninja -C build msx_video_bench
perf stat -e instructions:u build/bin/msx_video_bench none 600
perf stat -e instructions:u build/bin/msx_video_bench soft 600
perf stat -e instructions:u build/bin/msx_video_bench capture 600
```

## Temps du fil d'émulation et décision (27/12/2026)

`msx_video_bench soft|capture|vulkan 1200` : temps CPU du seul fil d'émulation (`CLOCK_THREAD_CPUTIME_ID`, meilleur
de trois passes, machine chargée par d'autres travaux) ; lavapipe compose sur d'autres fils, comme le ferait
un GPU. Instructions du fil principal (`perf stat -i`), scène `none` comprise.

| Par trame | Logiciel | Capture seule | Vulkan (capture et pilote) |
| --- | ---: | ---: | ---: |
| Temps CPU | 0,06 à 0,09 ms | 0,006 ms | 0,023 ms |
| Instructions | 807 000 | — | 223 000 |

**Décision** : Vulkan gagne environ 0,04 à 0,07 ms par trame, moins de 1 % d'une trame. Le backend reste proposé ; SDL
reste le défaut (l'agrandissement de la texture est déjà fait par le GPU). Le rendu logiciel n'a pas été changé
(même TMS9918A que le SG-1000).

Identité à l'échelle 1 : le test compare désormais beaucoup plus de trames aléatoires, et le nombre de tours
est son argument ; passage long du 27/12/2026 : 3000 trames, toutes identiques (lavapipe).
