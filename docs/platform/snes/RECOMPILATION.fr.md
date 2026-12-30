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
  `r_N()` (avec le bon K pour un `JSL`) et reprend au point de retour traduit
  si le contexte 65C816 et `pc` correspondent ; sinon la main revient à
  l'aiguilleur.  `RTS`/`RTL` sortent de la région par un retour C (`direct
  return`).
- **Sauts et branches directs** : un `BRA`/branche prise, `JMP`, `BRL` ou
  `JML` vers une entrée traduite d'une autre région sauvegarde l'état et
  retourne directement le budget de la région cible (tail call C), sans
  repasser par l'aiguilleur.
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

## Capture du son (instruments du portage sonore)

Le chantier « portage natif du son » (plan dans deepeel,
`docs/platform/snes/PLAN-PORTAGE-SON.fr.md`) juge le portage à l'oreille avec
`deepeel desync audible`.  Les deux hôtes SNES produisent la matière :

- **Sink `dsp_write`** (`snes.h`) : chaque écriture d'un registre du S-DSP
  depuis le S-SMP (`$F2`/`$F3`, un seul point d'entrée, `snes_dsp_write`)
  l'annonce ; les fenêtres de rejeu spéculatif des tranches restent muettes
  (`snes_quiet`), donc aucun doublon.
- **Harnais `snes_host`** et **fenêtre de portage `snes_pc`** : avec
  `DEEPEEL_REF_PIPE` posé, une trame DRP1 de deux blocs, « audio » (les
  échantillons stéréo de la trame, l'anneau du DSP tel quel, 32 kHz) et
  « events » (les écritures DSP de la trame en rangées de 16 octets de desync,
  genre 4, registre dans la moitié haute de l'argument, horloge et pc nuls).
  `deepeel desync ingest --aligned` en fait un `.dsy` que `desync audible`
  compare (`--layout s16,s16`, `--write-kind 4`, ports $00-$7F).  Une rangée
  perdue (bloc plein) est comptée et signalée en fin de course, jamais
  silencieuse.
- La fenêtre générée n'est pas construite avec `SNES_TRACE` : sa capture porte le bloc « audio » seul (les
  écritures du DSP demandent le harnais, ou une fenêtre construite avec `-DSNES_TRACE`).
- Le générateur copie `m0_desync.h` dans `src/` : le projet généré (fenêtre)
  comme le harnais produit la même trace.

Vérifié : `test_snes_audio.py` (répare au passage sa boucle `for` cassée :
`(("precise", …),)`) et `test_snes_port.py` verts ; sur Actraiser (600 trames,
hors dépôt) la trace porte 52 605 écritures sur 78 registres DSP et 114
fenêtres audibles, la capture contre elle-même restant « same within
tolerance ».

## Vérification

`ctest -R snes_port_end_to_end` construit la fixture synthétique LoROM
`tests/test_snes_e2e.py` (aucune ROM) : initialisation PPU, fond rouge,
calculs dans la queue du programme et boucle d'attente sur elle-même.  Le
projet portage, le projet fidèle et `--interp` donnent la même image PPM et le
même état hors compteurs ; le test vérifie `snes_waits.txt`, les accès
constants résolus et le marqueur de retour direct.

## Mesure d'instructions hôte

Mesures `perf stat -e instructions:u` sur des fixtures synthétiques LoROM
(aucune ROM ni BIOS), différence entre 10 et 60 trames divisée par 50
(60 et 110 trames pour `audio`), avec `--no-render` : le tracé des lignes est
coupé mais le planificateur PPU/APU/DMA et les accès mémoire restent actifs.
Hôte x86_64, projets générés compilés par GCC 16.2.1 (`-O3`, LTO), `nice` et
`TMPDIR` dans `tmp/`.  Ce sont des observations de l'outil, pas des mesures
matérielles.

Fixtures : `wait` boucle `BRA` sur elle-même, SPC dans l'attente IPL, aucune
E/S ; `compute` boucle 16 bits de 25 instructions (arithmétique, page directe,
WRAM longue, 12 657 instructions invitées par trame) ; `bus` table ROM
indexée, pile, accès page directe/absolus/longs en WRAM ; `timing` la boucle
de `build_timing_rom()` sous HDMA avec lectures de `$4212` et `$2140` ;
`audio` charge un programme SPC par IPL qui arme huit voix BRR avec écho puis
boucle.  `calls` et `callsfar` (tableau du portage) ajoutent des appels
`JSR`/`RTS` et un `JSL`/`RTL` dans la banque miroir `$80`.

### Machine fidèle (recompilation par défaut)

| Fixture | Avant (instructions hôte / trame) | Après | Gain |
|---|---:|---:|---:|
| `wait` | 8 908 781 | 1 324 867 | **−85,1 %** |
| `compute` | 9 158 496 | 2 692 362 | **−70,6 %** |
| `bus` | 9 654 809 | 3 670 109 | **−62,0 %** |
| `timing` | 10 637 381 | 4 974 599 | **−53,2 %** |
| `audio` | 9 614 551 | 4 264 957 | **−55,6 %** |

Les empreintes `run_hash`, `image_hash` et `audio_hash` de chaque fixture
sont identiques avant et après, et égales entre le natif et `--interp` à
chaque étape (par exemple `compute` : `run_hash=18246f20`,
`image_hash=e5c51dc5`, `audio_hash=cd42db85` ; `audio` :
`run_hash=70d03a1c`, `image_hash=e5c51dc5`, `audio_hash=5cba9361`).

Ce qui a payé, dans l'ordre du profil :

1. **Bornes d'évènements par région** : l'émetteur calcule la marge de
   l'instruction la plus chère de chaque région (cycles, pénalité de page,
   octets de fetch et accès de données selon leur plage d'adresses réelle :
   WRAM/ROM/E/S, avec 2 cycles maîtres de marge) et le répartiteur ne
   réserve plus que cela avant la prochaine échéance (rafraîchissement DRAM,
   HDMA, fin de ligne).  Au bord, une instruction qui tient encore dans la
   place restante s'exécute seule dans sa région (budget d'un cycle en mode
   précis) ; une boucle d'attente sur elle-même utilise une marge d'un tour
   et un petit assistant dédié pour le tour qui franchit l'échéance.
2. **SPC700** : le snapshot DSP et `setjmp` sont sautés quand la dette de
   clock dépasse la position de bus maximale de l'instruction ; les ticks de
   timers tiennent en une comparaison par cycle ; la boucle d'attente IPL
   `CMP $F4,#imm` / `BNE|BEQ` est avancée par lots entiers (timers et DSP
   avancés en bloc), même dans un petit crédit, en laissant le point de
   cession normal ; le DSP inactif depuis la remise à zéro est rattrapé en
   échantillons entiers aux écritures ou en fin de trame ; le flux de trace
   APU est testé en ligne.
3. **Bus et régions** : le résidu `slow_` reste local à la région (synchro
   seulement aux E/S, aux appels C et à la sortie), les accès WRAM et la
   lecture ROM simple sont en ligne, `may_io` prouve l'absence d'E/S par
   plage d'adresses pour ne publier position et `SNES_NOW()` que sur les
   instructions concernées ; le bus virtuel élague les appels joystick/HDMA
   et la longueur de ligne NTSC.
4. **APU aux accès et aux échéances** : en mode fidèle l'APU n'est plus
   rattrapé à chaque ligne ou phase ; seuls les accès aux ports `$2140-$217F`
   et la fin de trame (ou l'arrêt sur ligne demandé) synchronisent le
   S-SMP.
5. **S-DSP actif** : interpolation à quatre prises en scalaires, décodage
   BRR sans `switch` dans la boucle, chemin rapide du gain direct.

### Portage natif `--snes-port`

Comparaison sur les mêmes fixtures (ligne « portage avant » : même runtime
partagé déjà optimisé, avec les seuls appels `JSR` directs et ports constants
du portage d'origine ; « portage après » ajoute `JSL` direct et les tail calls
de branches/`JMP`/`BRL`/`JML` entre régions) :

| Fixture | Fidèle | Portage avant | Portage après | Écart après / fidèle |
|---|---:|---:|---:|---:|
| `timing` | 4 974 599 | 4 974 601 | 4 760 737 | **−4,3 %** |
| `calls` (`JSR`/`RTS`) | 3 335 787 | 3 160 190 | 3 160 189 | **−5,3 %** |
| `callsfar` (`JSR` + `JSL`) | 3 607 452 | 3 533 803 | 3 129 271 | **−13,3 %** |
| `compute` (sans appel) | 2 692 362 | 2 692 363 | 2 692 363 | ≈ 0 % |

Le portage garde exactement les mêmes `run_hash`, `image_hash` et
`audio_hash` que le fidèle et `--interp` sur ces fixtures.  Le gain vient des
appels C directs, des retours C, des tail calls entre régions et des accès
constants aux ports ; une boucle sans appel ni E/S reste au coût du runtime
commun.

## Différences légitimes

- Le budget de cycles et les compteurs restent ceux du modèle fidèle pour que
  PPU, HDMA et SPC700 voient les mêmes évènements ; `run_hash` et images sont
  identiques sur les fixtures.
- Les accès indirects, les sauts calculés, le code en RAM et les
  coprocesseurs gardent leur passage par l'interpréteur.
- La sauvegarde d'état n'est pas garantie identique au bit près hors des
  fixtures.
