# NES : recompilation fidèle et vrai portage (`--nes-port`)

La recompilation NES par défaut reste la **machine fidèle** (régions 6502
gardées par les octets du code, budget de cycles par tranche, contrôle du
budget après chaque instruction en mode précis, interpréteur `6502.c` comme
repli et oracle `--interp`).  L'option explicite `--nes-port` produit un
projet en mode **vrai portage** (macro `NES_PORT=1` dans `src/nes_config.h`).

## Mode portage natif

Les deux modes passent par le traducteur commun 6502/HuC6280
(`recompiler/src/cpu/m6502/`) : le portage n'est qu'un réglage de la
plateforme NES (`recompiler/src/system/nes/emitter.cpp`), avec une coupure de
région à chaque cible de `JSR` (`Platform::region_starts`) et un code sans
contrôle de budget (`Options::timed = false`).

- **Appels et retours C directs** : chaque cible statique d'un `JSR` commence
  une fonction C distincte ; `JSR` pousse l'adresse de retour invitée puis
  appelle directement la fonction traduite
  (`/* direct call to translated function */`).  `RTS` rend la main par un
  `return` C ; le site de retour est rejoint par un `goto` si l'adresse
  dépilée correspond, sinon le dispatcheur reprend la main.
- **Registres matériels constants résolus à la compilation** : les accès à
  adresse constante `$2000-$3FFF` deviennent `nes_gen_port_ppu_rd` /
  `nes_gen_port_ppu_wr` (appels directs au PPU natif), ceux à `$4000-$4017`
  `nes_gen_port_io_rd` / `nes_gen_port_io_wr` (APU, manettes, DMA OAM
  immédiat par `nes_gen_port_oam_dma`), et les écritures de banque UxROM
  `nes_gen_port_bank_write`.  La RAM zéro page et les fenêtres PRG gardent
  leurs accès directs en ligne.
- **Attentes remplacées par un saut à l'évènement** : deux formes reconnues
  dans le code traduit : le `JMP` sur lui-même (attente de NMI) et les boucles
  de scrutation sans écriture lisant `$2002` (VBlank / sprite 0), par exemple
  `LDA $2002 ; BPL boucle`.  Elles sortent de la région par `portwait:` et
  `nes_gen_port_wait_request()` ; le pilote de trame rend l'image visible,
  lève VBlank à la ligne 241, exécute le gestionnaire NMI s'il est activé
  puis reprend le jeu à la cible de l'attente.  Le relevé `nes_waits.txt`
  (et `port_waits.txt`) liste ces attentes.
- **Synchronisation aux seuls points observables** : plus de décompte de
  budget (`budget -=`) ni de contrôle `budget <= 0` dans le code traduit ;
  la trame avance au point d'attente (et aux accès matériels observables :
  registres PPU/APU, DMA, manettes).  Le gestionnaire NMI s'exécute à
  l'évènement VBlank ; ses écritures PPU s'appliquent à la trame suivante.
- **Repli et oracle** : le même binaire relance le modèle fidèle avec
  `--interp` (`nes_native = 0`), qui reste la référence.  Le code non traduit
  ou en RAM passe par l'interpréteur, une instruction à la fois.

## Limites et différences légitimes

- Le temps n'est plus compté par instruction : `cpu.cycles` en fin de trame,
  le `state_hash` et le `run_hash` (qui inclut les compteurs) peuvent différer
  d'une unité de cycle ou par le `pc` à la frontière de trame.  Images et son
  sont identiques sur les fixtures.
- Les effets par ligne pilotés par le compteur de cycles ou par une attente
  de sprite 0 (lecture de `$2002` en cours d'image) restent hors du modèle
  de portage à la trame ; une boucle qui n'attend jamais d'évènement (jeu qui
  calcule indéfiniment sans VBlank) bloque le pilote de portage, comme un
  programme sans point de synchronisation.
- Le code tramé par NMI est pris en charge (gestionnaire exécuté à VBlank) ;
  les interruptions IRQ matérielles ne sont pas modélisées par le pilote de
  portage (l'APU garde sa trame masquée dans le modèle NES actuel).
- L'état des registres à la fin d'une trame dépend du point d'arrêt ; la
  sauvegarde d'état et les cycles ne sont pas garantis identiques au bit près.

## Vérification

`ctest -R nes_port_end_to_end` construit la fixture synthétique
`tests/nes_port_fixture.py` (aucune ROM) : initialisation PPU/APU sous une
ligne, calcul en registres, attente de VBlank par scrutation de `$2002`,
sous-programme de dessin (défilement, carte, palette, DMA OAM).  Le projet
portage, le projet fidèle et le portage lancé avec `--interp` donnent les
mêmes image PPM, WAV et contrôles de panneau (`out_mismatch=0`,
`hit_mismatch=0`) sur 10 trames.  Le test vérifie en outre le relevé des
attentes (y compris le `JMP` sur lui-même de la variante NMI), l'appel
direct, la résolution des accès PPU/APU constants et l'absence de
`budget -=`/`budget <= 0` dans le C généré.

## Mesure d'instructions hôte

Fixture `fixture(compute_iters=250, wait='self')` : le programme principal
attend le NMI par un `JMP` sur lui-même (coût constant dans les deux modèles),
le gestionnaire NMI dessine (défilement, carte, palette, DMA OAM) puis calcule
250 tours d'une boucle arithmétique de 10 instructions (~2 500 instructions
invitées par trame).  La mesure passe `--no-render` (le tracé de lignes de
l'hôte est coupé, les écritures de dessin du jeu restent exécutées) pour
isoler le code traduit.  `perf stat -e instructions:u`, différence entre 60
et 10 trames divisée par 50, sur cette machine (GCC 16.2.1, hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 28 050 |
| Portage `--nes-port` | 6 945 (**−75,2 %**) |

Images et son des deux constructions sont identiques (WAV comparé octet par
octet).  Ce sont des observations de l'outil, pas une mesure matérielle.

**Pourquoi l'écart avec l'ancien −34,1 %** : les deux mesures ne portent pas sur
le même générateur. L'ancien relevé (61 886 instructions par trame pour le
fidèle, 40 787 pour le portage, soit −34,1 %) avait été fait sur la branche
`ds-port` au commit `a67f2104` : la NES avait alors son propre émetteur 6502,
qui devenait une région par page/entrée et réémettait chaque opcode. Le commit
`b9e35745` a porté la NES sur le traducteur de régions 6502/HuC6280 commun
(`recompiler/src/cpu/m6502/translator.cpp`) ; la branche `ds-verif` contient ce
travail et le portage actuel (`7c56fd97`), et le relevé ci-dessus est refait
avec ce code. Entre les deux, le modèle fidèle lui-même passe de 61 886 à
28 050 instructions par trame et le portage de 40 787 à 6 945 : le portage
profite davantage du traducteur commun, d'où −75,2 % au lieu de −34,1 %. Les
deux mesures restent des observations d'outil sur la même fixture et la même
méthode, pas des mesures matérielles ; l'ancien chiffre ne doit plus être cité
comme celui du code actuel.

## Conformité du runtime (2026-12-27)

Écarts corrigés d'après la description matérielle du wiki NESdev, chacun contrôlé par
`targets/nes/tests/nes_fidelity_test.c` (ctest `nes_fidelity`) :

- priorité entre sprites : au même pixel, l'indice OAM le plus bas gagne, même placé derrière le fond
  (rendus panneau, référence et Vulkan) ;
- débordement de sprites (bit 5 de `$2002`, balayage diagonal compris), OAMADDR remis à 0 pendant le
  rendu, lecture immédiate de la palette par `$2007`, bits hauts `$40` de `$4016/$4017` ;
- `BRK` empile PC+2, opcodes non officiels exécutés (les instables n'ont que longueur et cycles, `JAM`
  reste sur place) ;
- APU : enveloppes (redémarrage, diviseur), compteur linéaire et séquence du triangle, période et mode
  court du bruit, `$400F` sans effet sur la période, balayage et mise en sourdine, mixeur linéaire sans
  écrêtage.

Ajouts 6502-1c (NES), contrôlés par `nes_fidelity_test`, `nes_fidelity_boundaries`, `nes_diff_nrom` et
`nes_diff_uxrom` : report d'un poll du drapeau I après `CLI`/`SEI`/`PLP` (et immédiat pour `RTI`),
détournement de `BRK`/`IRQ` par une NMI, lectures factices des modes indexés (`$2002`, `$2007`, `$4015`),
double écriture des instructions lecture-modification-écriture sur le bus (registre et mapper, `$4014`
n'en déclenchant qu'un seul), registres DMC `$4010-$4013` et vol de 2 cycles par get DMC pendant un DMA
OAM, remise à zéro d'OAMADDR, et table de recherche `nes_gen_lookup` alignée sur son émission (les appels
natifs étaient auparavant toujours manqués).

Restent absents : sortie audio DMC et planification DMC hors DMA OAM (parité get/put non modélisée),
`$4017` et IRQ de trame, synchronisation au dot (NMI immédiat, délai d'IRQ sur les branches), PAL, gris et
emphasis à l'image.
