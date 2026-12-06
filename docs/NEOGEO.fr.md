# Neo Geo MVS

Le runtime `m0boy_neogeo_runtime` réutilise le 68000 de Mega Drive via son
bus externe et le Z80 de SG-1000 via ses callbacks de bus et de ports.
Le matériel avance sur une horloge de 12 MHz. Une trame compte 264 lignes de
768 cycles et le Z80 avance à 4 MHz.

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
fusionnée `COV1` alimentent le générateur. Le 68000 réutilise le décodeur et
l'émetteur C de Mega Drive. Chaque entrée exécute une instruction afin que le
LSPC, les IRQ et les autres événements gardent leur cadence. Le générateur Z80
spécialise les opérations du cœur partagé à partir des instructions
décodées et de leurs opérandes constants. Le dispatch vérifie le mappage
ROM actif. La RAM exécutable et les entrées absentes utilisent le repli
interprété.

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
