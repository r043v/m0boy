# Mega Drive : rendu vidéo Vulkan

Le projet PC généré (`--system megadrive --target pc`) sait composer l'image
du VDP avec un shader de calcul (`targets/megadrive/video/md_vdp.comp`). Le
renderer SDL reste le défaut ; `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/megadrive/video/md_capture.c` ; le runtime
  marque ses écritures VRAM par blocs de 256 octets (`MD_VIDEO_CAPTURE`).
  `m0_vcapture.c` n'a pas été modifié.
- La capture suit les 320×224 lignes actives ; les registres, la VSRAM et la
  CRAM sont pris dans l'instantané de ligne `MdLineCtx` déjà utilisé par le
  rendu différé, et la VRAM est lue en direct. Les écritures en cours de ligne
  ne sont pas représentées ; un chargement d'état ou une réinitialisation
  remarque tous les blocs.

## Fonctionnement

1. À chaque ligne active, `md_capture_line` enregistre les 24 registres VDP,
   les blocs VRAM modifiés, la VSRAM (80 octets) et les 64 mots de CRAM
   bruts (12 bits).
2. `m0_vk_composite` envoie ces blocs au GPU et lance `md_vdp.comp`, qui
   restitue les plans A et B (tailles et défilements, VSRAM par colonne),
   la fenêtre, les 64 sprites chaînés (limites 80/64 entrées et 20/16 par
   ligne, budget de 320/256 pixels, masque à x=0), les priorités basses et
   hautes et la palette 9 bits exactement comme `render_indices` et
   `cram_argb`.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/megadrive/runtime/md_full_video.c`,
`render_indices`) est l'oracle. Le test `megadrive_vulkan`
(`targets/megadrive/tests/md_vulkan_test.c`) compare pixel à pixel 10 trames
synthétiques (VRAM, VSRAM, CRAM et registres aléatoires, modes H32/H40,
défilements, fenêtre, sprites, écritures en cours d'image). Le projet PC
généré a été vérifié avec et sans Vulkan sur la cartouche synthétique à une
tuile rouge de `tests/test_megadrive_e2e.py`.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `md_video_bench`
(clang, Release), 600 trames. La scène générée affiche les deux plans, la
fenêtre et 32 sprites, avec tuiles et défilement animés et palette modifiée
en cours de trame. Le coût de la même scène avec des lignes jetées (`none`)
est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (VDP et conversion ARGB) | 9 113 100 |
| Capture (instantané de ligne, registres, blocs VRAM, VSRAM, CRAM) | 168 900 |
| Rapport | 54,0 |

Mémoire vidéo transmise : environ 1 820 octets par trame (VRAM entière la
première trame, puis uniquement les blocs modifiés, la VSRAM et la CRAM
modifiées).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build md_video_bench
perf stat -e instructions:u build/bin/md_video_bench none 600
perf stat -e instructions:u build/bin/md_video_bench soft 600
perf stat -e instructions:u build/bin/md_video_bench capture 600
```
