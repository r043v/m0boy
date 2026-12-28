# Instructions hôte par plateforme

Relevé du 2026-12-11. Métrique : instructions x86 exécutées (`perf stat -e instructions:u`),
en milliards (G), **à travail émulé identique** : mêmes empreintes d'état, d'image ou d'audio
avant et après (sauf mention). Ce sont des observations des outils sur une machine donnée, pas des
mesures de matériel.

Les lignes ne se comparent pas entre elles : jeux et durées diffèrent. Quand un gain s'est fait en
plusieurs étapes mesurées à des jours différents, « avant » et « après » viennent de la première et
de la dernière étape, avec des réglages de compilation qui ont pu changer entre les deux (LTO,
`M0BOY_ARCH`).

## Optimisations du code

| Plateforme | Banc | Avant | Après | Gain | Ce qui a payé |
|---|---|---:|---:|---:|---|
| Neo Geo | Metal Slug, 3000 trames, BIOS HLE | 42,3 | 8,52 | **−80 %** | instructions 68000/Z80 enchaînées, attentes sautées, audio et sprites par blocs |
| Saturn | 240p Test Suite, 200 M pas | 194,0 | 8,7 | **−96 %** | saut générique des boucles d'attente, SH-2 enchaînés |
| Saturn | Bomberman, 200 M pas | 84,9 | 50,4 | **−41 %** | SH-2 enchaînés, filtre d'interruptions exact |
| Saturn | Clockwork Knight, 200 M pas | 97,0 | 57,7 | **−41 %** | idem |
| Saturn | R-Type Leo (deux SH-2), 200 M pas | 390,8 | 232,0 | **−41 %** | registres on-chip directs, ticks groupés |
| DOS | Ganja Farmer, 50 M instructions | 25,4 | 8,74 | **−66 %** | une copie du décodeur par opcode, attentes sautées |
| Cortex-M0+ | Celeste (META), 600 trames | 17,95 | 7,19 | **−60 %** | découverte du code, lectures SysTick sans rupture |
| SNES | un jeu, 1800 trames, natif | 25,3 | 11,46 | **−55 %** | rendu par rangées et vectorisé, SPC700 par lots |
| Mega Drive | Sonic 3, 1800 trames | 9,85 | 5,06 | **−49 %** | Z80 rapide partagé, attentes sautées, YM2612 |
| NEOGEO Pocket | un jeu, 1800 trames | 10,24 | 6,84 | **−33 %** | attentes sautées (−19 à −36 % selon le jeu), puis −13 % au décodeur |
| NEOGEO Pocket, avec couverture | Metal Slug 2nd Mission, reprise de 109 snapshots, PGO | 80,0 | 71,4 | **−11 %** | le code exécuté pendant la couverture est traduit (36 529 instructions au lieu d'une poignée) ; cycles −9 % |
| WonderSwan | un jeu, 1800 trames | 4,46 | 3,38 | **−24 %** | une copie du décodeur V30MZ par opcode |
| WonderSwan (fixture CPU, 10 trames) | 106 734 pas invités, sans harnais de ligne | 27,65 M (259,0/pas) | 2,17 M (20,3/pas) | **−92 %** | régions V30MZ, drapeaux paresseux, budget aux têtes de boucle, attentes sautées |
| WonderSwan (Rockman & Forte, 1800 trames) | total, affichage compris | 12,2 G | 9,9 G | **−19 %** | la ligne précédente mesure surtout l’attente sautée ; voir `platform/ws` |
| WonderSwan, rendu et blocs (2026-12-28) | Rockman & Forte, 1800 trames | 6,10 | 3,85 | **−37 %** | rangées de huit points (SSSE3) ; avant mesuré avec le saut conditionnel corrigé, voir `platform/ws` |
| MSX | Aleste, 1800 trames | 4,37 | 3,33 | **−24 %** | chemin rapide Z80 élargi |
| NES | un jeu, 3600 trames | 7,44 | 6,18 | **−17 %** | rendu 8 pixels à la fois, sprites testés par 4 |
| Vectrex | Gravitrex, 3000 trames | 3,16 | 2,68 | **−15 %** | rémanence traitée par 64 pixels |
| Game Boy | un jeu, 3600 trames | 1,67 | 1,50 | **−10 %** | sprites testés par 4 |
| Game Boy Color | Zelda DX, reprise de 402 snapshots, PGO | 77,8 | 31,0 | **−60 %** | fond et fenêtre dessinés par rangée de tuile (8 pixels) au lieu d'un pixel à la fois |
| PC Engine | trois HuCard, 1800 trames | — | — | **−25 à −47 %**, puis −7 à −15 % | instructions enchaînées, attentes sautées ; deux autres cartes non remesurées |
| Master System / Game Gear | 1800 trames | — | — | **−4 à −8 %** | boucles qui guettent un drapeau en RAM |

## Rendu (bancs synthétiques, 2026-12-27)

Instructions par trame des bancs vidéo, sans ROM ; même image.

| Plateforme | Banc | Avant | Après | Gain | Ce qui a payé |
|---|---|---:|---:|---:|---|
| Mega Drive | `md_video_bench soft` | 9,13 M | 3,65 M | **−60 %** | plans, sprites et priorités par mots de huit pixels |
| Neo Geo | `neogeo_video_bench vulkan`, lavapipe | 1 706 M | 201 M | **−88 %** | rejet des sprites par colonne dans le shader (CPU inchangé) |

Le rendu logiciel Neo Geo (7,18 M) n'a pas été amélioré ; les essais et la
décision Vulkan des deux consoles sont dans
[Mega Drive](platform/megadrive/VULKAN.fr.md) et
[Neo Geo](platform/neogeo/VULKAN.fr.md).

NES (632 000 instructions par trame) et PC Engine (1,16 M) : rendu logiciel
inchangé, et il reste le défaut face au compositeur Vulkan
([NES](platform/nes/VULKAN.fr.md), [PC Engine](platform/pce/VULKAN.fr.md)).
La fenêtre PC Engine ne reconvertit plus l'image en ARGB (processus entier :
−8,5 % d'instructions).

SNES : rendu logiciel de 9,8 à 6,3 M instructions par trame (1,50 à 0,60 ms) ;
Game Boy Color de 429 000 à 370 000, Game Boy inchangé (223 000). Mesures et
décisions Vulkan dans [SNES](platform/snes/VULKAN.fr.md) et
[Game Boy](platform/gb/VULKAN.fr.md).

WonderSwan : rendu logiciel de 2 947 000 à 1 529 000 instructions par trame (-49 %) ; Neo Geo Pocket de
2 596 000 à 1 824 000 (-30 %). SG-1000, MSX, Master System (0,05 à 0,11 ms) et Game Gear (0,013 ms) inchangés.
Vulkan reste une option sur ces machines (en Game Gear il coûte plus de CPU que le logiciel) et le Vectrex reste
en logiciel. Mesures et décisions dans [WonderSwan](platform/ws/VULKAN.fr.md),
[NGP](platform/ngp/VULKAN.fr.md), [SG-1000](platform/sg1000/VULKAN.fr.md), [MSX](platform/msx/VULKAN.fr.md),
[Game Gear / Master System](platform/gg/VULKAN.fr.md) et [Vectrex](VECTREX.fr.md).

## Cible PC (fenêtre SDL2)

| Banc | Avant | Après | Gain | Cause |
|---|---:|---:|---:|---|
| Game Boy, 1800 trames | ~105 | 7,2 | **−93 %** | l'attente de la trame suivante lisait l'horloge en boucle : un cœur entier occupé |
| idem, avec `--pgo` | 7,2 | 5,8 | −19 % | profil d'exécution |

Le correctif est dans le pilote PC commun (`targets/consoles/pc/pc_hw.c`).

## PGO (en plus du reste)

| Plateforme | Gain d'instructions | Remarque |
|---|---:|---|
| Saturn | −13 à −25 % | entraîné sur les mêmes disques : gain sans doute moindre ailleurs |
| Cible PC (Game Boy) | −19 % | image identique |
| GP32 | −10 % | temps −30 % |
| Mega Drive | −9 % | cycles −11 % |
| Game Gear | −7 % | cycles −12 % |
| SNES | −5 % | cycles −11 % |
| Vectrex | −6 % | temps −15 % |
| Game Boy (hôte de test) | −5 % | |
| NES | −4 % | |
| Neo Geo (clang) | non compté | environ −20 % de cycles |

LTO est activé par défaut dans tous les projets générés pour l'hôte.

## Reproduire

```sh
# tout en une commande : couverture, sources, binaire PC optimisé par profil
deepeel jeu.gb

# PGO d'un projet déjà généré, entraîné sur la commande de ton choix
cmake -DTRAIN="rom_host;--frames;1800" -P <projet>/host/m0boy_pgo.cmake

# compter
perf stat -e instructions:u <binaire> --frames 1800
```

Voir aussi [COMPILATEURS.fr.md](COMPILATEURS.fr.md).

## Limites

- Un profil PGO enregistré sur PC ne sert pas aux firmwares (META, Pokitto, AKA…) : autre
  compilateur, autre code. `--pgo` ne vaut que pour la cible `pc`.
- L'entraînement de `--pgo` repart des snapshots de deepeel pour la Game Boy, la NES, la
  Game Gear, la Master System, la SG-1000, le MSX et la NEOGEO Pocket. Ailleurs, ou sans
  snapshot, il ne couvre que 3600 trames sans entrées (démarrage et démonstration) ;
  `m0boy_pgo.cmake` permet de choisir une autre commande d'entraînement.
- Pendant l'entraînement, une image sur 32 seulement est affichée.
- Les chiffres PGO de ce tableau datent de l'entraînement sans snapshots. Mesurés sur un
  jeu Game Gear et un jeu NEOGEO Pocket, les snapshots changent très peu le total par
  rapport à un profil du démarrage seul (moins de 2 % en instructions).
- Le coût restant le plus lourd : l'audio FM (Mega Drive, Neo Geo) et les deux SH-2 entrelacés
  instruction par instruction quand le second travaille (Saturn).
