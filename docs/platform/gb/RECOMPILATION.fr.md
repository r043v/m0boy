# Game Boy : recompilation fidèle et vrai portage (`--gb-port`)

La recompilation Game Boy par défaut reste la **machine fidèle** décrite par
`RECOMPILATION-MODELE-SATURN.fr.md` (modèle fidèle commun) :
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
- **Registres invités en variables locales de région** : en mode portage,
  chaque région charge `gbl_cpu_t G = gbr` au début et travaille sur `G`
  (le compilateur hôte garde ces champs dans ses registres) ; l'état est
  déposé dans `gbr` aux seuls appels C directs, attentes, interruptions et
  accès matériels observables, puis rechargé (`GBL_PORT_FLUSH`/
  `GBL_PORT_RELOAD` et les enveloppes `gbl_*_port`).  C'est la partie
  « registres invités en locales » du modèle de portage qui manquait au
  premier jet : sur la boucle de calcul de la fixture, elle fait passer le
  coût hôte de 27 à 20 instructions par tour, soit environ 26 % de moins sur
  ce code traduit.
- **Repli et oracle** : le même binaire garde l'interpréteur ; `--interp`
  exécute tout par l'interpréteur fidèle et sert de référence.  Un code en RAM
  ou hors couverture garde son passage par l'interpréteur.

## Vérification

`ctest -R gb_port_end_to_end` construit la fixture synthétique
`tests/gb_port_fixture.py` (aucune ROM) : elle initialise PPU/APU, calcule
(une boucle arithmétique en portées par la mesure), dessine
(tuile, carte, défilement), appelle un sous-programme et attend le VBlank par
une boucle de scrutation `LY`.  Le projet portage et le projet fidèle, ainsi
que le portage lancé avec `--interp`, donnent les mêmes image PPM, WAV, WRAM
et `run_hash` sur 10 trames.  Le test vérifie aussi le relevé des attentes,
l'appel direct, la résolution des registres constants et l'absence de `CY(` et
de `SYNC(gbr.pc)` dans le C généré.

## Mesure d'instructions hôte

Fixtures de mesure `tests/gb_port_fixture.py` (boucle de calcul en 16 bits,
donc un nombre de tours réellement égal à `compute_iters`, dessin d'une tuile
et de la carte, défilement, attente du VBlank par `HALT`) avec
`compute_iters = 700`, soit 8 400 instructions invitées de calcul par trame
(`--no-render` coupe le tracé des lignes de l'hôte ; les écritures de dessin
du jeu restent exécutées).  Compteur `perf stat -e instructions:u`,
différence entre 60 et 10 trames divisée par 50, sur cette machine
(GCC/Clang x86_64) :

| Construction | Instructions hôte / trame | Écart |
|---|---:|---:|
| Fidèle par défaut | 148 568 | |
| Portage `--gb-port` | 143 610 | **−3,3 %** |
| Fidèle, `--no-frame-hash` | 42 383 | |
| Portage `--gb-port`, `--no-frame-hash` | 37 425 | **−11,7 %** |

Images, son et WRAM sont identiques au bit près entre les deux modes sur
cette fixture.  `--no-frame-hash` est une option de mesure du harnais hôte
(les empreintes `frame_hash`/`state_mix` par trame sont sautées ; le jeu et
les périphériques ne changent pas).

### Pourquoi le gain initial était faible (1,8 %)

La première mesure (`fixture(wait='halt', compute_iters=1024)`) donnait
153 377 contre 150 660 instructions hôte par trame (−1,8 %), et nous l'avons
reproduite à 135 594 contre 132 857 (−2,0 %) sur la machine de ce dossier.
Trois faits l'expliquent :

1. **Le harnais hôte domine la mesure** : `frame_hash` parcourt les 23 040
   pixels et `state_mix` hache WRAM/HRAM/IO à chaque VBlank, soit environ
   129 600 instructions hôte par trame, identiques dans les deux
   constructions.  Sur 150 000 instructions, le code traduit n'en représente
   qu'une petite partie ; un gain de 25 % sur ce code ne pèse que quelques
   pour cent du total.  C'est pourquoi la mesure `--no-frame-hash` isole
   mieux le runtime et le code traduit.
2. **La fixture historique ne faisait pas 1024 tours** : `ld e,1024`
   n'encode qu'un immédiat 8 bits (`0x00`), donc la boucle faisait 256 tours
   (environ 2 560 instructions invitées) et non 10 260.  La fixture utilise
   maintenant un compteur 16 bits (`ld de,nn` / `dec de` / `ld a,d ; or e` /
   `jr nz`) ; `compute_iters` est respecté jusqu'à 65 535.
3. **Le fidèle bénéficiait déjà du cache de registres du compilateur** :
   dans une région sans appel, le compilateur hôte garde les champs scalaires de `gbr` dans
   des registres hôtes ; retirer `CY()`/`SYNC()` ne supprimait donc que le
   comptage de cycles (~1 800 instructions par trame pour 256 tours).  Le
   cache local `G` et la fixture à 700 tours font passer l'écart à 3,3 %
   (11,7 % sans les empreintes hôte), et le coût marginal d'un tour de
   calcul chute de 27 à 20 instructions hôte.  Ces chiffres restent des
   observations de l'outil, pas une mesure matérielle.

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
