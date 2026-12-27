# MSX1 : recompilation fidèle et vrai portage (`--msx-port`)

La recompilation MSX par défaut reste la **machine fidèle** décrite par
`RECOMPILATION-MODELE-SATURN.fr.md` : le traducteur Z80 partagé avec la
SG-1000/Game Gear/Master System, les régions gardées par les octets du code,
le comptage des T-states, le VDP TMS9918A, le PSG AY-3-8910, le PPI et le BIOS
simulé, avec l'interpréteur comme repli et oracle `--interp`.  Elle reste le
défaut et la référence.

## Mode portage natif

L'option explicite `--msx-port` (ou `--port`) écrit `SG_PORT=1` dans
`src/sg_config.h` et produit un projet en **vrai portage** :

- **Appels et retours C directs** : chaque cible statique d'un `CALL` ouvre
  une fonction C distincte ; `CALL` pousse l'adresse de retour invitée et
  appelle directement la fonction traduite ; `RET`/`RETI` rendent la main par
  un `return` C après contrôle du retour attendu.  Les appels au BIOS simulé
  gardent leur porte directe (`sg1000_out` de la routine).
- **Ports constants résolus à la compilation** : les `IN`/`OUT` à port
  constant deviennent `sg_gen_port_in_const`/`sg_gen_port_out_const` :
  VDP `$98`/`$99`, PSG AY-3-8910 `$A0`/`$A1`/`$A2`, PPI `$A8-$AA` et ports
  clavier, via `sg1000_in`/`sg1000_out` du runtime MSX ; les accès mémoire
  ordinaires gardent les macros directes `RD`/`WR`.
- **Attentes remplacées par un saut à l'évènement** : les boucles de
  scrutation sans écriture lisant un port constant (par exemple
  `IN A,($99) ; AND $80 ; JR Z` pour le statut VDP), le `JR $`/`JP $` sur
  lui-même et les boucles de drapeau reconnues deviennent
  `sg_gen_port_wait(pc)` : `sg_sync` met VDP/AY/BIOS à l'heure et
  `sg_event` prend l'interruption, puis la boucle relit le port à l'instant
  de l'évènement.  `HALT` garde son saut à l'évènement.  Le relevé
  `msx_waits.txt` (et `port_waits.txt`, `sms_waits.txt`) liste les attentes
  reconnues.
- **Synchronisation aux seuls points observables** : le code traduit
  n'émet plus `ADV`, `CY`, `SYNC`, `BSYNC` ni `SG_IDLE` ; le temps n'avance
  qu'aux attentes, aux accès matériels observables (ports VDP/PSG/PPI,
  banques de cartouche, appels BIOS), à `HALT` et aux interruptions.  `EI`
  rend directement la main à l'instruction suivante.
- **Repli et oracle** : le même binaire garde le modèle fidèle avec
  `--interp` ; le code non traduit ou en RAM reste exécuté par
  l'interpréteur.

## Vérification

`ctest -R msx_port_end_to_end` construit la fixture synthétique
`tests/msx_port_fixture.py` (aucune ROM) : initialisation directe du VDP en
mode 2 par les ports `$99`/`$98` (sans appel BIOS coûteux en cycles), tuile,
table de couleurs et première ligne de noms, AY-3-8910 réglé en sortie
constante non silencieuse (ton et bruit coupés, volume du canal A à 15),
attente du VBlank par scrutation du statut `$99`, sous-programme de dessin
qui modifie le motif et une entrée de la table des noms, et boucle de calcul
en registres.  Le projet portage, le projet fidèle, le portage lancé avec
`--interp` et l'alias `--port` donnent les mêmes image PPM et WAV sur 10
trames.  Le test vérifie le relevé `msx_waits.txt`, la résolution des ports
constants, l'appel et le retour C directs, et l'absence de `CY(`, `ADV(`,
`SYNC(`, `BSYNC(` et `SG_IDLE(` dans `src/sg_gen.c`.

## Mesure d'instructions hôte

Fixture `tests/msx_port_fixture.py` avec `compute_iters=250` et attente par
`HALT` (coût constant dans les deux modèles), `--no-render` (écritures VDP/AY
exécutées, tracé de lignes coupé), sans `--shot` ni `--wav` ;
`perf stat -e instructions:u`, différence entre 60 et 10 trames divisée par
50, sur cette machine (Clang 23.1.1, hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 16 310 |
| Portage `--msx-port` | 15 337 (**−6,0 %**) |

Image et son sont identiques octet pour octet entre les deux constructions.
Ce sont des observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Les compteurs de cycles (`machine.cyc`), `state_hash` et `run_hash` (qui
  inclut les cycles) peuvent différer de quelques T-states : le portage ne
  compte plus les instructions.  Images et son sur les fixtures sont
  identiques.
- Les effets par ligne pilotés par des écritures minutées au cycle près ou des
  temporisations en boucle restent hors du modèle de portage.  Une attente qui
  ne lit ni port constant ni drapeau en RAM reconnu garde sa formulation ou
  retombe sur l'interpréteur.
- Pour un son strictement identique au fichier près, la fixture règle l'AY en
  sortie constante : un changement de phase d'un ou deux échantillons près du
  VBlank peut décaler une forme d'onde ou le compteur d'enveloppe minuté au
  cycle.  C'est une propriété du modèle sans comptage de cycles, pas du
  périphérique AY lui-même.
- Les appels BIOS simulés qui « dépensent » beaucoup de cycles (par exemple
  `INIGRP` qui remplit 16 Ko de VRAM avec 24 cycles par octet) peuvent faire
  sauter plusieurs trames à la première synchronisation du portage ; une
  fixture de comparaison image/son écrit donc directement les registres VDP.
- La sauvegarde d'état n'est pas garantie identique au bit près.
