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

## Coût CPU et décision

Mesure du 27/12/2026, `neogeo_video_bench` (clang, Release), 600 trames,
processeur x86-64 partagé, Vulkan sur lavapipe. La scène générée affiche la
couche fixe et des sprites zoomés jusqu'à la limite de 96 par ligne, palette et
tuiles animées.

| Par trame | Instructions du processus | Temps du fil d'émulation |
| --- | ---: | ---: |
| Rendu logiciel (sélection des sprites comprise) | 7 181 000 | 0,61 ms |
| Capture seule (pour Vulkan) | 417 000 | 0,031 ms |
| Capture, envoi et commandes Vulkan | — | 0,11 à 0,15 ms |
| Tout le processus sur lavapipe, avant | 1 706 000 000 | (410 ms en tout) |
| Tout le processus sur lavapipe, après | 201 000 000 | (91 à 101 ms en tout) |

Le compositeur parcourait pour chaque pixel toute la liste de sprites de la
ligne, ROM comprise. Il rejette désormais un sprite par sa colonne avant d'en
lire autre chose, ne lit que la demi-rangée qui porte le pixel, et reçoit la
longueur de la liste de la capture. Même image (`neogeo_vulkan`).

**Décision** : le compositeur Vulkan est gardé pour les machines avec GPU : le
fil d'émulation passe d'environ 0,61 à 0,11-0,15 ms par trame. Il reste
coûteux à composer : sur un périphérique logiciel il ne tient pas 60 images par
seconde. Le rendu logiciel reste donc le défaut. Aucun GPU matériel n'a été
mesuré.

Reproduire :

```
ninja -C build neogeo_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/neogeo_video_bench $m 600; done
```

Le mode `vulkan` demande une construction avec `-DBUILD_TESTS=ON`.

## Rendu logiciel : essais sans gain

Les sprites de pleine largeur sont déjà peints par mot. Deux essais sur les
sprites rétrécis ont été retirés car ils coûtaient plus que la boucle par
pixel sur ce banc : resserrer les colonnes gardées dans le mot puis peindre les
huit (7,18 → 7,43 M instructions par trame), et ne parcourir que les bits du
masque de zoom (7,18 → 7,69 M).

## Cœur

Sans dessin (`neogeo_host --frames 1800 --no-render`, portage natif de la
cartouche synthétique de `test_ng_port.py`) : 0,60 M instructions et 0,05 ms
par trame sans le son, 1,22 M et 0,09 ms avec. La cartouche passe l'essentiel
de son temps en attente, sautée : ce n'est pas le coût d'un jeu.
