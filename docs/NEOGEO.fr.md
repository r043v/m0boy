# Neo Geo MVS

Le runtime `m0boy_neogeo_runtime` utilise le 68000 commun
(`docs/M68K.fr.md`) et, pour le Z80 son, le traducteur Z80 commun
(`recompiler/src/cpu/z80/translate.cpp`) par la plateforme Neo Geo
(`recompiler/src/system/neogeo/z80_emitter.cpp`). Le matériel avance sur une
horloge de 12 MHz. Une trame compte 264 lignes de 768 cycles et le Z80 avance
à 4 MHz.

Le runtime charge ses régions via `NgRoms`. Le chargeur `ng_cart_load` est
générique : les puces d'un set MVS sont reconnues par leur suffixe MAME
(`p1`, `sp2`… pour P avec entrelacement de mots de 16 bits, `mN`, `sN`, `cN`
par paires entrelacées, `vN`), les tailles de régions suivent la cartouche.
Le chip sécurité est choisi par CRC d'après le nom court MAME du BIOS
(table `NEOGEO_BIOS` de MAME 0.252) dans le zip BIOS, qui fournit aussi
`sm1`, `sfix` et `lo`. Les programmes 68000 sont en ordre
big endian dans cette interface (les dumps à mots inversés doivent être
convertis à la lecture). Les vecteurs BIOS et cartouche, les fenêtres de banque,
la WRAM et la SRAM, la VRAM du LSPC, les palettes, les manettes, les latches
audio, les timers YM2610, le watchdog et le calendrier ont un état par instance.
Les observateurs reçoivent les instructions, les accès avec leur région
physique, les commutations, les interruptions, les resets et les trames.
`NgSnapshot` conserve le matériel et les deux CPU sans les pointeurs hôte.

Un essai local avec le BIOS MVS US v2 et Top Hunter NGM-046 a atteint le code de
la cartouche pendant les 900 premières trames. Le calendrier tourne à partir
d'une date initiale déterministe. Le YM2610 produit un flux PCM stéréo à
8 MHz / 144. Il combine quatre voies FM, le SSG et les décodeurs ADPCM-A/B.
Le Z80 voit les états des timers et les fins d’échantillons. Les lectures des
ROM V sont observables et le frontend SDL met le son en file par trame. Le
mixage et les formes d’onde restent à comparer échantillon par échantillon
avec BizHawk.

Sources matérielles : [NeoGeo Development Wiki](https://wiki.neogeodev.org/index.php/Memory_mapped_registers)
et [pilote Neo Geo de MAME](https://github.com/mamedev/mame/blob/master/src/mame/snk/neogeo.cpp).

## Essai sur l'hôte

```sh
cmake --build build --target neogeo_host
build/bin/neogeo_host roms/neogeo/tophuntr.zip roms/neogeo/neogeo.zip \
  --frames 300 --ppm output/neogeo/boot.ppm
```

Le chargeur vérifie les puces de la version MVS et accepte l'archive fusionnée
qui contient aussi le clone AES. Le BIOS par défaut est `sp1-u2` (US v2).
`--bios-entry NOM` choisit un autre BIOS 128 Kio de l'archive. Le LSPC
sélectionne les sprites à chaque ligne, conserve les deux listes en VRAM et
compose sprites, FIX et palette active. Le frontend affiche la dernière
trame complète. Les accès VRAM et ROM vidéo, les lectures de palette et les
événements du raster passent par le même observateur que les CPU.

Pour jouer avec SDL2 :

```sh
build/bin/m0boy roms/neogeo/tophuntr.zip --run
```

Sur la manette, **Select** ou **L** insère un crédit, **Start** lance la partie.
La croix ou le stick gauche dirige le joueur. Les quatre boutons de façade
correspondent aux boutons arcade A à D. Au clavier, utiliser Maj pour le crédit,
Entrée pour Start, les flèches et X/Z/C/S. F11 bascule le plein écran.
Ajouter `-- --input-trace` pour afficher les transitions d'entrée.

## Recompilation à partir d'une campagne deepeel

Les débuts d'instruction exécutés, naturels et forcés, de la couverture
fusionnée `COV1` alimentent le générateur. Le 68000 est
compilé par régions (`docs/M68K.fr.md`) ; un accès à un périphérique valide
d'abord l'horloge, afin que le LSPC, les IRQ et les autres événements gardent
leur cadence. Le Z80 son passe par le
traducteur Z80 commun (`recompiler/src/cpu/z80/translate.cpp`) : la
couverture donne les débuts d'instruction physiques de M et SM1 (ou des
lignes `z80 ADRESSE OCTETS`), la plateforme Neo Geo encode en page le domaine
M/SM1 et l'offset physique / 2 Kio, et le répartiteur recalcule la location
depuis les banques vivantes (`m_bank[]`) avant chaque région. Les sauts dans
une même fenêtre restent des `goto` ; ceux qui changent de fenêtre ou de
domaine repassent par le répartiteur. Les instructions de port (qui changent
les banques), `EI`, `HALT` et `RETI`/`RETN` restent à l'interpréteur, qui
prend aussi les interruptions et sert d'oracle avec `--interp`. La RAM son et
les entrées absentes utilisent le repli interprété. L'ancien émetteur par
instruction et l'émetteur enchaîné ont été supprimés.

### Mesures

Programme synthétique : cartouche minimale 68000 (BIOS HLE `euro`), boucle du
Z80 son dans M `DI; LD HL,0; INC A; ADD A,C; XOR B; LD (HL),A; ADC A,D; JP
boucle`, 73 487 instructions invitées sur 5 trames avant le premier reset
watchdog. Le coût fixe (68000, vidéo, audio) est retranché en mesurant la même
cartouche dont le Z80 son ne fait que `JP $`. Relevés `perf stat -e
instructions:u`, médiane de 7 mesures, x86-64, GCC :

| Générateur Z80 | Calcul | Attente `JP $` | Net | Par instruction invitée |
| --- | ---: | ---: | ---: | ---: |
| avant : émetteur par instruction + chaîne | 661 086 452 | 646 559 656 | 14 526 796 | 197,7 |
| après : traducteur commun (régions) | 655 777 404 | 646 988 899 | 8 788 505 | **119,6** (−39,5 %) |

Les empreintes d'état avant et après sont identiques (`hash=eb9cbce5da11caff`
à 5 trames). Ces nombres sont des relevés de l'outil sur une machine, pas une
mesure matérielle. Le 28 décembre, l'émetteur Neo Geo marque chaque instruction
comme entrée de reprise et compte R en local dans les régions précises :
`bench_neogeo` passe de 40,08 à 21,19 instructions hôte par instruction invitée
avec le script (42,49 → 21,24 sans LTO ; interpréteur inchangé) ; `neogeo_host`
imprime désormais `state_hash`, identique à `--interp` et comparé par
`neogeo_z80_random` et `cov_loop_neogeo`. Détail dans
`docs/platform/neogeo/RECOMPILATION.fr.md`.

Pour Top Hunter NGM-046 et le BIOS MVS US v2 :

```sh
tools/neogeo/emit.sh roms/neogeo/tophuntr.zip roms/neogeo/neogeo.zip \
  /chemin/deepeel/campagne/coverage.bin "$PWD/output/tophuntr-c"
cmake -S . -B build-neogeo -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DM0BOY_NEOGEO_NATIVE_DIR="$PWD/output/tophuntr-c"
cmake --build build-neogeo --target neogeo_host
```

Le dossier de C généré correspond à la cartouche et au BIOS passés au
générateur. Pour la livraison PC avec ROM intégrée, le projet autonome
lie les régions ROM en lecture seule et lance SDL2 directement.

Avec `m0recomp --system neogeo`, le BIOS vient de `--bios neogeo.zip`, sinon d'un `neogeo.zip` posé à côté de la
cartouche. Il doit être celui de l'exécution qui a relevé la couverture : les banques y sont numérotées P, BIOS,
M1 puis SM1, et sans lui les lignes son sont mal attribuées. Sans BIOS, le projet vise une couverture relevée en HLE.
