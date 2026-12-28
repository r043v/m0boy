# Neo Geo : recompilation fidèle et vrai portage (`--neogeo-port`)

La recompilation Neo Geo par défaut reste la **machine fidèle** : régions
68000 gardées par les octets et les banques P, comptage exact des cycles et
du nombre d'instructions (`M68K_INSN_CLOCK`), bus et banques commutables,
LSPC/Z80/YM2610/ADPCM, BIOS HLE et interpréteur comme repli et oracle
`--interp`.  Elle reste le défaut et la référence.

## Mode portage natif

L'option explicite `--neogeo-port` (alias `--ng-port`, ou `--port`) écrit
`NG_PORT=1` dans `native/neogeo_config.h` et produit un projet en **vrai
portage** :

- **Appels et retours C directs** : un `JSR` absolu long vers une cible
  traduite dans une autre région pousse l'adresse de retour sur la pile 68000,
  sauvegarde `sr`, synchronise l'horloge (`M68K_FLUSH`), puis appelle
  directement la fonction de région C `ng68k_rN(m, entrée)` sans passer par
  l'aiguilleur.  Au retour, si `pc` vaut l'adresse attendue, l'exécution
  reprend dans la région appelante ; sinon la main revient à l'aiguilleur avec
  le `pc` réel.  `RTS` est marqué `direct return` et rend la main par le retour
  C de la région après restauration de `sr` et des compteurs.  Les déclarations
  des régions sont émises dans l'en-tête commun à tous les fichiers générés,
  ce qui permet les appels entre fragments de traduction.
- **Ports matériels constants résolus** : les accès constants hors de la
  travaille RAM et du premier MiB de P (`$200000` et plus : palette
  `$400000-$7FFFFF`, VDP/contrôleurs/Z80/YM `$300000-$3FFFFF`, SRAM, BIOS et
  registre de banque) deviennent `ng_gen_port_rd8/16/32` et
  `ng_gen_port_wr8/16/32` : ces fonctions synchronisent l'horloge autour de
  l'accès puis appellent directement `ng68k_bus_read`/`ng68k_bus_write`, sans
  refaire le test mémoire-direct.  La travaille RAM (`$100000`) et la ROM P
  basse gardent leurs accès directs en ligne ; les tailles 32 bits gardent
  l'ordre exact de deux accès 16 bits.
- **Attentes et évènements conservés** : le runtime reconnaît déjà les boucles
  d'attente 68000 (`m68k_wait.h` : test `TST`/`BTST`/`CMPI` sur RAM absolue,
  écritures `ADDQ`/`CLR` et `Bcc` arrière) et les saute via
  `m68k_wait_step`/`wait_horizon` ; les branches arrières courtes du code
  traduit sortent vers `m68k_wait_branch`, puis le runtime continue la boucle
  surveillée en interpréteur.  Le mode portage liste dans `neogeo_waits.txt`
  (et `port_waits.txt`) les boucles d'inactivité simples `test+bcc` et les
  sauts sur eux-mêmes ; les tranches, VBlank, Raster, watchdog et
  synchronisation Z80/audio gardent le même calendrier d'évènements.
- **Repli et oracle** : le même binaire garde l'interpréteur ; `--interp`
  exécute tout par la machine fidèle et sert de référence.  Les options de
  mesure `--no-render` (coupe la composition des lignes) et `--no-audio`
  (avance l'horloge d'échantillonnage sans synthétiser le YM2610) ne changent
  ni le CPU ni les autres périphériques.

## Vérification

`ctest -R ng_port_end_to_end` construit une cartouche synthétique
`tests/test_ng_port.py` (aucune ROM) : puce P avec signature `NEO-GEO`, titre,
vecteurs, gestionnaire VBlank qui réécrit un drapeau, compte les trames,
nourrit le chien de garde et acquitte l'IRQ4, boucle principale qui appelle un
sous-programme de dessin (palette `$401FFE`) à chaque tour puis attend un
drapeau par `TST.W`/`BEQ.S`, et puce M dont le Z80 règle un ton SSG du YM2610.
Le projet portage, le projet fidèle et `--interp` donnent le même état résumé
(`m68k_pc`, `z80_pc`, `m68k_instructions`, `cycles`, `faults`), des images PPM
et des sons WAV identiques octet pour octet.  Le test vérifie
`neogeo_config.h`, `neogeo_waits.txt`, les marqueurs d'appel/retour C directs
et la résolution des ports constants, ainsi que les alias `--ng-port` et
`--port`.

## Mesure d'instructions hôte

Fixture `tests/test_ng_port.py`, 10 trames contre 60 trames,
`--no-render --no-audio`, sans `--ppm` ni `--wav` ; `perf stat -e
instructions:u`, différence divisée par 50, sur cette machine (Clang 23.1.1,
hôte x86_64) :

| Construction | Instructions hôte / trame |
|---|---:|
| Fidèle par défaut | 657 424 |
| Portage `--neogeo-port` | 542 229 (**−17,5 %**) |

Le calcul, le dessin par les ports VDP/palette et les appels du sous-programme
restent exécutés dans les deux constructions ; seuls le rendu de lignes et la
synthèse YM2610 (coût fixe identique dans les deux modes) sont coupés pour
isoler le coût du CPU.  Ce sont des observations de l'outil, pas une mesure
matérielle.

## Coût du Z80 son (28 décembre 2026)

Sur `bench_neogeo` (boucle Z80 de 6 instructions dans le M-ROM, 5 trames, `perf stat -e
instructions:u`), le Z80 recompilé s'arrête sur les évènements de cycles au milieu d'une
région. `options.entry_all = true` dans `recompiler/src/system/neogeo/z80_emitter.cpp` fait de
chaque instruction une entrée du `switch` et de `ng_z80_lookup` : la reprise reste traduite
au lieu de retomber dans l'interpréteur (3 176 instructions interprétées sur 5 trames avant).
Le compteur de rafraîchissement `R` est accumulé dans le local `sg_rf_` des régions précises
et replié dans `Z.r` par `SG_R_FLUSH` avant un évènement, une lecture de R, un helper générique
ou un retour (`neogeo_z80.h`, `ADV`/`SYNC` redéfinis).

| Mesure | Avant | Après |
|---|---:|---:|
| Sans LTO (nos builds) | 42,49 | **21,24** |
| Script `bench_platforms.py` (LTO par défaut) | 40,08 | **21,19** |
| Interpréteur du même projet (sans LTO / script) | 124,05 / 104,84 | 124,05 / 104,84 |

Le coût du seul code traduit sur la boucle (micro-banc) passe de 24,07 à 21,74 instructions
hôte par instruction, après une hausse transitoire à 26,4 due aux étiquettes et entrées de
reprise. Recul : le `switch` et la table de hachage grossissent avec le nombre d'instructions
du son (coût mémoire/flash non mesuré sur ROM réelle). `neogeo_host` imprime `state_hash`
(état carte, 68000 et Z80) ; il est identique à `--interp` (`463c4c3a43fb8c30` sur la
cartouche du banc à 5 trames). Tests : `neogeo_z80_random` (code Z80 aléatoire, couverture
complète et amincie, 4 graines, trames 5 et 11), `cov_loop_neogeo`, `ng_port_end_to_end`.

## Différences légitimes

- Les compteurs internes de régions/instructions interprétées peuvent différer
  selon le découpage des appels directs ; l'état résumé, les images et le son
  restent identiques sur la fixture.
- Seuls la première banque P à `$200000` et le premier MiB à `$100000` sont
  traduits ; les appels indirects, les exceptions, le code des autres banques
  et le code non traduit gardent le passage par l'interpréteur.
- Les boucles d'attente complexes restent sautées par la machine fidèle
  (`m68k_wait.h`) plutôt que par un chemin de portage dédié ; le relevé
  `neogeo_waits.txt` distingue les attentes simples reconnues à la
  compilation.
- La sauvegarde d'état et les mesures de cycles internes de l'hôte ne sont
  pas garanties identiques au bit près hors des fixtures.


L'hôte `neogeo_host` imprime un `state_hash` (FNV-1a de l'état de la carte, du 68000 et du Z80
son) sur sa ligne d'état. `tests/test_ng_port.py` et `cov_loop_neogeo` le comparent à
`--interp`, avec l'image et le son.
