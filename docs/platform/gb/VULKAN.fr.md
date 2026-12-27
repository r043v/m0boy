# Game Boy : rendu vidéo Vulkan

Le projet PC généré (`--system gameboy --target pc`, y compris avec `--cgb`)
sait composer l'image de la PPU avec un shader de calcul
(`targets/meta/video/gb_ppu.comp`). Le renderer SDL reste le défaut ;
`--video vulkan` (ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si CMake trouve les en-têtes Vulkan et `glslangValidator`
  (`m0_vulkan.cmake` du projet, bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture `targets/meta/video/gb_capture.c` enregistre par ligne les
  registres utiles (LCDC, SCY, SCX, BGP, OBP0/1, WY, WX, LY, compteur de
  fenêtre, mode CGB), les blocs VRAM modifiés (8 KiB en DMG, 16 KiB en CGB),
  l'OAM (160 octets, comparé à chaque ligne) et la palette (4 mots RGB565 en
  DMG, 128 octets de palette RAM en CGB). Le runtime marque ses écritures VRAM
  par blocs de 256 octets (`GB_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été
  modifié.
- Les écritures en cours de ligne ne sont pas représentées. Un seul processus
  capture une machine à la fois ; un chargement d'état ou une réinitialisation
  remarque tous les blocs VRAM.

## Fonctionnement

1. `render_line` de `gbl_ppu.c` appelle le crochet de capture avant de
   dessiner la ligne ; en mode PC, le crochet capture et saute le rendu
   logiciel des pixels.
2. À la fin de la trame, `m0_vk_composite` envoie les blocs modifiés au GPU
   et lance `gb_ppu.comp`. Le shader restitue le DMG (fond, fenêtre, sprites
   8×8/8×16, priorités, palettes BGP/OBP) et le CGB (attributs VRAM, banques,
   palettes couleur, priorité BG/OBJ).
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/meta/runtime/gbl_ppu.c`) est l'oracle. Le test
`gameboy_vulkan` (`targets/meta/tests/gb_vulkan_test.c`) compare pixel à pixel
40 trames synthétiques DMG (VRAM, OAM, registres et palettes aléatoires,
fenêtre, sprites, écritures en cours d'image) ; `gameboy_cgb_vulkan` fait de
même en mode CGB (banques VRAM, attributs, palettes couleur). Les deux
appellent la capture et le rendu logiciel sur la même ligne pour lire
l'oracle dans le test seulement.

`tests/test_pc_target.py` génère le projet PC Game Boy, le construit avec et
sans en-têtes Vulkan, et compare l'image `--video vulkan` à celle du renderer
SDL.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `gb_video_bench`
(clang, Release), 600 trames. La scène générée dessine un fond plein, une
fenêtre, 40 sprites, huit tuiles animées, la carte et les sprites déplacés à
chaque trame ; le coût de la même scène avec des lignes jetées (`none`) est
soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (rendu des lignes et recopie) | 223 000 |
| Capture (registres, blocs VRAM, OAM, palette) | 6 100 |
| Rapport | 36,3 |

Mémoire vidéo transmise : environ 2 473 octets par trame (VRAM entière la
première trame, puis blocs marqués, OAM et palette modifiés).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
(sur lavapipe elle s'exécute sur le CPU), la présentation et le marquage des
écritures.

Reproduire :

```
ninja -C build gb_video_bench
perf stat -e instructions:u build/bin/gb_video_bench none 600
perf stat -e instructions:u build/bin/gb_video_bench soft 600
perf stat -e instructions:u build/bin/gb_video_bench capture 600
```
