# Choisir GCC ou Clang pour les firmwares

GCC reste le choix par défaut des firmwares. Clang peut remplacer le compilateur C/C++
pour la Gamebuino META et la Pokitto, sans changer le fonctionnement de
`m0recomp`, de la couverture ou du runtime.

## Build CMake natif

Sur un nouveau répertoire de build, CMake choisit Clang si `clang` et
`clang++` sont disponibles, sinon GCC et G++. Les projets hôte générés,
qui ne compilent que du C, demandent seulement `clang`, sinon `gcc`.

```bash
cmake -G Ninja -S . -B output/build-clang
cmake -G Ninja -S . -B output/build-gcc -DM0BOY_PREFER_CLANG=OFF
```

`CC`, `CXX`, `CMAKE_C_COMPILER`, `CMAKE_CXX_COMPILER` et les toolchains
explicites sont prioritaires. Un build déjà configuré garde son compilateur ;
utiliser un nouveau répertoire pour changer. L'option
`M0BOY_PREFER_CLANG=OFF` privilégie GCC ; si aucune toolchain native complète
n'est trouvée, CMake conserve sa détection de plateforme habituelle.
Ce choix natif est indépendant du compilateur des firmwares ARM.

## Projet individuel

```bash
./build/bin/m0recomp jeu.gb --target meta --coverage jeu.cov \
    --meta-compiler clang -o output/jeu
pio run -d output/jeu

./build/bin/m0recomp jeu.gb --target pokitto --coverage jeu.cov \
    --meta-compiler clang -o output/jeu_pokitto
make -C output/jeu_pokitto
```

La sélection est enregistrée dans le projet généré. `--meta-thumb` est une
option indépendante : elle n'est pas nécessaire pour compiler avec Clang.

Pour changer le compilateur d'un projet existant :

```bash
FIRMWARE_COMPILER=clang pio run -d output/jeu
make -C output/jeu_pokitto COMPILER=clang
```

La Pokitto sépare ses objets : `build/` pour GCC, `build-clang/` pour Clang.
PlatformIO reconstruit les objets dont la commande de compilation change.
Les deux variantes Pokitto produisent `firmware.bin` dans leur répertoire.

## Compilation par lots

```bash
FIRMWARE_COMPILER=clang ./compile.sh dossier_roms dossier_sortie
FIRMWARE_COMPILER=clang TARGET=pokitto ./compile.sh dossier_roms dossier_sortie
node tools/meta-compiler/compile.mjs dossier_roms dossier_sortie --compiler clang
```

Le compilateur est enregistré dans `.gbrmeta.json`. Un changement entre GCC
et Clang déclenche une reconstruction, même si la ROM et la version sont
identiques. Un ancien état sans ce champ est considéré comme produit par GCC.
La version Node conserve son périmètre META existant.

## SG-1000

Les projets SG-1000 suivent le même choix : `compile.sh` transmet
`FIRMWARE_COMPILER` à `m0recomp --meta-compiler`. META passe par PlatformIO
comme le Game Boy ; Pokitto par CMake, où `-DSG_COMPILER=clang` place
`toolchain/arm_clang.py --launcher` devant le compilateur C/C++ (objets dans
`build-clang/`).

## Prérequis et composants conservés

Clang nécessite `clang` et `clang++` dans PATH. Les variables `CLANG` et
`CLANGXX` permettent de choisir des exécutables précis. La toolchain GNU ARM
reste nécessaire : elle fournit les en-têtes embarqués, newlib-nano,
libstdc++, libgcc, l'assembleur, le linker, `objcopy` et `size`.

`arm_clang.py` cible explicitement `arm-none-eabi`, avec le sysroot de la
toolchain GNU sélectionnée. Pour C++, les chemins d'en-têtes sont ceux du
compilateur ARM, jamais ceux de la machine hôte. Les sources `.S`, le script
de liens prétraité et l'édition de liens conservent leur chemin GNU. Cela
préserve les syntaxes et les fonctions en SRAM du runtime existant.

Pour META, une copie locale des en-têtes SAMD21 est créée dans le répertoire
PlatformIO de build : seuls les qualificateurs des champs de bits anonymes
réservés sont retirés, car Clang C++ les refuse. Les champs nommés gardent
leurs qualificateurs et le SDK installé reste intact. Les enums Clang sont
configurées pour respecter l'ABI de la toolchain GNU ARM.

Les options GCC `--param` et `--specs` ne sont pas transmises à la compilation
Clang ; les specs restent utilisées par le linker GNU. Le LTO LLVM n'est
pas pris en charge dans cette configuration : `-flto` avec Clang provoque
une erreur explicite. Une installation Clang absente produit également une
erreur, sans retour silencieux à GCC.

## LTO et PGO du build hôte

Le build CMake natif active l'optimisation au lien (LTO) sur tous les
binaires hôtes quand la chaîne d'outils la supporte : `m0recomp`, les
lecteurs, les runtimes, et l'arbre deepeel construit dans l'arbre par
`recompiler/` (les archives deepeel renommées par objcopy — `*_raw` —
restent des objets ordinaires). Les firmwares générés par `compile.sh`
(arm-none-eabi, PlatformIO) ne sont pas concernés ; le LTO LLVM n'y est
pas pris en charge (voir plus haut).

Une construction profil-guidée (PGO) de tout l'arbre hôte s'obtient par
le script `cmake/pgo.cmake` : build instrumenté GCC, entraînement sur la
suite CTest du dépôt (les tests end-to-end pilotent m0recomp et tous les
runtimes ; les cibles qui construisent des firmwares sont exclues par
défaut, `-DEXCLUDE=` pour changer), puis build optimisé
`-fprofile-use -fprofile-partial-training`. GCC est requis
(`M0BOY_PREFER_CLANG=OFF` ou `CC=gcc CXX=g++`) :

```bash
cmake -P cmake/pgo.cmake                 # -> build-pgo/obj/bin
cmake -DEXCLUDE='target$|end_to_end' -P cmake/pgo.cmake   # entraînement réduit
```

Pour entraîner sur un jeu précis plutôt que sur la suite de tests, avec
clang ou GCC, l'option `M0BOY_PGO` (`cmake/optimise.cmake`) s'applique à
tout l'arbre, dans un même répertoire de build :

```bash
cmake -B build -DM0BOY_PGO=generate . && cmake --build build
build/bin/neogeo_host jeu.zip --frames 3000      # entraînement
cmake -B build -DM0BOY_PGO=use . && cmake --build build --clean-first
```

Observé sur Metal Slug natif (clang, 3000 trames, une machine) : environ
20 % de cycles en moins, états identiques au bit près.

De la ROM au binaire PC optimisé par profil, tout tient en une commande :

```bash
deepeel jeu.gb           # couverture, sources, build instrumenté, entraînement, rebuild
deepeel jeu.gb --time 180    # la même chose avec une couverture limitée à 3 minutes
m0boy jeu.gb pc --pgo    # depuis m0boy, sur une couverture déjà faite
```

Pour la Game Boy et la NES, l'entraînement repart des snapshots de deepeel
(jusqu'à 600, deux secondes chacun, manette aléatoire, sans attendre entre les
images) : il passe partout où l'exploration est allée, TAS ou pas. Les autres
plateformes jouent leurs 3600 premières trames. La liste des snapshots est
passée au binaire par `M0_TRAIN_STATES` (`M0_TRAIN_FRAMES` : trames par état).

L'entraînement se fait sur le binaire généré, après la couverture : pendant
l'exploration, deepeel exécute ses propres interpréteurs, pas le C produit, il
n'y a donc rien à profiler. `--pgo` ne vaut que pour la cible `pc` : un profil
enregistré ici ne convient pas au compilateur d'un firmware.

Les projets générés par `m0recomp` reçoivent le même fichier
(`m0boy_optimise.cmake`, dans `host/` et dans les fenêtres SDL2) : LTO actif
par défaut (`-DM0BOY_LTO=OFF` pour le couper) et PGO sur demande. Ils
reçoivent aussi `m0boy_pgo.cmake`, qui fait le tout en une commande (gcc ou
clang) : la ROM étant compilée dans l'hôte, l'entraînement n'a besoin que d'un
nombre de trames.

```bash
cmake -DTRAIN="jeu_host;--frames;1800" -P sortie/host/m0boy_pgo.cmake   # -> sortie/host/build-pgo
```

Le même enchaînement à la main :

```bash
cmake -S sortie/host -B b -DM0BOY_PGO=generate && cmake --build b
b/jeu_host --frames 1800                          # entraînement
cmake -S sortie/host -B b -DM0BOY_PGO=use && cmake --build b --clean-first
```

Observé avec GCC sur des projets générés (instructions / cycles par rapport à
une release sans LTO, sorties identiques, une machine) : le LTO seul gagne de
0 à 6 % de cycles ; avec PGO, NES −4 / −3 %, Game Gear −7 / −12 %, SNES
−5 / −11 %, Vectrex −5 / −14 %, Mega Drive −9 / −11 %. Les gros projets
(PC Engine : environ 6 Go de mémoire à la compilation) demandent de limiter
`-j`.

Le même fichier fixe le niveau de processeur, `M0BOY_ARCH` : `auto` (défaut)
compile en `x86-64-v3` (AVX2, BMI2) quand la machine qui construit l'exécute,
avec `-ffp-contract=off` pour que les flottants restent identiques. Pour un
binaire destiné à un PC plus ancien : `-DM0BOY_ARCH=off`. Observé avec GCC
(instructions, sorties identiques, une machine) : SNES −6,5 %, NES −5,5 %,
Game Gear −3 %, Vectrex −2 %, Mega Drive −0,3 %.

Le runtime GP32 garde son propre parcours LTO/PGO
(`targets/gp32/runtime/CMakeLists.txt`, `pgo.sh`), de même que le harnais
Saturn autonome (`targets/saturn/CMakeLists.txt`, `SATURN_LTO`,
`SATURN_PBO`).

## Remontée de couverture par les binaires générés

Un binaire généré sait dire ce qui lui manque : les instructions qu'il a dû
interpréter faute de code natif. La construction suivante les compile.

```bash
M0_COVERAGE=1 ./jeu              # écrit jeu.partial.cov à côté de l'exécutable
M0_COVERAGE=/chemin/x.partial.cov ./jeu
m0boy jeu.nes                    # reprend les *.partial.cov et reconstruit
```

`m0boy` cherche les `*.partial.cov` à côté de la ROM, dans le dossier deepeel,
dans la release et le projet précédents, et les cumule dans
`<sortie>/<nom>.partial.cov`. deepeel relancé sur la ROM les relit aussi.

Désactivée (par défaut), la remontée coûte un test sur le chemin de
l'interpréteur et rien dans le code compilé. Elle existe pour GB/GBC, NES,
PC Engine, SNES, SG-1000, Master System, Game Gear, MSX et Mega Drive, sur les
systèmes hébergés (PC) ; pas encore sur les consoles embarquées, ni pour
Vectrex, Neo Geo, NGP, WonderSwan, Saturn, GP32 (qui garde son propre fichier
`-found.code`).

Chaque plateforme écrit dans le format de couverture de son recompilateur ;
une ligne `# rom OFFSET` accompagne chaque entrée et donne la position de
l'instruction dans la ROM. Le code commun est
`targets/common/runtime/m0_partial_cov.h`.

## Estimation et comparaison

```bash
python3 targets/meta/tools/m0bench/m0_estimate.py output/jeu --compiler gcc
python3 targets/meta/tools/m0bench/m0_estimate.py output/jeu --compiler clang
```

Le choix de l'estimateur est indépendant de celui du projet. Les résultats
sont des estimations Cortex-M0+, pas des mesures sur console. Pour vérifier
le comportement avant de comparer les performances, ajouter
`--cflag=-DBENCH_PIXEL_HASH --cflag=-DBENCH_STATE_HASH`. Ces instruments ont
un coût et doivent être retirés des mesures de vitesse.

Pour inclure le pipeline de rendu META TBLEND dans les deux runs, ajouter
`--cflag=-DBENCH_META_DISPLAY=6`. Dans ce mode, le hash pixels couvre les
bandes réellement envoyées au LCD simulé, avec leurs coordonnées ; le hash
d'état reste indépendant du choix du pipeline. La latence physique SD/SPI
et les interruptions audio du firmware complet ne sont pas modélisées.

Le test natif de l'IR est exécuté avec les deux compilateurs lorsqu'ils sont
disponibles. Le test Pokitto construit les deux firmwares, vérifie les
vecteurs, le checksum, le marqueur de version et la limite Flash. Les tests
hôte restent disponibles sans Clang ni toolchain ARM.

## Validation effectuée

Le 11 octobre 2026 : suite CTest complète validée, y compris les
comparaisons natives des blocs Thumb avec GCC et Clang aux trois niveaux
d'optimisation. Les tests concernés par les derniers ajustements d'ABI ont
été relancés avec succès. Les firmwares synthétiques Pokitto ont été liés
avec les deux compilateurs et leurs formats de démarrage vérifiés. Le
firmware META Clang a aussi été construit via PlatformIO : 161 936 octets
de Flash et 27 344 octets de RAM, dans les limites de la carte.

Une comparaison Cortex-M0+ sur huit trames du programme synthétique donne
les mêmes hashes pixels (`ade26958`) et état (`e5523b5b`) avec GCC 14.2.1
et Clang 23.1.1. Ces résultats ne constituent pas une validation sur
console physique ou sur un corpus de jeux.

La bascule Clang → GCC dans le même projet META a aussi été vérifiée :
PlatformIO recompile bien le C/C++ avec GCC, puis produit un firmware de
152 536 octets de Flash et 27 356 octets de RAM. La provenance des objets
a été contrôlée dans leur section `.comment`, pour les deux compilateurs.

La comparaison sans instrumentation, sur 60 trames du même programme
synthétique, donne 388 277 cycles estimés/trame avec GCC 14.2.1 et
393 079 avec Clang 23.1.1 : Clang utilise environ 1,2 % de cycles en plus
sur ce cas. Le code du benchmark passe de 127 376 à 130 076 octets.
Ce seul programme ne permet pas de conclure pour les jeux commerciaux.

Le 13 octobre 2026, avec la seule toolchain GNU ARM de PlatformIO (GCC 7.2,
binutils 2.29) : Clang émettait du DWARF 5 (`.file 0`, MD5) que cet
assembleur refuse, et aucun firmware Pokitto Clang ne se construisait.
`arm_clang.py` impose maintenant `-gdwarf-4` dès qu'une option `-g` est
présente. Sur Super Mario Land, Kirby's Dream Land et Tetris (600 trames,
entrées d'une partie automatique), l'estimateur donne pour Clang 23.1.1
face à GCC 7.2 : META +1,4 %, +0,2 %, +2,1 % de cycles par trame ;
Pokitto −0,9 %, −0,8 %, +1,2 %. Dans gm0 (firmware META complet, 1800
trames, attentes flash comprises), Clang consomme 2,5 % (Mario) et 3,6 %
(Tetris) de cycles utiles en plus. Les firmwares Clang sont 2 à 5 % plus
gros. Ce sont des estimations et des mesures d'émulateur.

Le 12 octobre 2026, les builds CMake/Ninja natifs ont été validés avec
Clang et GCC. Les 16 tests CTest passent avec le build Clang, y compris
les projets hôte générés ; les neuf cas de sélection couvrent la
préférence automatique, le repli GCC et les choix explicites. La
reconfiguration d'un build GCC conserve bien son compilateur en cache.
