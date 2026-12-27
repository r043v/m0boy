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

## Coût CPU et décision

Mesure du 27/12/2026, clang 23, Release `-march=x86-64-v3`, machine x86-64
partagée, Vulkan sur lavapipe, 600 trames. La scène de `nes_video_bench`
affiche un fond plein et 32 sprites, avec tuiles, carte et sprites animés et
des écritures de défilement en cours de trame. Les instructions sont comptées
par `perf stat -e instructions:u`, la même scène avec des lignes jetées
(`none`) soustraite ; le temps est celui du fil d'émulation (médiane de cinq
passes, scène comprise).

| Par trame | Instructions CPU | Temps du fil d'émulation |
| --- | ---: | ---: |
| Scène seule (`none`) | — | 0,002 ms |
| Rendu logiciel (renderer de référence) | 632 000 | 0,046 ms |
| Capture seule | 58 500 | 0,007 ms |
| Capture, envoi et commandes Vulkan | — | 0,019 ms |

Tout le processus sur lavapipe : 29,2 G instructions et 8,4 s de CPU pour 600
trames (14 ms par trame), la composition y étant faite par le processeur.
Mémoire vidéo transmise : environ 2 062 octets par trame.

**Décision** : le logiciel reste le défaut. Le compositeur épargne environ
0,03 ms par trame au fil d'émulation, soit 0,2 % du budget de 16,7 ms, et ne
rend possible aucun agrandissement : l'image reste composée en 256×240 puis
mise à l'échelle comme celle du processeur. Il reste disponible et testé.
Aucun GPU matériel n'a été mesuré.

Identité à l'échelle 1 : `nes_vulkan` attend `c << 3` par composante, la même
expansion que `pc_widen` (RGB565), épinglée par `test_pc_frontend`.

Reproduire (le mode `vulkan` demande `-DBUILD_TESTS=ON`) :

```
ninja -C build nes_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/nes_video_bench $m 600; done
```

## Cœur et fenêtre

Cartouche synthétique de `test_nes_port.py`, hôte généré, 6 000 trames. Elle
passe l'essentiel de son temps à attendre le VBlank : ce n'est pas le coût
d'un jeu.

| Sans dessin (`--no-render`), par trame | Instructions | Temps |
| --- | ---: | ---: |
| Interpréteur | 795 000 | 0,138 ms |
| Recompilé | 98 500 | 0,007 ms |
| Portage natif (`--nes-port`) | 11 300 | 0,001 ms |

Le rendu (0,05 ms) est le premier poste d'un programme recompilé.

## Essai sans gain

Sortir du parcours des 33 tuiles le choix de la table de noms et le test de la
CHR ne gagne que 2 % (399 → 385 M instructions pour 600 trames, le compilateur
le faisait déjà en partie) : retiré. Par mode, sur ce banc, le fond coûte
environ 496 000 instructions par trame et les sprites 133 000. Aller plus loin
demanderait de traiter plusieurs tuiles par vecteur dans le renderer qui sert
d'oracle au rendu 160 colonnes et au compositeur, pour moins de 0,05 ms.
