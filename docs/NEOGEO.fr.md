# Neo Geo MVS

Le runtime `m0boy_neogeo_runtime` réutilise le 68000 de Mega Drive via son
bus externe et le Z80 de SG-1000 via ses callbacks de bus et de ports.
Le matériel avance sur une horloge de 12 MHz. Une trame compte 264 lignes de
768 cycles et le Z80 avance à 4 MHz.

Le runtime charge ses régions via `NgRoms`. Les programmes 68000 sont en ordre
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
