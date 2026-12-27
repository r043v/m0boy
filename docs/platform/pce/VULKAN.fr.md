# PC Engine : rendu vidéo Vulkan

Le projet PC généré (`--system pce --target pc`) sait composer l'image du
HuC6270 et de la VCE avec un shader de calcul
(`targets/pce/video/pce_vdc.comp`). Le renderer SDL reste le défaut ;
`--video vulkan` (ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si la construction trouve les en-têtes Vulkan et
  `glslangValidator` (CMake du projet ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/pce/video/pce_capture.c` ; le runtime marque
  ses écritures VRAM, SAT et palette VCE par blocs de 256 octets
  (`PCE_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été modifié.
- Le compositeur est créé avec les dimensions de la fenêtre active (largeur
  `(HDR+1)×8`, hauteur `VDW+1`) lues à la fin de la première trame. Les
  écritures en cours de ligne ne sont pas représentées ; un chargement d'état
  ou une réinitialisation remarque tous les blocs.

## Fonctionnement

1. À chaque ligne active, `pce_capture_line` enregistre le contrôle, le MWR,
   le BXR, le `bg_y` verrouillé, la ligne de sprite et la largeur de ligne,
   les blocs modifiés de VRAM, la SAT et la palette VCE.
2. Le VDC saute le dessin logiciel du fond et des sprites quand la capture
   est active ; la collision du sprite 0 et le débordement restent calculés
   par le CPU. `m0_vk_composite` envoie les blocs au GPU et lance
   `pce_vdc.comp`, qui restitue le fond (tailles de BAT, défilement, plans
   de caractères), les sprites 16/32 de large et 16/32/64 de haut, les
   inversions, la priorité et la table VCE avec l'aliasing des entrées de
   couleur 0.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/pce/runtime/vdc.c`, `vdc_line`) suivi de la
VCE est l'oracle. Le test `pce_vulkan` (`targets/pce/tests/pce_vulkan_test.c`)
compare pixel à pixel 16 trames synthétiques (VRAM, SAT, palette, tailles de
BAT, défilement et registres aléatoires, sprites larges/hauts/inversés,
écritures en cours d'image). `tests/test_pc_target.py` génère le projet PC
PC Engine, le construit avec et sans en-têtes Vulkan et compare l'image
`--video vulkan` à celle du renderer SDL.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `pce_video_bench`
(clang, Release), 600 trames. La scène générée est un fond plein et 32
sprites, avec tuiles et sprites animés, défilement et écritures en cours de
trame. Le coût de la même scène avec des lignes jetées (`none`) est
soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Rendu logiciel (VDC et conversion VCE) | 1 162 500 |
| Capture (registres, blocs VRAM/SAT, palette) | 193 000 |
| Rapport | 6,0 |

Mémoire vidéo transmise : environ 878 octets par trame (VRAM entière la
première trame, puis uniquement les blocs modifiés, la SAT et la palette
modifiées).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build pce_video_bench
perf stat -e instructions:u build/bin/pce_video_bench none 600
perf stat -e instructions:u build/bin/pce_video_bench soft 600
perf stat -e instructions:u build/bin/pce_video_bench capture 600
```
