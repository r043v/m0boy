# Game Boy Advance : rendu vidéo Vulkan

Le projet PC généré (`--system gba --target pc`) et la fenêtre du runtime
GBA savent composer l'image de la console avec un shader de calcul
(`targets/gba/video/gba_ppu.comp`). Le renderer SDL reste le défaut ;
`--video vulkan` (ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## État du plan

- [x] Capture par ligne des registres, des origines et paramètres affines,
      des fenêtres, de la mosaïque et des blocs VRAM/OAM/palette modifiés.
- [x] Marquage des blocs après les écritures effectives du bus (tailles,
      miroirs, trou bitmap, DMA, BIOS HLE et code AOT passant par le bus) ;
      palette changée à chaque HBlank et deux écritures dans le même bloc
      entre deux captures testées. `m0_vcapture.c` n'a pas été modifié.
- [x] Shader décodeur de tuiles : modes 0 à 5 (texte, affine, bitmap 3/4/5),
      pages, transparence, limites, objets (budget de cycles, affines
      doubles, priorité transmise par un pixel transparent, égalités,
      fenêtre objet, semi-transparent), fenêtres, mosaïque, mélanges,
      luminosité, blanc forcé et échange du vert par paire de pixels.
- [x] Rendu logiciel conservé comme oracle ; images identiques au pixel
      près sur des fixtures synthétiques couvrant les modes 0 à 5.
- [x] Option `--video vulkan`, SDL par défaut et repli sur SDL ; projets
      générés compilant avec et sans Vulkan.
- [x] Coût processeur par trame mesuré sous lavapipe.
- [ ] Comparaison des blocs de 256 octets et de 1 Kio.
- [ ] File circulaire de ressources et soumissions sans attente CPU (le
      backend commun garde une soumission et une attente par trame).
- [ ] Mesures sur cartouches réelles et décision du défaut : la tâche
      n'utilise que des fixtures synthétiques.
- [ ] HD affine.

## Utilisation

- Les sources du backend commun et de la capture sont copiées dans le projet
  généré (`video/`, `gba/video/`), mais ne sont compilées que si CMake trouve
  les en-têtes Vulkan et `glslangValidator` (`m0_vulkan.cmake` du projet ou
  bloc `needs vulkan glslang` de `m0boy.build`). Sans eux, le projet compile
  et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture vit dans `targets/gba/video/gba_capture.c` ; le runtime marque
  ses écritures VRAM, palette et OAM par blocs de 256 octets
  (`GBA_VIDEO_CAPTURE`). Un seul processus capture une machine à la fois.
- La capture suit les 160 lignes visibles de 240 points. Les écritures en
  cours de ligne ne sont pas représentées ; un chargement d'état invalide la
  mémoire du compositeur et, s'il tombe en milieu de trame, laisse la fin de
  cette trame au logiciel avant de réarmer le GPU pour la trame suivante.
- `--ppm FICHIER` et les variables `M0_FRAMES` / `M0_PPM` pilotent une sortie
  sans écran ; la fenêtre s'ouvre avec `--play` (ou automatiquement avec ces
  variables dans un projet PC généré).

## Fonctionnement

1. À chaque ligne visible, `gba_capture_line` enregistre le `DISPCNT`,
   l'échange du vert, les quatre `BGxCNT`, les huit défilements, les quatre
   origines affines courantes, les huit paramètres affines, les lignes de
   mosaïque, les registres de fenêtres, de mosaïque et d'effets, et les blocs
   VRAM, palette et OAM modifiés.
2. Le rendu logiciel de la ligne est sauté quand la capture est active ;
   l'avancement des origines affines reste exécuté une fois par ligne. Le
   shader restitue les modes 0 à 5, les quatre fonds texte, les fonds
   affines, les bitmap, les 128 sprites dans l'ordre du budget, les fenêtres
   et leurs recouvrements, la mosaïque verticale et horizontale, les mélanges
   et luminosités et l'échange du vert. Il sort des mots ARGB8888 selon la
   même conversion que `pc_widen` ; aucune image n'est relue pendant le jeu,
   seulement pour `--ppm` et les empreintes.
3. `m0_vk_composite` envoie les seuls blocs modifiés et lance `gba_ppu.comp`
   avec les dépendances transfert → calcul → présentation du backend commun.

## Vérification

Le renderer logiciel (`targets/gba/runtime/gba_ppu.c`, `gba_draw_line`) est
l'oracle. Le test `gba_vulkan` (`targets/gba/tests/gba_vulkan_test.c`)
compare pixel à pixel 24 trames synthétiques aléatoires couvrant les modes 0
à 5, les registres, la VRAM, la palette, l'OAM, les défilements, les origines
et paramètres affines, les fenêtres, la mosaïque, les effets et l'échange du
vert, avec des modifications en cours de trame et des transferts partiels.
Le test `gba_capture` (`targets/gba/runtime/test_gba_capture.c`) vérifie les
marques du bus, le regroupement de deux écritures dans un même bloc, une
palette modifiée à chaque ligne et le DMA.

Le projet PC généré a été vérifié avec et sans Vulkan sur la cartouche
synthétique de `tests/gba_fixture.py` : image `--ppm` identique au pixel près
entre SDL, `--video vulkan` et le repli sans Vulkan, son et état inchangés.

Résultat sur lavapipe (llvmpipe) uniquement : identique au pixel près ; aucun
GPU matériel ni écran réel n'a été essayé.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `gba_video_bench`
(clang, Release), 600 trames, médiane de trois passages. La scène générée
affiche quatre fonds texte, 128 sprites (affines, semi-transparents et
fenêtre), des fenêtres, un mélange, la mosaïque, des tuiles et une palette
animées, du défilement et des écritures en cours de trame. Le coût de la
même scène avec des lignes jetées (`none`) est soustrait.

| Instructions CPU par trame | Valeur |
| --- | ---: |
| Lignes jetées (`none`) | 17 572 |
| Rendu logiciel (moins `none`) | 7 511 615 |
| Capture (moins `none`) | 185 952 |
| Rapport | 40,4 |

Mémoire vidéo transmise : environ 1 957 octets par trame en moyenne sur
600 trames (100 352 octets pour la première trame complète, puis uniquement
les blocs modifiés).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build gba_video_bench
perf stat -e instructions:u build/bin/gba_video_bench none 600
perf stat -e instructions:u build/bin/gba_video_bench soft 600
perf stat -e instructions:u build/bin/gba_video_bench capture 600
```
