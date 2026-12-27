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

## Coût CPU et décision

Mesure du 27/12/2026, `gb_video_bench` (DMG) et `gb_cgb_video_bench` (CGB),
clang Release, 600 trames, processeur x86-64 partagé, Vulkan sur lavapipe. La
scène générée dessine un fond plein, une fenêtre, 40 sprites, huit tuiles
animées, la carte et les sprites déplacés à chaque trame. Instructions de tout
le processus (`perf stat -e instructions:u`), scène sans dessin (`none`)
soustraite ; temps du fil d'émulation, `none` compris (0,010 à 0,012 ms).

| Par trame | DMG | CGB |
| --- | ---: | ---: |
| Rendu logiciel, instructions | 223 000 | 370 000 (429 000 avant) |
| Capture, instructions | ~0 | ~6 000 |
| Fil d'émulation, rendu logiciel | 0,040 ms | 0,058 ms |
| Fil d'émulation, capture | 0,010 ms | 0,012 ms |
| Fil d'émulation, capture, envoi et commandes Vulkan | 0,020 ms | 0,023 ms |

En CGB, les objets sont maintenant dessinés par masques de bits, comme en DMG,
et les palettes converties par une seule boucle vectorisée : 3 000 trames
aléatoires donnent la même empreinte avant et après.

**Décision** : le rendu logiciel reste le défaut. 0,04 à 0,06 ms par trame,
soit moins de 0,4 % du budget d'une trame : le compositeur Vulkan, déjà écrit
et identique au pixel près, reste proposé mais son gain (0,02 à 0,035 ms) ne
justifie pas d'imposer un périphérique Vulkan. L'agrandissement est fait à la
présentation par les deux chemins.

Aucun GPU matériel n'a été mesuré. La mémoire vidéo transmise est d'environ
2 473 octets par trame.

Reproduire (les bancs demandent `-DBUILD_TESTS=ON` et Vulkan) :

```
ninja -C build gb_video_bench gb_cgb_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/gb_video_bench $m 600; done
```

## Cœur

Hôte `_host` d'un projet généré depuis la cartouche synthétique de
`tests/test_meta_target_e2e.py` (`make_rom(1)`), 6 000 trames : 1,53 M
instructions et 0,18 ms par trame. Cette cartouche passe beaucoup de temps dans
l'interpréteur (routine en HRAM) et fait tourner le timer au plus vite
(`gbl_interp_block` 44 %, synchronisation du timer 16 %, dessin 11 %) : elle
ne représente pas un jeu, aucune optimisation n'a été tentée sur cette base.

## Fenêtres

Le projet PC généré passe par la fenêtre commune. L'hôte de développement
`gbl_play` (`targets/meta/host/gbl_host.c`, `GBL_SDL`) garde sa fenêtre : son
projet est autonome et les fichiers de la fenêtre commune n'y sont pas copiés
par le générateur.
