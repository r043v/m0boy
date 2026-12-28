# PC Engine : recompilation fidèle et vrai portage (`--pce-port`)

La recompilation PC Engine par défaut reste la **machine fidèle** décrite par
`RECOMPILATION-MODELE-SATURN.fr.md` : régions HuC6280 gardées par les octets
du code sous leur contexte MPR, comptage des cycles et budget par tranche,
VDC/VCE/PSG/timer émulés ligne par ligne, et interpréteur `huc6280.c` comme
repli et oracle `--interp`.  Elle reste le défaut et la référence.

## Mode portage natif

L'option explicite `--pce-port` (ou `--port`) écrit `PCE_PORT=1` dans
`src/pce_config.h` et produit un projet en **vrai portage** :

- **Appels et retours C directs** : chaque cible statique d'un `JSR`/`BSR`
  commence sa propre fonction C (découpage de région dédié) ; l'appel passe
  par un appel C direct et `RTS` rend la main par le retour C de la région,
  l'appelant vérifiant le point de retour et le contexte MPR.
- **Ports matériels constants résolus** : les accès constants à la page
  d'E/S (`$0000-$1FFF` : VDC `$0000-$0003`, VCE `$0402-$0405`, PSG
  `$0800-$0807`, timer `$0C00`, manette `$1000`, contrôleur d'interruption
  `$1400`) deviennent `pce_gen_port_rd`/`pce_gen_port_wr`, appels directs
  aux portes natives du bus VDC/VCE/PSG ; les fenêtres ROM/WRAM gardent
  leurs accès directs en ligne.
- **Attentes remplacées par un saut à l'évènement** : les boucles de
  scrutation arrière sans écriture qui lisent un port constant (par exemple
  `LDA $0000 ; AND #$20 ; BEQ attente` pour le statut VBlank du VDC) sont
  reconnues et sortent de la région par `portwait:` /
  `pce_gen_port_wait_request()` ; le pilote de trame laisse alors le VDC
  avancer ligne par ligne et reprend la scrutation à la ligne suivante
  jusqu'à l'évènement, sans compter les tours de boucle sur l'hôte.  Le
  `BRA`/`JMP` sur lui-même utilise le même chemin.  Le relevé
  `pce_waits.txt` (et `port_waits.txt`) liste les attentes reconnues.
- **Plus de comptage de cycles dans le code traduit** : aucun `budget -=`,
  `budget <= 0`, `PCE_BUS_SYNC` ni décompte de cycles par instruction ; le
  temps n'avance qu'aux attentes, aux accès matériels observables et aux
  interruptions.  Le repli interpréteur et `--interp` restent inchangés.
- **Repli et oracle** : le même binaire garde l'interpréteur ; `--interp`
  exécute tout par l'interpréteur fidèle et sert de référence.

## Vérification

`ctest -R pce_port_end_to_end` construit la fixture synthétique
`tests/pce_port_fixture.py` (aucune ROM) : initialisation VDC (affichage
256 pixels, caractère rayé), palette VCE (fond vert, couleur 1 rouge) et PSG
en mode DDA constant non silencieux, attente du VBlank par scrutation du
statut VDC `$0000` bit 5, appel d'un sous-programme de dessin qui réécrit le
motif du caractère depuis le compteur de trame, et boucle de calcul en
registres.  Le projet portage, le projet fidèle, le portage lancé avec
`--interp` et l'alias `--port` donnent les mêmes image PPM et WAV sur 10
trames.  Le test vérifie le relevé `pce_waits.txt`, la résolution des ports
constants (`pce_gen_port_rd`/`pce_gen_port_wr`), l'appel C direct,
`portwait:` et l'absence de `budget -=`/`budget <= 0` dans `src/pce_gen.c`.

## Mesure d'instructions hôte

Fixture `tests/pce_port_fixture.py` avec `compute_iters=250` (boucle de 6
instructions exécutée chaque trame), attente du VBlank par scrutation du
statut, `--no-render` (le VDC avance et les écritures du jeu restent
exécutées, seul le tracé des lignes et la copie de ligne de l'hôte sont
coupés), sans `--shot` ni `--wav` ; `perf stat -e instructions:u`, différence
entre 60 et 10 trames divisée par 50, sur cette machine (Clang 23.1.1, hôte
x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 677 758 |
| Portage `--pce-port` | 178 302 (**−73,7 %**) |

Image et son sont identiques octet pour octet entre les deux constructions
sur cette fixture.  Ce sont des observations de l'outil, pas une mesure
matérielle.

## Différences légitimes

- Les compteurs de cycles (`cpu.cycles`, timer), `run_hash` et le `pc` en fin
  de trame peuvent différer : le portage ne compte plus les instructions.
  Images et son sur les fixtures sont identiques.
- Les effets par ligne pilotés par des écritures VDC/VCE minutées au cycle
  près ou par le timer restent hors du modèle de portage à la trame/ligne :
  le temps n'avance qu'aux attentes et aux accès observables.
- Pour un son strictement identique octet pour octet, la fixture utilise le
  PSG en mode DDA à niveau constant : une forme d'onde ou une enveloppe
  minutée au cycle peut décaler sa phase d'un ou deux échantillons près du
  VBlank.  C'est une propriété du modèle sans comptage de cycles, pas du
  périphérique PSG lui-même.
- La sauvegarde d'état n'est pas garantie identique au bit près.

## PC Engine CD

Un disque `.pcecd` (piste de données, en-tête IPL à `PC Engine CD-ROM SYSTEM`)
est reconnu par `m0recomp` et généré comme un projet PC Engine avec
`PCE_CD`.  Le runtime m0boy porte le démarrage IPL : il copie les secteurs
décrits par l'en-tête dans la RAM CD (`$68-$87`, 256 Kio, fenêtres MPR
comme dans le pont deepeel), initialise les registres VDC du système et
entre à l'adresse indiquée avec les MPR du système (`$FF`, `$F8`, `$80+`)
et `S=$FF`.  Aucun appel à la System Card n'est émulé dans ce runtime.

L'émetteur lit les octets du code dans la source de la piste (table par
bloc de 2 Kio établie depuis l'IPL) et marque les fenêtres CD RAM en accès
rapide, sans repli sur le bus.  Le harnais `--coverage` (et les manques
`M0_COVERAGE`) sortent les offsets de la piste, les adresses CPU et les
contextes MPR, comme pour une HuCard.  `tests/test_pce_cd_e2e.py`
(`pce_cd_end_to_end`) génère un disque synthétique de quatre secteurs (aucun
BIOS, aucun jeu) dont le programme configure VDC/VCE/PSG, lit une table en
RAM CD, écrit en RAM CD et en WRAM et dessine par sous-programme à chaque
VBlank ; le projet précis donne le même `run_hash`, la même image PPM et le
même WAV que `--interp`.

Limite : la System Card HLE, le SCSI, l'ADPCM et la CDDA restent dans le
pont deepeel (`pce_cd_pc`) ; seules les zones chargées par l'IPL sont
recompilées, un jeu CD réel qui appelle le BIOS pilote ou charge d'autres
secteurs reste hors de ce chemin.
