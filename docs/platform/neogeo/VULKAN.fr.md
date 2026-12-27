# Neo Geo : rendu vidéo Vulkan

Le projet PC généré (`--system neogeo`) sait composer l'image du LSPC avec un
shader de calcul (`targets/neogeo/video/neogeo_lspc.comp`). Le renderer SDL
reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan,
  `glslangValidator` et SDL2 (bloc `m0_vulkan.cmake` du projet ou
  `needs vulkan glslang` de `m0boy.build`). Sans eux, le projet compile et
  fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/neogeo/video/neogeo_capture.c` ; le runtime
  marque ses écritures VRAM et palette par blocs de 256 octets
  (`NG_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été modifié.
- La capture suit 320×224 lignes. Les écritures en cours de ligne ne sont pas
  représentées ; un chargement d'état ou une réinitialisation remarque tous
  les blocs.

## Fonctionnement

1. À chaque ligne visible, `neogeo_capture_line` enregistre `sys`, `vmode` et
   le compteur d'animation, les offsets et tailles des ROM S, SFIX, LO et C,
   les blocs VRAM et palette modifiés, la table DAC (comparée à la ligne 0)
   et la liste des sprites actifs de la ligne (97 mots copiés dans un
   emplacement dédié). Les ROM sont copiées une fois quand la capture est
   pleine.
2. Le rendu logiciel de la ligne est sauté quand la capture est active ;
   `m0_vk_composite` envoie les blocs au GPU et lance `neogeo_lspc.comp`, qui
   restitue la couche fixe (S ou SFIX, palettes et miroir VRAM), les 381
   entrées de sprites chaînés avec zoom, retournement, animation de code et
   découpage LO, puis la palette 12 bits, le DAC à quatre modes et l'ombre.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/neogeo/runtime/neogeo.c`, `scan_row`) est
l'oracle. Le test `neogeo_vulkan` (`targets/neogeo/tests/neogeo_vulkan_test.c`)
compare pixel à pixel 6 trames synthétiques (VRAM, palette, ROM S/SFIX/LO/C,
listes de sprites, `sys`, `vmode`, animation et écritures en cours d'image).
Le projet PC généré a été vérifié en compilation avec et sans en-têtes
Vulkan ; aucun jeu ni BIOS réel n'a été utilisé.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `neogeo_video_bench`
(clang, Release), 600 trames. La scène générée affiche la couche fixe,
32 sprites animés et une palette animée, avec tuiles modifiées à chaque
trame. Le coût de la même scène avec des lignes jetées (`none`, sélection des
sprites et écriture des listes comprises) est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (LSPC et conversion ARGB) | 6 861 200 |
| Capture (registres, blocs VRAM/palette, DAC, liste de sprites) | 230 900 |
| Rapport | 29,7 |

Mémoire vidéo transmise : environ 37 574 octets par trame (VRAM, palette et
ROM entières la première trame, puis blocs modifiés, DAC et listes de
sprites).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build neogeo_video_bench
perf stat -e instructions:u build/bin/neogeo_video_bench none 600
perf stat -e instructions:u build/bin/neogeo_video_bench soft 600
perf stat -e instructions:u build/bin/neogeo_video_bench capture 600
```
