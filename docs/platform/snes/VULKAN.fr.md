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

Le 27/12/2026, avec 400 trames aléatoires, le shader donnait en modes 5 et 6
les demi-points impairs à l'écran secondaire au lieu du principal (les 8
trames d'alors n'en tiraient aucune) : corrigé, le test en tire 64.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU et décision

Mesure du 27/12/2026, `snes_video_bench` (clang, Release), 600 trames,
processeur x86-64 partagé, Vulkan sur lavapipe. La scène générée affiche
quatre plans de tuiles, des sprites et une palette animée avec défilement et
changements en cours de trame. Les instructions sont celles de tout le
processus (`perf stat -e instructions:u`), la scène avec des lignes jetées
(`none`) soustraite ; le temps est celui du fil d'émulation
(`CLOCK_THREAD_CPUTIME_ID`, sans les fils de composition de lavapipe).

| Par trame | Instructions | Temps du fil d'émulation |
| --- | ---: | ---: |
| Rendu logiciel avant (composition un point à la fois) | 9 819 000 | 1,50 ms |
| Rendu logiciel (composition vectorisée) | 6 280 000 | 0,60 ms |
| Capture seule (pour Vulkan) | 89 000 | 0,0085 ms |
| Capture, envoi et commandes Vulkan | — | 0,023 ms |

Le gain logiciel vient de la composition des plans : la couleur n'était lue que
pour les points retenus, ce qui empêchait la vectorisation. Les lectures sont
maintenant inconditionnelles et le choix est un masque ; les points sans sprite
sont sautés huit par huit. 300 trames aléatoires donnent la même empreinte
avant et après.

**Décision** : le compositeur Vulkan est gardé, il retire au fil d'émulation
environ 0,58 ms par trame (96 %), le plus gros poste après le processeur. Le
rendu logiciel reste le défaut : 0,6 ms tiennent dans 4 % du budget d'une
trame, et sur un Vulkan logiciel la composition coûte bien plus au processus
entier. Aucune résolution interne supérieure à celle de la console n'est
proposée : l'agrandissement est fait à la présentation par les deux chemins.

Aucun GPU matériel n'a été mesuré. La mémoire vidéo transmise est d'environ
2 158 octets par trame (VRAM, CGRAM et OAM entières la première trame, puis les
blocs modifiés et la table haute comparée).

Reproduire (le mode `vulkan` demande `-DBUILD_TESTS=ON`) :

```
ninja -C build snes_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/snes_video_bench $m 600; done
```

## Fenêtre PC

Image, son et cadence passent par la fenêtre commune (`pc_audio_open`,
`pc_audio_queue`, `pc_frontend_pace`) ; `snes_pc` n'a plus de périphérique audio
ni de boucle d'échéance propres.
