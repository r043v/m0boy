# Master System, Game Gear et SG-1000 : recompilation fidèle et vrai portage (`--sms-port`, `--gg-port`, `--sg1000-port`)

La recompilation Z80 Sega par défaut reste la **machine fidèle** décrite par
`RECOMPILATION-MODELE-SATURN.fr.md` (modèle fidèle commun) :
régions C gardées par les octets du code, drapeaux paresseux, comptage des
T-states (`ADV`/`CY`), synchronisation aux têtes de boucle, et interpréteur
`sg_event` comme repli et comme oracle (`--interp`).  Elle reste le défaut et
la référence.

## Mode portage natif

L'option explicite `--sms-port` (alias `--master-system-port`), `--gg-port`
pour la Game Gear et `--sg1000-port` pour la SG-1000 (toutes via `--port`)
écrivent `SG_PORT=1` dans `src/sg_config.h` et produisent un projet en
**vrai portage** :

- **Appels et retours C directs** : chaque cible statique d'un `CALL` commence
  une fonction C distincte (découpage de région dédié) ; le `CALL` pousse
  l'adresse de retour invitée puis appelle directement la fonction traduite
  (`/* direct call to translated function */`) et `RET`/`RETI` rendent la main
  par un `return` C (`/* direct return */`), l'appelant vérifiant seulement le
  retour attendu.
- **Registres matériels constants résolus à la compilation** : les `IN`/`OUT`
  à port constant deviennent `sg_gen_port_in_const`/`sg_gen_port_out_const`
  (toujours en ligne) : `$BE`/`$BF` appellent directement le VDP
  (`gg_vdp_data_read`, `gg_vdp_status_read`, `gg_vdp_data_write`,
  `gg_vdp_control_write`), `$7E`/`$7F` le compteur V (`gg_vcounter`) et le
  PSG (`gg_psg_write`), `$DC`/`$DD` la manette et le contrôle d'E/S SMS
  (`machine.io_ctl`, `machine.buttons`), `$3F` le contrôle d'E/S.  Les accès
  mémoire ordinaires gardent leurs macros directes `RD`/`WR`.
- **Attentes remplacées par un saut à l'évènement** : les boucles de
  scrutation sans écriture lues sur un port (par exemple
  `IN A,($BF) ; AND $80 ; JR Z` ou le compteur V `$7E`) sont reconnues et
  remplacées par `sg_gen_port_wait(pc)` : le compteur de temps saute au
  prochain évènement matériel (ligne, VBlank, fin de trame), `sg_sync`
  met à jour le VDP/PSG et `sg_event` prend les interruptions, puis la boucle
  relit le port à l'instant de l'évènement.  Le `JR $`/`JP $` sur lui-même et
  les boucles de drapeau en RAM utilisent le même chemin ; `HALT` garde son
  saut à l'évènement.  Le relevé `sms_waits.txt` (et `port_waits.txt`) liste
  les attentes reconnues.
- **Synchronisation aux seuls points observables** : le code traduit n'émet
  plus `ADV`, `CY`, `SYNC`, `BSYNC` ni `SG_IDLE` ; le temps n'avance qu'aux
  attentes, aux accès matériels observables (ports, VDP/PSG/cartouche,
  banque), à `HALT` et aux interruptions.  `EI` rend la main directement à
  l'instruction suivante (`ei_delay = 0`), sans passage par l'interpréteur.
- **Repli et oracle** : le même binaire garde le modèle fidèle avec
  `--interp` (`machine.lookup` et le comptage de cycles complets) ; le code
  non traduit ou en RAM reste exécuté par l'interpréteur.

## Vérification

`ctest -R 'sms_port_end_to_end|gg_port_end_to_end|sg1000_port_end_to_end'`
construit les fixtures synthétiques (aucune ROM) :
`tests/sms_port_fixture.py` pour Master System et Game Gear (initialisation
VDP mode 4 — palette, tuiles, table des noms visible dans la fenêtre 160x144
de la Game Gear —, PSG à sortie constante non silencieuse, attente du VBlank
par scrutation du compteur V `$7E`, sous-programme de dessin et boucle de
calcul en registres), et `tests/sg_port_fixture.py` pour la SG-1000
(initialisation TMS9918A en mode graphique I, SN76489 constant, attente du
VBlank par scrutation du statut `$BF` ou par `HALT`, sous-programme de
dessin, calcul en registres).  Pour chaque système, le projet portage, le
projet fidèle et le portage lancé avec `--interp` donnent les mêmes image PPM
et WAV sur 10 trames.  Les tests vérifient le relevé des attentes, la
résolution des ports constants, l'appel et le retour C directs, et l'absence
de `CY(`, `ADV(`, `SYNC(`, `BSYNC(` et `SG_IDLE(` dans le C généré.

## Mesure d'instructions hôte

Fixtures de mesure avec `compute_iters=250` et attente par `HALT` (le coût de
l'attente est le même dans les deux modèles), qui calculent en registres,
appellent le sous-programme de dessin et attendent le VBlank.  La mesure
passe `--no-render` (le tracé de lignes de l'hôte est coupé, les écritures
VDP/PSG du jeu restent exécutées) et aucun `--shot`/`--wav` n'est demandé,
pour isoler le code traduit.  `perf stat -e instructions:u`, différence entre
60 et 10 trames divisée par 50, sur cette machine (Clang 23.1.1, hôte
x86_64) :

| Construction | Master System | Game Gear | SG-1000 |
|---|---:|---:|---:|
| Fidèle par défaut | 13 181 | 13 418 | 12 254 |
| Portage (`--sms-port` / `--gg-port` / `--sg1000-port`) | 11 999 (**−9,0 %**) | 11 979 (**−10,7 %**) | 11 217 (**−8,5 %**) |

Images et son des constructions fidèle et portage sont identiques octet pour
octet sur les fixtures (WAV comparé octet par octet).  Ce sont des
observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Le compteur de cycles (`machine.cyc`), le `state_hash` et le `run_hash`
  (qui inclut les cycles) peuvent différer de quelques T-states : le portage
  ne compte plus les instructions.  Images et son sur les fixtures sont
  identiques.
- Les effets par ligne pilotés par des écritures minutées au cycle près ou
  des temporisations en boucle restent hors du modèle de portage : le temps
  ne s'écoule qu'aux attentes et aux accès observables.  Une attente qui ne
  lit ni port constant ni drapeau en RAM reconnu doit garder sa formulation
  ou retomber sur l'interpréteur.
- Pour un son strictement identique au fichier près, la fixture règle le PSG
  à sortie constante (période nulle tenue haute) : un changement de phase
  d'un ou deux échantillons près du VBlank peut décaler une forme d'onde
  minutée au cycle.  C'est une propriété du modèle sans comptage de cycles,
  pas une différence du périphérique PSG lui-même.
- La sauvegarde d'état n'est pas garantie identique au bit près.
