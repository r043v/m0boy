# m0boy

*English version: [README.md](README.md).*

**m0boy transforme des jeux de console en programmes natifs** : des programmes SDL2 pour le PC, et des firmwares
pour de petites consoles portables (Gamebuino META, Pokitto, ESPboy, Gamebuino AKA, ODROID-GO).

C'est la moitié compilateur d'une boucle fermée. [deepeel](https://github.com/r043v/deepeel) joue une ROM pour
découvrir ce qu'est son code ; m0boy compile cette couverture en C et la lie à un petit runtime qui remplace le
matériel d'origine ; ce qui n'a été ni prouvé ni vu passe par un petit interpréteur, le jeu démarre donc quand
même. La couverture est le contrat : m0boy ne cherche aucun code par lui-même.

## Niveau par plateforme

<!-- levels:begin (tools/readme_levels.py in deepeel) -->

Ces pourcentages sont une **grille de maturité**, et non la part du code d'un jeu qui est découverte ou compilée : ce total est inconnu et change d'un jeu à l'autre. Chaque critère pèse autant. ● fait, avec un test ou un rejeu documenté · ◐ partiel · ○ absent · — sans objet (hors calcul).

| Plateforme source | Couverture | Recompilation |
|---|---:|---:|
| Game Boy | 90 % | 100 % |
| Game Boy Color | 100 % | 70 % |
| NES | 90 % | 100 % |
| SNES | 70 % | 80 % |
| SG-1000 | 60 % | 100 % |
| Master System | 80 % | 100 % |
| Game Gear | 80 % | 100 % |
| MSX1 | 60 % | 100 % |
| PC Engine | 70 % | 100 % |
| PC Engine CD | 60 % | 60 % |
| Mega Drive | 90 % | 100 % |
| Neo Geo MVS | 100 % | 80 % |
| Neo Geo Pocket | 80 % | 80 % |
| WonderSwan | 90 % | 80 % |
| Vectrex | 67 % | 60 % |
| Saturn | 80 % | 70 % |
| Game Boy Advance | 80 % | 60 % |
| GP32 | 33 % | 30 % |
| DOS | 67 % | 40 % |
| META firmware (Cortex-M0+) | 67 % | 60 % |
| Pokitto firmware (Cortex-M0+) | 67 % | 40 % |
| PICO-8 (Lua) | — | 62 % |
| **Ensemble** | **75 %** | **76 %** |

### Couverture

| Plateforme source | Exploré | Carte relue sans manque | Éclaireur natif | Films TAS | Film synchrone | % |
|---|:---:|:---:|:---:|:---:|:---:|---:|
| Game Boy | ● | ● | ● | ● | ◐ | 90 % |
| Game Boy Color | ● | ● | ● | ● | ● | 100 % |
| NES | ● | ● | ● | ● | ◐ | 90 % |
| SNES | ● | ● | ○ | ● | ◐ | 70 % |
| SG-1000 | ● | ● | ○ | ● | ○ | 60 % |
| Master System | ● | ● | ● | ● | ○ | 80 % |
| Game Gear | ● | ● | ● | ● | ○ | 80 % |
| MSX1 | ● | ● | ○ | ● | ○ | 60 % |
| PC Engine | ● | ● | ○ | ● | ◐ | 70 % |
| PC Engine CD | ● | ● | ○ | ● | ○ | 60 % |
| Mega Drive | ● | ● | ● | ● | ◐ | 90 % |
| Neo Geo MVS | ● | ● | ● | ● | ● | 100 % |
| Neo Geo Pocket | ● | ● | ● | ● | ○ | 80 % |
| WonderSwan | ● | ● | ● | ● | ◐ | 90 % |
| Vectrex | ● | ● | ○ | — | — | 67 % |
| Saturn | ● | ○ | ● | ● | ● | 80 % |
| Game Boy Advance | ● | ○ | ● | ● | ● | 80 % |
| GP32 | ● | ○ | ○ | — | — | 33 % |
| DOS | ● | ● | ○ | — | — | 67 % |
| META firmware (Cortex-M0+) | ● | ● | ○ | — | — | 67 % |
| Pokitto firmware (Cortex-M0+) | ● | ● | ○ | — | — | 67 % |
| PICO-8 (Lua) | — | — | — | — | — | — |

### Recompilation

| Plateforme source | Natif vérifié | Mode portage | Coût surveillé | Vulkan | Console portable | % |
|---|:---:|:---:|:---:|:---:|:---:|---:|
| Game Boy | ● | ● | ● | ● | ● | 100 % |
| Game Boy Color | ● | ◐ | ● | ● | ○ | 70 % |
| NES | ● | ● | ● | ● | ● | 100 % |
| SNES | ● | ● | ● | ● | ○ | 80 % |
| SG-1000 | ● | ● | ● | ● | ● | 100 % |
| Master System | ● | ● | ● | ● | ● | 100 % |
| Game Gear | ● | ● | ● | ● | ● | 100 % |
| MSX1 | ● | ● | ● | ● | ● | 100 % |
| PC Engine | ● | ● | ● | ● | ● | 100 % |
| PC Engine CD | ● | ○ | ● | ● | ○ | 60 % |
| Mega Drive | ● | ● | ● | ● | ● | 100 % |
| Neo Geo MVS | ● | ● | ● | ● | ○ | 80 % |
| Neo Geo Pocket | ● | ● | ● | ● | ○ | 80 % |
| WonderSwan | ● | ● | ● | ● | ○ | 80 % |
| Vectrex | ● | ○ | ● | ○ | ● | 60 % |
| Saturn | ● | ● | ◐ | ● | ○ | 70 % |
| Game Boy Advance | ● | ◐ | ◐ | ● | ○ | 60 % |
| GP32 | ● | ○ | ◐ | ○ | ○ | 30 % |
| DOS | ● | ○ | ● | ○ | ○ | 40 % |
| META firmware (Cortex-M0+) | ● | ○ | ● | ○ | ● | 60 % |
| Pokitto firmware (Cortex-M0+) | ● | ○ | ● | ○ | ○ | 40 % |
| PICO-8 (Lua) | ◐ | — | ● | ○ | ● | 62 % |

**Couverture** (deepeel) : la machine tourne et s'explore par fourches ; le recompilateur relit la carte exportée et ne laisse aucune
instruction à interpréter sur les fixtures ; les campagnes recompilent le jeu et le font explorer ; les films TAS
de la plateforme s'ouvrent ; un film de référence se rejoue en synchro (● jusqu'au bout, ◐ sur une partie).

**Recompilation** (m0boy) : code natif comparé à l'interpréteur ou à une machine de référence ; mode portage
testé (le jeu comme programme C plutôt que machine émulée) ; instructions hôte par instruction invitée
surveillées par CTest ; rendu Vulkan ; console portable en plus du PC.

<!-- levels:end -->

## Démarrer

```bash
build/bin/m0boy jeu.gb               # jouer
deepeel jeu.gb                       # recompiler pour cet ordinateur (explorer, construire, entraîner)
build/bin/m0boy jeu.gb pokitto       # autre console : projet, et firmware si la chaîne d'outils est là
```

Jouer ne demande que la ROM. Les touches sont celles de la fenêtre PC ; `--frames N --ppm vue.ppm` tourne sans
attendre et enregistre la dernière image. La couverture est cherchée à côté de la ROM (`<nom>.deepeel/` ou
`<nom>.cov`) ; à défaut, deepeel est lancé (`DEEPEEL=`, le `PATH` ou `../memscan/build`). La sortie va dans
`<nom>.m0boy/`.

## Ce qui tourne où

| Source | Harnais de bureau | META | Pokitto | ESPboy | AKA | ODROID-GO | PC (SDL2) |
|---|---|---|---|---|---|---|---|
| Game Boy (DMG) | — | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SG-1000, Master System, Game Gear | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| MSX1 | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PICO-8 | ✅ | ✅ | ✅ | ✅ | ✅ | — | ✅ |
| NES | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PC Engine | ✅ | — | — | — | ✅ | — | ✅ |
| Vectrex | — | ✅ | — | — | ✅ | — | ✅ |
| Mega Drive | ✅ | — | — | — | ✅ | — | ✅ |
| Neo Geo Pocket, SNES, WonderSwan, Neo Geo | ✅ | — | — | — | — | — | ✅ |
| Saturn, GP32, Game Boy Advance | ✅ | — | — | — | — | — | ✅ |
| DOS | ✅ | — | — | — | — | — | — |
| Firmware META / Pokitto (META seul sur AKA) | — | — | — | — | ✅ | — | ✅ |

Une coche dit que le projet se génère, et non que tous les jeux sont jouables. La matrice des capacités est
`m0recomp --list-systems`.

| | Gamebuino META | Pokitto | ESPboy |
|---|---|---|---|
| Puce | SAMD21, Cortex-M0+ à 70 MHz | LPC11U68, Cortex-M0+ à 72 MHz | ESP8266 à 80/160 MHz |
| Mémoire | 32 Kio de RAM, 240 Kio de flash pour le jeu | 36 Kio de RAM, 228 Kio de flash | 80 Kio de RAM, 4 Mio de flash |
| Écran | 160×128 | 220×176 | 128×128 |

## Comment ça marche

- **Compilation guidée par la couverture** : ce que deepeel a prouvé (exploration, rejeux TAS, sessions jouées)
  est compilé, le plus exécuté d'abord.
- **Mode fidèle et mode portage** : la construction fidèle garde la sémantique du processeur source et se compare
  à l'interpréteur ; le portage fait du jeu un programme C, avec appels directs et attentes natives.
- **Toute taille de ROM** sur les consoles : secteurs froids compressés, puis lus sur la carte SD à travers un
  cache ; la RAM de cartouche en trop vit dans un `.SAV`.

## Construire et tester

CMake 3.20+, Ninja, un compilateur C/C++, Python 3, zlib ; PlatformIO pour la META et l'ESPboy. PICO-8 demande
une copie de [femto8](https://github.com/benbaker76/femto8) (`FEMTO8_DIR`, `../femto8` par défaut).

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./compile.sh                   # demande la console (META par défaut)
TARGET=pokitto ./compile.sh
cmake -P cmake/pgo.cmake       # construction hôte guidée par profil (GCC)
```

Chaque jeu arrive dans `roms/<console>/<système>/<Jeu>.zip`, à décompresser à la racine de la carte SD.
[gm0](https://github.com/r043v/gm0) fait tourner les firmwares META et Pokitto sans console.

## Limites

- La Game Boy Color est pour le PC (`--target pc --cgb`) ; les consoles tournent en mode DMG.
- Timing Game Boy simplifié, pas de câble link. SG-1000 : sans banques, jusqu'à 48 Kio. Master System : pas de
  son FM. Les cartouches PICO-8 doivent tenir dans le tas.
- Le code jamais atteint par les sessions est interprété, bien plus lentement.
- Les performances marquées **estimate** ou **gm0** ne sont pas des mesures sur console.

## Documentation

[Guide](docs/GUIDE.fr.md), [multi-système](docs/MULTI_SYSTEM.fr.md), et par système :
[GB](docs/GB_CONFORMANCE.fr.md), [Sega 8 bits](docs/KOREAN150.fr.md), [MSX](docs/MSX.fr.md),
[PICO-8](docs/PICO8.fr.md), [NES](docs/platform/nes/RECOMPILATION.fr.md), [PC Engine](docs/PCE.fr.md), [Vectrex](docs/VECTREX.fr.md),
[Mega Drive](docs/MEGADRIVE.fr.md), [SNES](docs/SNES.fr.md), [Neo Geo Pocket](docs/NGP.fr.md),
[Neo Geo](docs/NEOGEO.fr.md), [GBA](docs/GBA.fr.md).

## Organisation

- `recompiler/` — `m0recomp` : registre des systèmes, un traducteur par processeur (`src/cpu/`), générateurs par
  système (`src/system/`).
- `targets/<système>/` — runtime, interfaces et hôtes de test ; `targets/common/` est partagé.
- `targets/consoles/` — pilotes et modèles de projet des consoles.
- `tools/`, `tests/`, `docs/` — outils, tests, guides.

## Crédits et licence

**m0boy est volontairement et massivement vibe codé**, par GLM, Claude et GPT ; r043v guide les agents, essaie
sur les consoles et fait les choix. Aucune ligne de ce que m0boy ajoute à son point de départ n'a été écrite à la
main. MIT, voir [LICENSE](LICENSE). Aucune ROM ni aucun firmware construit n’est fourni : ne convertissez
que les jeux que vous possédez.
