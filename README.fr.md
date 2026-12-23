# m0boy

**Des jeux Game Boy, SG-1000, Game Gear, Master System, MSX, NES, PICO-8,
Vectrex, PC Engine, Mega Drive, Neo Geo Pocket et SNES compilés en firmwares
natifs pour de petites consoles (Gamebuino META, Pokitto, ESPboy, et plus
récemment Gamebuino AKA et ODROID-GO) et en programmes SDL2 pour le PC.**

*English version: [README.md](README.md).*

m0boy est la moitié compilateur d'une boucle fermée : **deepeel** joue à une
ROM pour découvrir ce que son code est vraiment (exploration à fourches,
rejeux TAS, sessions jouées), **m0boy** consomme cette couverture pour
recompiler en C le code prouvé et laisser un petit interpréteur porter le
reste, et **gm0** est le banc d'essai qui rejoue les firmwares et enregistre
les sessions qui étendent la build suivante. La couverture est le contrat
entre les trois.

Pour les systèmes recompilés, m0boy traduit le code du jeu en C, le compile
pour le processeur de la cible et le lie à un petit runtime qui remplace le
matériel d'origine. Le code que le recompilateur n'a pas pu prouver ou n'a
jamais vu tourner passe par un petit interpréteur : tout jeu démarre. Saturn
et Neo Geo MVS tournent dans leurs propres interpréteurs sur PC (voir les
[notes Neo Geo](docs/NEOGEO.fr.md)). GP32 et Game Boy Advance partagent un
même cœur ARMv4T, qui sert à l'exécution comme au code recompilé (voir les
[notes GBA](docs/GBA.fr.md)).

| | Gamebuino META | Pokitto | ESPboy |
|---|---|---|---|
| Puce | SAMD21, Cortex-M0+ à 70 MHz | LPC11U68, Cortex-M0+ à 72 MHz | ESP8266 à 80/160 MHz |
| Mémoire | 32 Kio de RAM, 240 Kio de flash pour le jeu | 36 Kio de RAM, 228 Kio de flash | 80 Kio de RAM, 4 Mio de flash |
| Écran | 160×128 | 220×176 | 128×128 |
| Version du runtime | 0.10.67 | 0.10.40 | 0.3.11 |

Cibles plus récentes sur le cœur ESP32 commun (`targets/common/consoles/esp32/`,
PlatformIO) et la fenêtre PC : Gamebuino AKA (ESP32-S3, 320×240), ODROID-GO
(ESP32-WROVER) et PC (SDL2, résolution native, runtime 0.2.5). Quel système
peut générer pour quelle console vient de la matrice de capacités
(`m0recomp --list-systems`).

## Démarrage rapide

```bash
build/bin/m0boy jeu.gb               # y jouer
deepeel jeu.gb                       # le recompiler pour cette machine (exploration, construction, entraînement)
build/bin/m0boy jeu.gb pokitto       # autre console : projet (+ firmware si la chaîne d'outils existe)
```

Pour jouer, la ROM suffit : Game Boy (Color), NES (mappers 0 et 2), PC Engine,
Neo Geo Pocket, Game Gear, Master System, SG-1000, MSX (première génération),
Super NES, WonderSwan, Mega Drive et Neo Geo (zip MAME). Les touches sont celles de
la fenêtre PC ; `--frames N --ppm image.ppm` tourne sans attendre et enregistre
la dernière image.

F5 sauve l'état à côté de la ROM (`jeu.gb.state`), F7 le recharge ;
`--save-state F` (écrit en quittant) et `--load-state F` font de même en ligne
de commande. Disponible pour Game Boy, NES, Game Gear, Master System, SG-1000,
MSX et Neo Geo Pocket.

Pour construire, on nomme une cible (`pc`, `meta`, `pokitto`, `espboy`,
`odroid`, `aka`). La couverture est cherchée à côté de la ROM (`<nom>.deepeel/`
ou `<nom>.cov`) ; absente, deepeel est lancé sur la ROM et reprend seul une
analyse existante (`DEEPEEL=/chemin`, le `PATH` ou le voisin
`../memscan/build`). Sortie dans `<nom>.m0boy/` (archive release + archive des
sources générées).

Le recompilateur est aussi une bibliothèque (`m0boy/build.h`,
`m0recomp_build`) : deepeel la lie, donc `deepeel jeu.gb` seul va de la ROM au
binaire entraîné.

Les binaires hôtes (m0recomp, lecteurs, runtimes) sont
construits avec LTO quand la chaîne d'outils la supporte ; les firmwares
générés par `compile.sh` ne sont pas concernés. Une construction
profil-guidée entraîne sur la suite CTest du dépôt :

```bash
cmake -P cmake/pgo.cmake   # -> build-pgo/obj/bin (gcc requis)
```

## Ce qui tourne où

| Source | Harnais bureau | META | Pokitto | ESPboy | AKA | ODROID-GO | PC (SDL2) |
|---|---|---|---|---|---|---|---|
| Game Boy (DMG) | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| SG-1000 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Game Gear | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| Master System | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| MSX1 (expérimental) | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PICO-8 | ✅ | ✅ | ✅ | ✅ | ✅ | — | ✅ |
| NES (expérimental) | ✅ | ✅ | ✅ | — | — | — | ✅ |
| PC Engine (expérimental) | ✅ | — | — | — | ✅ | — | ✅ |
| Vectrex (expérimental) | — | ✅ | — | — | ✅ | — | ✅ |
| Mega Drive (expérimental) | ✅ | — | — | — | ✅ | — | ✅ |
| Neo Geo Pocket / Color (expérimental) | ✅ | — | — | — | — | — | ✅ |
| SNES (expérimental) | ✅ | — | — | — | — | — | ✅ |
| Saturn (expérimental, interpréteur) | ✅ | — | — | — | — | — | ✅ |
| GP32 (expérimental) | ✅ | — | — | — | — | — | ✅ |
| Game Boy Advance (expérimental) | ✅ | — | — | — | — | — | ✅ |
| Source M0+ : firmware META / Pokitto | — | — | — | — | ✅ | — | ✅ |

Une coche dit que le projet se génère, pas que le jeu est entièrement
jouable ; ce qui a été exécuté, sur quoi et avec quelle étiquette de preuve
(**vérifié**, gm0, **console**, **estimé**) est dans les notes de chaque
système.

Notes par système : Game Boy (`docs/GB_CONFORMANCE.fr.md`), Sega 8 bits
(`docs/KOREAN150.fr.md`), MSX (`docs/MSX.fr.md`), PICO-8 (`docs/PICO8.fr.md`),
NES / PCE / Vectrex / Mega Drive / SNES
(`docs/{NES,PCE,VECTREX,MEGADRIVE,SNES}.fr.md`), Neo Geo Pocket
(`docs/NGP.fr.md`), multi-systèmes (`docs/MULTI_SYSTEM.fr.md`). Le guide
utilisateur complet est [docs/GUIDE.fr.md](docs/GUIDE.fr.md).

## Comment ça marche

- **Compilation guidée par le jeu** : avant de compiler, `compile.sh` joue
  au jeu sur l'hôte — sessions aléatoires, session sans entrée, et
  exploration guidée par la couverture qui garde un instantané de chaque
  état où du nouveau code est apparu. Les sessions sont gardées par ROM dans
  un magasin partagé par toutes les cibles (`profiles/<système>/<jeu>/`) ;
  une session que vous jouez vous-même les étend.
- **Balayage statique** : chaque octet est classé (bourrage, tables de
  pointeurs), puis des runs d'instructions spéculatifs ne comptent comme
  code que s'ils atteignent une fin inconditionnelle sans opcode illégal.
  La flash reçoit le code compilé, le plus exécuté d'abord, puis le code
  balayé que les sessions n'ont jamais atteint.
- **Repli fidèle** : le C généré garde la sémantique du CPU source ; un
  build précis (`--meta-precise`) est **vérifié** identique à
  l'interpréteur (Super Mario Land, toutes les cartouches SG-1000 et Game
  Gear des collections de test).
- **Toute taille de ROM** : compression des secteurs froids, puis
  streaming carte SD par un cache adaptatif ; la RAM cartouche au-delà de ce
  que la console peut donner vit dans un `.SAV` sur la carte.

## Mise en route

CMake 3.20+, Ninja, un compilateur C/C++ hôte, Python 3, zlib ; PlatformIO
pour la META et l'ESPboy. PICO-8 demande un checkout
[femto8](https://github.com/benbaker76/femto8) (`FEMTO8_DIR`, défaut
`../femto8`).

```bash
cmake -G Ninja -B build .
ninja -C build
./compile.sh                  # demande la console (META par défaut)
TARGET=pokitto ./compile.sh
# tests
cmake -G Ninja -B build . -DBUILD_TESTS=ON && ninja -C build
ctest --test-dir build --output-on-failure
```

Chaque jeu arrive dans `roms/<console>/<système>/<Jeu>.zip` à décompresser à
la racine de la carte SD. Commutateurs utiles de `compile.sh` : `RELEASE=1`,
`UPDATE=1`/`FORCE=1`, `SOURCE=1`, `SRC_SYSTEM=gb|sg|gg|sms|pico8`,
`REPLAY=1`/`PLAY=1`.

Sans console, [gm0](https://github.com/r043v/gm0) fait tourner ces firmwares
(`gm0 Jeu.zip`, `EMU_INPUT` scripte les boutons).

## Limites

- Le Game Boy Color est expérimental (`--target pc --cgb`) ; les cibles
  console sont en mode DMG.
- Temporisations GB simplifiées ; pas de câble link. SG-1000 : sans banque
  ≤ 48 Kio, NTSC. Master System : pas de son FM. Les cartouches PICO-8
  doivent tenir dans le tas.
- Le code que les sessions n'ont jamais atteint tourne dans l'interpréteur,
  bien plus lent.
- Les chiffres de performance marqués **estimé** ou **gm0** ne sont pas des
  mesures sur console.

## Layout du dépôt

- `recompiler/` — `m0recomp` : registre des systèmes, émetteurs par CPU
  (`src/system/<système>/`), planification de stockage des ROM.
- `targets/<système>/` — runtime, frontends et harnais hôte de chaque
  système ; `targets/common/platform/` est le frontend partagé par toutes
  les consoles.
- `targets/consoles/` — pilotes bare-metal et gabarits de projet par
  console ; `targets/common/consoles/esp32/` le cœur ESP32 commun.
- `compile.sh`, `tools/` — conversion par lots, flash, profils et recherche
  de parties.
- `tests/`, `docs/` — tests, guide français et notes de développement.

## Crédits et licence

**m0boy est volontairement et massivement vibe codé**, par GLM, Claude et
GPT ; r043v guide les agents, teste sur les consoles et fait les choix.
Aucune ligne de ce que m0boy ajoute à son point de départ n'a été écrite à
la main.

Le projet a pris source depuis
[gbrecomp](https://github.com/arcanite24/gb-recompiled) d'arcanite24, un
recompilateur Game Boy pour ordinateurs de bureau ;
[gm0](https://github.com/r043v/gm0) est l'émulateur compagnon. MIT, voir
[LICENSE](LICENSE). Aucune ROM ni firmware construit n'est fourni :
ne convertissez que les jeux que vous possédez.
