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

## Coût CPU et décision

Mesure du 27/12/2026, clang 23, Release `-march=x86-64-v3`, machine x86-64
partagée, Vulkan sur lavapipe, 600 trames. La scène de `pce_video_bench` est
un fond plein et 32 sprites, avec tuiles et sprites animés, défilement et
écritures en cours de trame. Les instructions sont comptées par
`perf stat -e instructions:u`, la même scène avec des lignes jetées (`none`)
soustraite ; le temps est celui du fil d'émulation (médiane de cinq passes,
scène comprise).

| Par trame | Instructions CPU | Temps du fil d'émulation |
| --- | ---: | ---: |
| Scène seule (`none`) | — | 0,012 ms |
| Rendu logiciel (VDC et conversion VCE) | 1 163 000 | 0,096 ms |
| Capture seule | 80 000 | 0,019 ms |
| Capture, envoi et commandes Vulkan | — | 0,044 ms |

Tout le processus sur lavapipe : 91,6 G instructions et 22 s de CPU pour 600
trames (37 ms par trame) : un périphérique logiciel ne tient pas 60 images par
seconde. Mémoire vidéo transmise : environ 878 octets par trame.

**Décision** : le logiciel reste le défaut. Le compositeur épargne environ
0,05 ms par trame au fil d'émulation, soit 0,3 % du budget de 16,7 ms, et ne
rend possible aucun agrandissement. Il reste disponible et testé. Aucun GPU
matériel n'a été mesuré.

Identité à l'échelle 1 : la fenêtre logicielle montre les lignes RGB565 du VDC
(`pc_widen`, `c << 3` par composante, épinglé par `test_pc_frontend`), la même
expansion que le shader (`pce_vulkan`). Avant, la fenêtre SDL étalait chaque
composante sur 0-255 (`c * 255 / 31`) : son blanc (255) différait de celui de
Vulkan et des captures PPM (248).

Reproduire (le mode `vulkan` demande `-DBUILD_TESTS=ON`) :

```
ninja -C build pce_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/pce_video_bench $m 600; done
```

## Cœur et fenêtre

HuCard synthétique de `test_pce_port.py`, hôte généré, 6 000 trames. Elle
passe l'essentiel de son temps à lire l'état du VDC en attendant le VBlank
(`pce_bus_read` et `vdc_read` font 54 % du recompilé) : ce n'est pas le coût
d'un jeu.

| Sans dessin (`--no-render`), par trame | Instructions | Temps |
| --- | ---: | ---: |
| Interpréteur | 2 683 000 | 0,250 ms |
| Recompilé | 676 000 | 0,060 ms |
| Portage natif (`--pce-port`) | 176 000 | 0,013 ms |

Projet PC généré, même HuCard, `--frames 600 --video sdl` sous le pilote
offscreen, processus entier : la conversion RGB565 → ARGB de la fenêtre
(trois tables par point) retirée, 2,12 → 1,94 M instructions par trame
(−8,5 %). Le temps CPU (420 à 560 ms par passe sur la machine chargée) ne
permet pas de conclure.

## Restes

La conversion VCE → RGB565 de `pce_frame` (deux points par pas) est le premier
poste restant de ce programme (16 %). La dérouler davantage ne change pas le
nombre d'instructions par point ; un `vpgatherdd` le réduirait sans gain de
temps attendu, les lectures de table restant une par point : non essayé. Dans
`vdc_line`, la scène du banc a des tuiles aléatoires qui manquent le cache de
lignes de tuiles, ce qu'un jeu fait peu.
