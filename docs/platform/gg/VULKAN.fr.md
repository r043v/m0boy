# Game Gear et Master System : rendu vidéo Vulkan

Les projets PC générés (`--system gg --target pc` et
`--system sms --target pc`) savent composer l'image du VDP Sega avec un seul
shader de calcul (`targets/gamegear/video/sega_vdp.comp`), partagé par les
deux machines : mode 4 (CRAM 12 bits Game Gear ou 6 bits Master System,
défilement, priorité, sprites du mode 4) et modes TMS9918 hérités (Graphics
I/II, texte, multicolore). Le renderer SDL reste le défaut ; `--video vulkan`
(ou `M0BOY_VIDEO=vulkan`) demande Vulkan.

## Utilisation

- Les sources du backend sont copiées dans le projet généré, mais ne sont
  compilées que si CMake trouve les en-têtes Vulkan et `glslangValidator`
  (`m0_vulkan.cmake` du projet, ou bloc `needs vulkan glslang` de
  `m0boy.build`). Sans eux, le projet compile et fonctionne sans Vulkan.
- Sans périphérique Vulkan utilisable, le programme reprend le renderer SDL.
- La capture de ligne vit dans `targets/gamegear/video/gg_capture.c` ; le
  runtime marque ses écritures VRAM par blocs de 256 octets
  (`GG_VIDEO_CAPTURE`). `m0_vcapture.c` n'a pas été modifié.
- La capture suit la fenêtre affichée : 160×144 (lignes 24 à 167, colonnes 48
  à 207) pour la Game Gear, 256×192 pour la Master System. Les écritures en
  cours de ligne ne sont pas représentées ; un chargement d'état ou une
  réinitialisation remarque tous les blocs.

## Fonctionnement

1. À chaque ligne du VDP, `gg_capture_line` enregistre les seize registres,
   le défilement vertical verrouillé de la trame, la base de la table des
   sprites et le type de machine, les blocs VRAM modifiés et la CRAM (64
   octets).
2. `m0_vk_composite` envoie les blocs au GPU et lance `sega_vdp.comp` ; le
   shader recalcule la palette depuis la CRAM et restitue le mode 4 et les
   modes TMS exactement comme le renderer logiciel.
3. L'image n'est jamais relue pendant le jeu ; elle l'est pour `--ppm` et
   l'empreinte finale.

## Vérification

Le renderer logiciel (`targets/gamegear/runtime/gg_vdp.c`) est l'oracle. Deux
tests C compilent la même source (`targets/gamegear/tests/gg_vulkan_test.c`)
avec la configuration Game Gear puis Master System :

- `gamegear_vulkan` et `mastersystem_vulkan` comparent pixel à pixel
  88 trames synthétiques par machine (VRAM, CRAM, registres, sprites et
  modes TMS aléatoires, écritures en cours d'image) ;
- `tests/test_pc_target.py` génère les projets PC Game Gear et Master System,
  les construit avec et sans en-têtes Vulkan et compare l'image
  `--video vulkan` à celle du renderer SDL.

La branche TMS de `gg_render_line` en mode natif Master System initialise
désormais la palette fixe (`tms_palette`) avant d'utiliser `tms_solid` : sans
cela le rendu logiciel PC sortait des lignes noires pour ces modes, alors que
le chemin console et le shader utilisent la palette fixe.

Résultat sur lavapipe (llvmpipe) : identique au pixel près ; aucun GPU
matériel ni écran réel n'a été essayé.

## Coût CPU

Mesures du 27/12/2026, `perf stat -e instructions:u`, `gg_video_bench` et
`sms_video_bench` (clang, Release), 600 trames. La scène générée est un mode
4 plein : tuiles, carte, sprites, CRAM, huit tuiles animées, déplacement des
sprites et changement de défilement horizontal en cours de trame. Le coût de
la même scène avec des lignes jetées (`none`) est soustrait.

| Instructions CPU par trame | Game Gear | Master System |
| --- | ---: | ---: |
| Rendu logiciel (rendu des lignes et recopie) | 176 000 | 617 000 |
| Capture (registres, blocs modifiés, CRAM) | 42 200 | 55 200 |
| Rapport | 4,2 | 11,2 |

Mémoire vidéo transmise : environ 4 501 octets par trame en Game Gear et
5 013 octets en Master System (VRAM entière la première trame, puis blocs
marqués et CRAM modifiée).

Ce que ces chiffres ne comptent pas : le pilote Vulkan, la composition
elle-même (sur lavapipe elle s'exécute sur le CPU), la présentation et le
marquage des écritures.

Reproduire :

```
ninja -C build gg_video_bench sms_video_bench
perf stat -e instructions:u build/bin/gg_video_bench none 600
perf stat -e instructions:u build/bin/gg_video_bench soft 600
perf stat -e instructions:u build/bin/gg_video_bench capture 600
perf stat -e instructions:u build/bin/sms_video_bench none 600
perf stat -e instructions:u build/bin/sms_video_bench soft 600
perf stat -e instructions:u build/bin/sms_video_bench capture 600
```

## Temps du fil d'émulation et décision (27/12/2026)

`gg_video_bench` et `sms_video_bench soft|capture|vulkan 1200` : temps CPU du seul fil d'émulation (meilleur de
trois passes, machine chargée) ; instructions du fil principal, scène comprise.

| Par trame | Game Gear | Master System |
| --- | ---: | ---: |
| Logiciel | 0,013 ms, 206 000 instr. | 0,054 ms, 649 000 instr. |
| Capture seule | 0,004 ms | 0,005 ms |
| Vulkan (capture et pilote) | 0,016 à 0,021 ms, 280 000 instr. | 0,018 ms, 293 000 instr. |

**Décision** : en Game Gear, Vulkan coûte **plus** de CPU que le rendu logiciel ; en Master System il gagne
0,04 ms. Le logiciel reste le défaut des deux ; SDL agrandit déjà la texture sur le GPU.

Essai retiré : décoder les huit pixels d'une tuile par mots de 32 bits dans `sms_bg_indices` augmente les
instructions de 4 % (649 000 à 677 000), le compilateur vectorisant déjà la boucle d'origine.

Identité à l'échelle 1 : passage long du 27/12/2026, 2200 trames aléatoires identiques par machine (lavapipe).
