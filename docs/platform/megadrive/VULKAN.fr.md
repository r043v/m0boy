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

## Coût CPU et décision

Mesure du 27/12/2026, `md_video_bench` (clang, Release), 600 trames, processeur
x86-64 partagé, Vulkan sur lavapipe. La scène générée affiche les deux plans, la
fenêtre et 32 sprites, avec tuiles et défilement animés et palette modifiée en
cours de trame.

| Par trame | Instructions du processus | Temps du fil d'émulation |
| --- | ---: | ---: |
| Rendu logiciel avant (un pixel à la fois) | 9 134 000 | 0,64 ms |
| Rendu logiciel (huit pixels par mot) | 3 654 000 | 0,32 à 0,33 ms |
| Capture seule (pour Vulkan) | 78 000 | 0,006 ms |
| Capture, envoi et commandes Vulkan | — | 0,023 à 0,06 ms |

Le temps du fil d'émulation (`CLOCK_THREAD_CPUTIME_ID`) laisse de côté la
composition : sur lavapipe elle s'exécute sur d'autres fils (5,5 ms par trame
pour tout le processus), sur un GPU elle quitte le CPU.

**Décision** : le compositeur Vulkan est gardé. Il retire au fil d'émulation
de l'ordre de 0,3 ms par trame (80 à 93 %). Le rendu logiciel reste le défaut :
avec 0,32 ms, soit 2 % du budget d'une trame, il convient partout, et il est
plus sobre que la composition sur un périphérique Vulkan logiciel. Aucune
résolution interne supérieure à celle de la console n'est proposée :
l'agrandissement est fait à la présentation par les deux chemins.

Aucun GPU matériel n'a été mesuré.

Reproduire :

```
ninja -C build md_video_bench
for m in none soft capture vulkan; do perf stat -e instructions:u,task-clock build/bin/md_video_bench $m 600; done
```

Le mode `vulkan` demande une construction avec `-DBUILD_TESTS=ON`.

## Rendu logiciel

Sur un hôte 64 bits, plans et sprites sont peints huit pixels par mot et la
composition des priorités se fait sur le mot (`MD_VIDEO_SWAR`). Les cartes
32 bits gardent le code par pixel et le noyau Xtensa. Le test
`megadrive_render` compare les deux sur 600 scènes aléatoires.

## Cœur

Sans dessin (`md_pc --frames 1800`, projets générés depuis des cartouches
synthétiques, couverture de leur propre exécution) : 68000 aléatoire
0,82 M instructions et 0,07 ms par trame ; pilote Z80 avec PSG et YM2612
1,66 M et 0,14 ms. Le rendu reste le premier poste.
