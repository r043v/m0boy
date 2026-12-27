# Neo Geo Pocket : recompilation fidèle et vrai portage (`--ngp-port`)

La recompilation Neo Geo Pocket par défaut reste la **machine fidèle** :
régions TLCS-900H gardées par la carte et la mémoire, drapeaux paresseux,
compteur d'évènements par instructions, K2GE/T6W28/Z80 son et BIOS simulé,
avec l'interpréteur comme repli et oracle `--interp`.  Elle reste le défaut
et la référence.

## Mode portage natif

L'option explicite `--ngp-port` (ou `--port`) écrit `NGP_PORT=1` dans
`src/ngp_config.h` et produit un projet en **vrai portage** :

- **Appels et retours C directs** : chaque cible de `CALL`/`CALR` devient une
  entrée de fonction de région déclarée à l'avance ; l'appel sauvegarde les
  registres invités dans `machine.cpu`, appelle directement `region_N()`, puis
  recharge l'état au retour.  `RET`/`RETI` rendent directement la main à la
  fonction C appelante (`/* direct return */`) après avoir restauré `pc` et
  les registres.
- **Accès constants aux périphériques résolus** : les accès à adresse
  constante passent par `ngp_gen_ld8/16/32` et `ngp_gen_st8/16/32` : la RAM de
  travail, la cartouche et la mémoire K2GE restent des accès directs en
  ligne ; les registres d'E/S (`$8000-$8FFF`), la palette, les timers, le
  contrôleur d'interruption et les autres adresses constantes passent par les
  portes natives `ngp_read`/`ngp_write` (ou `ngp_read16`/`ngp_write16`,
  `ngp_read32`/`ngp_write32`) sans quitter la région.
- **Attentes reconnues et relevées** : les boucles arrière courtes sans
  écriture (scrutation d'un compteur en RAM, boucle d'inactivité) et les
  sauts sur eux-mêmes sont reconnus ; le runtime conserve son saut
  d'évènement (`ngp_rt_idle`, `idle_loop`) pour avancer jusqu'à la ligne ou
  l'interruption suivante.  Le relevé `ngp_waits.txt` (et `port_waits.txt`)
  les liste.
- **Repli et oracle** : le même binaire relance la machine fidèle avec
  `--interp` ; le code non traduit reste exécuté par l'interpréteur.

## Vérification

`ctest -R ngp_port_end_to_end` construit les fixtures synthétiques
`tests/ngp_fixture.py` et `tests/ngp_stress.py` (aucune ROM) : la première
dessine une carte K2GE par son gestionnaire V-INT et attend un compteur ; la
seconde exerce les sous-programmes, les appels/retours, les registres K2GE et
les compteurs d'interruption.  Le projet portage, le projet fidèle et
`--interp` donnent les mêmes image PPM, WAV et `run_hash` ; le test vérifie le
relevé `ngp_waits.txt`, les accès constants résolus et la présence des
marqueurs d'appel/retour C directs sur la fixture à sous-programmes.

## Mesure d'instructions hôte

Fixture `tests/ngp_stress.py`, programme `stress(1)` (calcul et accès mémoire
en boucle dans le programme principal, gestionnaire V-INT qui réécrit une
entrée de carte K2GE chaque trame), `--no-render` (composition de ligne K2GE
coupée, état et IRQ inchangés), sans `--ppm` ni `--wav` ; `perf stat -e
instructions:u`, différence entre 60 et 10 trames divisée par 50, sur cette
machine (Clang 23.1.1, hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 666 987 |
| Portage `--ngp-port` | 591 118 (**−11,4 %**) |

Image, son et `run_hash` sont identiques entre les deux constructions sur les
fixtures.  Ce sont des observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Les compteurs de cycles internes de l'hôte et les relevés `executed` peuvent
  varier selon les chemins d'appel ; sur les fixtures le `run_hash` reste
  identique.
- Les programmes qui comptent le temps par une temporisation en instructions
  plutôt que par les timers/V-INT restent hors du modèle de portage ; le
  runtime avance aux évènements de ligne.
- La sauvegarde d'état et les appels indirects en RAM ne sont pas garantis
  identiques au bit près hors des fixtures.
