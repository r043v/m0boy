# Game Gear : recompilation fidèle et vrai portage (`--gg-port`)

La recompilation Game Gear par défaut reste la **machine fidèle** décrite par
`RECOMPILATION-MODELE-SATURN.fr.md` (modèle fidèle commun, régions Z80
gardées par les octets du code, comptage des T-states, interpréteur `sg_event`
comme repli et oracle `--interp`).  Elle reste le défaut et la référence.

## Mode portage natif

L'option explicite `--gg-port` (alias de `--sms-port`, également activée par
`--port`) écrit `SG_PORT=1` dans `src/sg_config.h`.  Le générateur et le
traducteur Z80 partagés avec la Master System et la SG-1000 produisent alors :

- **Appels et retours C directs** : chaque cible statique d'un `CALL` ouvre
  une fonction C distincte ; `CALL` pousse l'adresse de retour invitée puis
  appelle directement la fonction traduite, `RET`/`RETI` rendent la main par
  un `return` C avec contrôle du retour attendu.
- **Ports constants résolus** : les `IN`/`OUT` à port constant passent par
  `sg_gen_port_in_const`/`sg_gen_port_out_const` : VDP Game Gear (`$BE`/`$BF`),
  compteur V et PSG (`$7E`/`$7F`), manette et contrôle d'E/S (`$DC`/`$DD`),
  contrôle d'E/S (`$3F`), les lectures de données ordinaires restant des
  macros directes `RD`/`WR`.
- **Attentes remplacées par un saut à l'évènement** : boucles de scrutation
  de port sans écriture (`IN A,($BF) ; AND $80 ; JR Z`, compteur V `$7E`),
  `JR $`/`JP $` sur lui-même et boucles de drapeau reconnues deviennent
  `sg_gen_port_wait(pc)`, qui avance au prochain évènement matériel, met à
  jour VDP/PSG et laisse `sg_event` prendre les interruptions, puis relit le
  port à cet instant.  `HALT` garde son saut à l'évènement.  Le relevé
  `gg_waits.txt` (et `port_waits.txt`, ainsi que `sms_waits.txt` pour les
  outils partagés) liste les attentes reconnues.
- **Plus de comptage de cycles dans le code traduit** : aucun `ADV`, `CY`,
  `SYNC`, `BSYNC` ni `SG_IDLE` émis ; le temps n'avance qu'aux attentes, aux
  accès matériels observables, à `HALT` et aux interruptions.  `EI` rend
  directement la main à l'instruction suivante (`ei_delay = 0`).
- **Repli et oracle** : le même binaire relance la machine fidèle avec
  `--interp` ; le code non traduit ou en RAM reste exécuté par
  l'interpréteur.

## Vérification

`ctest -R gg_port_end_to_end` construit la fixture synthétique
`tests/sms_port_fixture.py` avec `--system gg` et `--gg-port` (aucune ROM) :
VDP mode 4 dont la table des noms tombe dans la fenêtre visible 160x144,
palette, tuiles, PSG à sortie constante non silencieuse, attente du VBlank
par scrutation du compteur V `$7E`, sous-programme de dessin et boucle de
calcul en registres.  Le projet portage, le projet fidèle et le portage lancé
avec `--interp` donnent les mêmes image PPM et WAV sur 10 trames.  Le test
vérifie le relevé `gg_waits.txt`, la résolution des ports constants, les
appels/retours C directs et l'absence des macros de comptage de cycles dans
`src/sg_gen.c`.

## Mesure d'instructions hôte

Fixture `tests/sms_port_fixture.py` avec `compute_iters=250` et attente par
`HALT`, `--no-render` (écritures VDP/PSG exécutées, tracé de lignes coupé),
sans `--shot` ni `--wav` ; `perf stat -e instructions:u`, différence entre 60
et 10 trames divisée par 50, sur cette machine (Clang 23.1.1, hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 13 418 |
| Portage `--gg-port` | 11 979 (**−10,7 %**) |

Image et son sont identiques octet pour octet entre les deux constructions.
Ce sont des observations de l'outil, pas une mesure matérielle.

## Différences légitimes

- Les compteurs de cycles (`machine.cyc`), `state_hash` et `run_hash` (qui
  inclut les cycles) peuvent différer de quelques T-states : le portage ne
  compte plus les instructions.  Images et son sur les fixtures sont
  identiques.
- Les effets par ligne pilotés par des écritures minutées au cycle près ou des
  temporisations en boucle restent hors du modèle de portage ; le temps
  n'avance qu'aux attentes et aux accès observables.
- Pour un son strictement identique octet pour octet, la fixture règle le PSG
  à sortie constante : un changement de phase d'un ou deux échantillons près
  du VBlank peut décaler une forme d'onde minutée au cycle.  C'est une
  propriété du modèle sans comptage de cycles, pas une différence du
  périphérique PSG lui-même.
- La sauvegarde d'état n'est pas garantie identique au bit près.
