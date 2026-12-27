# Game Boy : recompilation fidèle et vrai portage (`--gb-port`)

La recompilation Game Boy par défaut reste la **machine fidèle** décrite par
[RECOMPILATION-MODELE-SATURN.fr.md](../../../RECOMPILATION-MODELE-SATURN.fr.md) :
régions C gardées par les octets du code, registres dans `gbr`, cycles comptés
par `CY()`, synchronisation aux têtes de boucle (`SYNC`) et interpréteur `gbl`
comme repli et comme oracle (`--interp`).  Le défaut est inchangé.

## Mode portage natif

`m0recomp --gb-port` (alias `--gameboy-port`, et `--port` pour tous les systèmes
portés) produit un projet en mode **vrai portage** (macro de configuration
`GBL_PORT=1` dans `src/gbl_config.h`) :

- **Appels et retours C directs** : chaque cible statique d'un `CALL` commence
  une fonction C distincte (`r0_xxxx`) ; l'appel pousse l'adresse de retour
  invitée puis appelle directement la fonction traduite
  (`/* direct call to translated function */`) et `RET` rend la main par un
  `return` C après contrôle de la pile.
- **Registres matériels constants résolus à la compilation** : les lectures et
  écritures à adresse constante `$FFxx` deviennent des appels directs aux
  périphériques (`gbl_ppu_read`/`gbl_ppu_write` pour `$FF40-$FF4B`,
  `gbl_apu_read`/`gbl_apu_write` pour `$FF10-$FF3F`) ou des accès constants
  en ligne (`gbl_gen_port_rd_const`/`gbl_gen_port_wr_const`, `gbl_joyp`,
  `gbl_wram`, `gbl_vram`, `gbl_hram`, `gbl_ie`).  La VRAM et la WRAM restent
  des accès directs en ligne.
- **Attentes remplacées par un saut à l'évènement** : les boucles d'attente
  reconnues par le générateur (attente de `LY`/`STAT`, drapeau en RAM,
  temporisation) deviennent `gbl_gen_port_wait(pc)` : le temps saute au
  prochain évènement matériel (transition PPU, VBlank, timer, série), les
  interruptions sont prises par l'entrée de l'interpréteur, puis la boucle
  relit le registre à l'instant de l'évènement.  Les boucles de temporisation
  pures sont terminées en une fois (`gbl_gen_port_spin_n`).  Le relevé
  `gb_waits.txt` (et `port_waits.txt`) liste les attentes reconnues avec leur
  type, leur période et l'adresse.
- **Synchronisation aux seuls points observables** : plus de `CY()` ni de
  `SYNC()` aux entrées de région ou de boucle, ni de contrôle de budget par
  instruction ; le temps n'avance qu'aux attentes et aux accès matériels
  observables (lecture de `LY`/`STAT`/`IF`, écriture des registres vidéo, son,
  timers, `IE`/`IF`, DMA OAM, `HALT`, interruptions).  L'horloge logicielle
  démarre à 4096 cycles dans ce mode pour que l'ancrage d'activation du PPU
  (`line_start = cyc - 2`) ne déborde pas autour de zéro.
- **Repli et oracle** : le même binaire garde l'interpréteur ; `--interp`
  exécute tout par l'interpréteur fidèle et sert de référence.  Un code en RAM
  ou hors couverture garde son passage par l'interpréteur.

## Vérification

`ctest -R gb_port_end_to_end` construit la fixture synthétique
`tests/gb_port_fixture.py` (aucune ROM) : elle initialise PPU/APU, calcule
(1024 itérations d'une boucle arithmétique en portées par la mesure), dessine
(tuile, carte, défilement), appelle un sous-programme et attend le VBlank par
une boucle de scrutation `LY`.  Le projet portage et le projet fidèle, ainsi
que le portage lancé avec `--interp`, donnent les mêmes image PPM, WAV, WRAM
et `run_hash` sur 10 trames.  Le test vérifie aussi le relevé des attentes,
l'appel direct, la résolution des registres constants et l'absence de `CY(` et
de `SYNC(gbr.pc)` dans le C généré.

## Mesure d'instructions hôte

Fixture de mesure `fixture(wait='halt', compute_iters=1024)` : chaque trame
calcule 1024 tours d'une boucle arithmétique de 10 instructions (~10 260
instructions invitées par trame), dessine (défilement, carte, motif de tuile)
et attend le VBlank par `HALT` (saut à l'évènement, aucune boucle d'attente
comptée).  Pour isoler le code traduit du compositeur PPU de l'hôte, la mesure
passe `--no-render` (les écritures de dessin du jeu restent exécutées, la
sortie de lignes de l'hôte est seule coupée).  Compteur `perf stat -e
instructions:u`, différence entre 60 et 10 trames divisée par 50, sur cette
machine (GCC 16.2.1, hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 153 377 |
| Portage `--gb-port` | 150 660 (**−1,8 %**) |

Les empreintes (image, son, WRAM, `run_hash`) sont identiques dans les deux
modes.  Ce sont des observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Les compteurs de cycles (`gbr.cyc`), le `state_hash` et le `pc` en fin de
  trame peuvent différer : le portage ne compte plus les instructions.
- Les effets par ligne pilotés par des écritures minutées au cycle près ou
  des compteurs de boucles très fins peuvent changer d'une ligne ; les jeux
  qui attendent un évènement matériel (VBlank, STAT, timer) et écrivent leurs
  registres à ce moment gardent la même image.
- Une initialisation plus longue qu'une trame avec l'écran éteint produit
  chez le fidèle des trames virtuelles supplémentaires (horloge PPU hors
  écran) ; le portage, où l'initialisation ne consomme pas de temps, les
  évite.  La fixture ci-dessus garde l'initialisation hors écran sous la
  première échéance virtuelle pour que les images coïncident dès la trame 1.
- Les sauvegardes d'état et la pile morte (`PUSH AF` hors pile active) ne
  sont pas garanties identiques au bit près ; sauvegardes et son sur fixture
  le sont.
