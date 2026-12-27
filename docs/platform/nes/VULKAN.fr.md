# NES : rendu vidéo Vulkan

Le projet PC généré (`--system nes --target pc`) sait composer l'image du
2C02 avec un shader de calcul (`targets/nes/video/nes_ppu.comp`). Le
renderer SDL reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture de ligne vit dans `targets/nes/video/nes_capture.c` ; le runtime
  marque ses écritures de nametable et de CHR-RAM par blocs de 256 octets
  (`NES_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été modifié.
- La capture suit les 256×240 lignes natives. Les écritures en cours de ligne
  ne sont pas représentées ; le chargement d'un état ou une réinitialisation
  remarque tous les blocs.

## Fonctionnement

1. À chaque ligne visible, `nes_capture_line` enregistre les registres lus par
   le renderer (contrôle, masque, défilement fin, adresse `v`, miroir
   vertical), les blocs modifiés de la CHR et des nametables, la palette
   (32 octets) et l'OAM (256 octets).
2. `m0_vk_composite` envoie ces blocs au GPU et lance `nes_ppu.comp` ; le
   shader restitue le fond, les attributs, les 8 sprites par ligne (8×8 ou
   8×16, inversions, priorité), les masques des colonnes de gauche et la
   palette exactement comme `render_line` du renderer de référence.
3. Le test de collision du sprite 0 reste calculé par le CPU. L'image n'est
   jamais relue pendant le jeu ; elle l'est pour `--ppm` et l'empreinte
   finale.

## Vérification

Le renderer de référence (`targets/nes/runtime/ppu.c`, `render_line`) est
l'oracle. Le test `nes_vulkan` (`targets/nes/tests/nes_vulkan_test.c`)
compare pixel à pixel 32 trames synthétiques (CHR, nametables, palette, OAM,
registres et défilement aléatoires, tailles et priorités de sprites, écritures
en cours d'image, puis CHR-RAM modifiée en cours de trame).
`tests/test_pc_target.py` génère le projet PC NES, le construit avec et sans
en-têtes Vulkan et compare l'image `--video vulkan` à celle du renderer SDL.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `nes_video_bench`
(clang, Release), 600 trames. La scène générée affiche un fond plein et
32 sprites, avec tuiles, carte et sprites animés et des écritures de
défilement en cours de trame. Le coût de la même scène avec des lignes
jetées (`none`) est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (renderer de référence et ses lignes) | 632 000 |
| Capture (registres, blocs modifiés, palette, OAM) | 71 400 |
| Rapport | 8,9 |

Mémoire vidéo transmise : environ 2 062 octets par trame (CHR entière la
première trame, puis uniquement les blocs marqués, la palette et l'OAM
modifiés).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build nes_video_bench
perf stat -e instructions:u build/bin/nes_video_bench none 600
perf stat -e instructions:u build/bin/nes_video_bench soft 600
perf stat -e instructions:u build/bin/nes_video_bench capture 600
```
