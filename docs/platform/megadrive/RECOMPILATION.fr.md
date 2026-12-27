# Mega Drive : recompilation fidèle et vrai portage (`--md-port`)

La recompilation Mega Drive par défaut reste la **machine fidèle** : régions
68000 gardées par les octets du code sous leur contexte, comptage des cycles
et budget par tranche, ordonnanceur de lignes VDP (VBlank, HBlank, DMA),
Z80 son, PSG et YM2612 émulés, et interpréteur 68000 comme repli et oracle
`--interp`.  Elle reste le défaut et la référence.

## Mode portage natif

L'option explicite `--md-port` (alias `--megadrive-port`, ou `--port`) écrit
`MD_PORT=1` dans `src/md_config.h` et produit un projet en **vrai portage** :

- **Appels et retours C directs** : un `JSR` absolu long vers une cible
  traduite dans une autre région pousse l'adresse de retour sur la pile 68000,
  sauvegarde `sr`, synchronise l'horloge, puis appelle directement la fonction
  de région C `r_N(m, entrée)` sans passer par le répartiteur.  Au retour, si
  `pc` vaut l'adresse de retour attendue, l'exécution reprend dans la région
  appelante ; sinon la main revient au répartiteur avec le `pc` réel.
  `RTS` est marqué `direct return` et rend la main par le retour C de la
  région après avoir dépilé `pc` et restauré les drapeaux.
- **Ports matériels constants résolus** : les accès constants à la fenêtre
  matérielle `$A00000-$A0FFFF` (Z80, E/S) et `$C00000-$C0001F` (VDP, compteur
  H/V) deviennent `md_gen_port_rd8/16/32` et `md_gen_port_wr8/16/32` : ces
  fonctions synchronisent l'horloge autour de l'accès puis appellent
  directement `md_full_read*`/`md_full_write*`, sans refaire le test
  mémoire-direct.  La ROM, la travaille RAM (`$FF0000`) et la SRAM gardent
  leurs accès directs en ligne.
- **Attentes relevées et sautées** : les boucles d'attente reconnues par le
  runtime (`TST`/`BTST`/`CMPI` sur adresse absolue de RAM suivi d'un `Bcc`
  arrière, et sauts sur eux-mêmes) sont listées dans `md_waits.txt` et
  `port_waits.txt`.  Le code traduit conserve le saut `m68k_idle` qui dépense
  le tour jusqu'à la fin de la tranche, et l'interpréteur garde sa détection
  de boucles d'attente ; les interruptions, le VBlank/HBlank, le DMA et la
  synchronisation Z80/audio voient ainsi exactement les mêmes évènements que
  dans la machine fidèle.  L'ordonnanceur de lignes n'est pas supprimé.
- **Repli et oracle** : le même binaire garde l'interpréteur ; `--interp`
  exécute tout par la machine fidèle et sert de référence.  `--no-render`
  (mesure uniquement) coupe la composition de la dernière image sans changer
  le CPU ni les périphériques.

## Vérification

`ctest -R md_port_end_to_end` construit la fixture synthétique
`tests/test_md_port.py` (aucune ROM) : initialisation VDP et affichage d'une
tuile rouge sur le plan A, écriture PSG, lecture constante du compteur H/V,
boucle de calcul qui appelle un sous-programme par itération (`JSR`/`RTS`),
gestionnaire VBlank qui réécrit la palette et un compteur, puis attente par
`TST.W`/`BEQ.S` sur un drapeau en RAM.  Le projet portage, le projet fidèle
et `--interp` donnent les mêmes `run_hash`, `image_hash` et `audio_hash`, des
images PPM et WAV identiques octet pour octet.  Le test vérifie en plus
`md_waits.txt`, la résolution des ports constants et les marqueurs d'appel et
de retour C directs, ainsi que les alias `--megadrive-port` et `--port`.

## Mesure d'instructions hôte

Fixture `tests/test_md_port.py` (`fixture_rom()`), 10 trames contre 60
trames, `--no-render`, sans `--wav` ni `--ppm` ; `perf stat -e
instructions:u`, différence divisée par 50, sur cette machine (Clang 23.1.1,
hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 1 141 855 |
| Portage `--md-port` | 1 043 831 (**−8,6 %**) |

Le gain vient des appels C directs du sous-programme exécuté dans la boucle
de calcul et des accès constants aux ports VDP/PSG ; le reste de la boucle
était déjà traduit en C.  Ce sont des observations de l'outil, pas une mesure
matérielle.

## Différences légitimes

- Les compteurs d'observation `native_hits`/`fallback_hits` diffèrent, car
  les appels directs évitent des entrées de région ; `run_hash`, images et
  son restent identiques sur les fixtures.
- Les appels indirects (`JSR (An)`), les exceptions, les retours modifiant
  la pile et le code non traduit gardent le passage par l'interpréteur.
- La sauvegarde d'état et les mesures de cycles internes de l'hôte ne sont
  pas garanties identiques au bit près hors des fixtures.

## Conformité du runtime (2026-12-27)

Corrections de `md_full_bus.c` et `md_full_audio.c` d'après `genvdp`/`gen-hw`, épinglées par le test
`megadrive_full_bus` (contre-vérification : `memscan/docs/audits/megadrive-conformite.fr.md`).

- DMA fill : l'octet bas à l'adresse, puis l'octet haut « longueur » fois à l'adresse ^ 1.
- DMA copy : l'adresse avance du registre 15.
- Écriture VDP en mode lecture ignorée ; une écriture de registre efface le code ; un accès au data port
  abandonne le demi-mot de commande en attente.
- Écriture VRAM à adresse impaire : octets échangés. VSRAM au-delà de `$4F` ignorée.
- Miroirs de la RAM 68000 de `$E00000` à `$FFFFFF`.
- PSG : l'atténuation 15 est muette (les empreintes audio changent).

Les deux films Gens utilisés (Sonic 1 2410M, Streets of Rage 1064M) donnent la même RAM et la même image
avant et après, aux trames échantillonnées.
