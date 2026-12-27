# SNES : recompilation fidèle et vrai portage (`--snes-port`)

La recompilation SNES par défaut reste la **machine fidèle** : régions
65C816 gardées par les octets et le contexte K/DBR/D/M-X-E, budget de cycles
par tranche, PPU/DMA/APU synchronisés à la ligne et interpréteur `snes_cpu.c`
comme repli et oracle `--interp`.  Elle reste le défaut et la référence.

## Mode portage natif

L'option explicite `--snes-port` (ou `--port`) écrit `SNES_PORT=1` dans
`src/snes_config.h` et produit un projet en **vrai portage** :

- **Appels C directs** : un `JSR`/`JSL` absolu vers une cible traduite dans
  une autre région sauvegarde les registres locaux, appelle directement
  `r_N()` et reprend au point de retour traduit si le contexte 65C816 et `pc`
  correspondent ; sinon la main revient à l'aiguilleur.  `RTS`/`RTL` sortent
  de la région par un retour C (`direct return`).
- **Registres matériels constants résolus** : les accès constants à la
  fenêtre d'E/S `$2000-$5FFF` deviennent `snes_gen_port_rd` /
  `snes_gen_port_wr` (accès directs au PPU/APU/DMA natif) ; la WRAM et les
  fenêtres ROM gardent leurs accès directs en ligne.
- **Attentes relevées** : les `BRA`/`JMP` sur eux-mêmes (attente d'NMI/IRQ)
  sont reconnues et listées dans `snes_waits.txt` et `port_waits.txt` ; le
  runtime conserve son saut de boucle d'inactivité (`snes_spin`) et son
  budget de tranche pour que le PPU/DMA/APU voient exactement les mêmes
  évènements de ligne.
- **Oracle** : le même binaire exécute tout par l'interpréteur avec
  `--interp`.

## Vérification

`ctest -R snes_port_end_to_end` construit la fixture synthétique LoROM
`tests/test_snes_e2e.py` (aucune ROM) : initialisation PPU, fond rouge,
calculs dans la queue du programme et boucle d'attente sur elle-même.  Le
projet portage, le projet fidèle et `--interp` donnent la même image PPM et le
même état hors compteurs ; le test vérifie `snes_waits.txt`, les accès
constants résolus et le marqueur de retour direct.

## Mesure d'instructions hôte

La fixture de mesure est `build_timing_rom()` (`tests/test_snes_e2e.py`) :
boucle de calcul/comptage sous HDMA, 10 trames contre 60 trames,
`perf stat -e instructions:u` (Clang 23.1.1, hôte x86_64).  `--no-render`
coupe le tracé des lignes mais le planificateur PPU/APU/DMA reste actif :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 10 642 542 |
| Portage `--snes-port` | 10 642 548 (≈ 0 %) |

Le runtime SNES (planificateur de lignes, HDMA et APU) domine cette fixture
et le portage conserve volontairement le budget de cycles pour la fidélité
des évènements de ligne ; le gain mesuré ici est donc nul à l'arrondi.  Ce
sont des observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Le budget de cycles et les compteurs restent ceux du modèle fidèle pour que
  PPU, HDMA et SPC700 voient les mêmes évènements ; `run_hash` et images sont
  identiques sur les fixtures.
- Les accès indirects, les sauts calculés, le code en RAM et les
  coprocesseurs gardent leur passage par l'interpréteur.
- La sauvegarde d'état n'est pas garantie identique au bit près hors des
  fixtures.
