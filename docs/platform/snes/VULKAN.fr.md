# SNES : rendu vidéo Vulkan

Le projet PC généré (`--system snes --target pc`) sait composer l'image de la
PPU avec un shader de calcul (`targets/snes/video/snes_ppu.comp`). Le
renderer SDL reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/snes/video/snes_capture.c` ; le runtime marque
  ses écritures VRAM, CGRAM et OAM par blocs de 256 octets
  (`SNES_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été modifié.
- La capture suit les 256×224 lignes affichées. Les écritures en cours de
  ligne ne sont pas représentées ; un chargement d'état ou une
  réinitialisation remarque tous les blocs.

## Fonctionnement

1. À chaque ligne visible, `snes_capture_line` enregistre les 64 octets de
   registres PPU, les huit registres de défilement, la matrice et les
   paramètres du mode 7, la couleur fixe et le mode de compatibilité, les
   blocs VRAM/CGRAM/OAM modifiés et la table haute des OAM (32 octets).
2. Le rendu logiciel de la ligne est sauté quand la capture est active ; les
   indicateurs de débordement de sprites (plage et temps) restent calculés
   par le CPU via `snes_render_line(y, NULL)`. `m0_vk_composite` envoie les
   blocs au GPU et lance `snes_ppu.comp`, qui restitue les modes 0 à 7
   (tuiles, cartes, défilement et offset-par-tuile, mode 7 et EXBG,
   mosaïque, trame 256 ou 512 points), les 128 sprites par priorité avec
   leurs limites (32 par ligne, 34 fragments), les deux écrans, les fenêtres
   et leur logique, les maths de couleur (addition, soustraction, demi-teinte,
   fenêtre couleur, couleur fixe), le pseudo-entrelacement et la luminosité.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/snes/runtime/snes_ppu.c`, `snes_render_line`)
est l'oracle. Le test `snes_vulkan`
(`targets/snes/tests/snes_vulkan_test.c`) compare pixel à pixel 64 trames
synthétiques aléatoires (tous les modes, registres, VRAM, CGRAM, OAM,
défilements, fenêtres, maths de couleur, pseudo-hires et écritures en cours
d'image). Le projet PC généré a été vérifié avec et sans Vulkan sur la
cartouche synthétique de `tests/test_snes_e2e.py` : image, `run_hash`,
`image_hash` et `audio_hash` identiques.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `snes_video_bench`
(clang, Release), 600 trames. La scène générée affiche quatre plans de
tuiles, des sprites et une palette animée avec défilement et changements en
cours de trame. Le coût de la même scène avec des lignes jetées (`none`) est
soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (PPU et pixels RGB) | 9 819 400 |
| Capture (registres, blocs VRAM/CGRAM/OAM, table haute) | 194 900 |
| Rapport | 50,4 |

Mémoire vidéo transmise : environ 2 158 octets par trame (VRAM, CGRAM et
OAM entières la première trame, puis uniquement les blocs modifiés et la
table haute comparée).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build snes_video_bench
perf stat -e instructions:u build/bin/snes_video_bench none 600
perf stat -e instructions:u build/bin/snes_video_bench soft 600
perf stat -e instructions:u build/bin/snes_video_bench capture 600
```
