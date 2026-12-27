# Saturn : audits de performance

Audit rapide à chaque lecture de code ; les gains non chiffrés ne sont pas mesurés.

## 16 décembre 2026 : tracé VDP1 (`runtime/saturn_vdp.c`)

- **Fait** : `v1_axis` divisait en 64 bits, environ quatre fois par pixel ; la
  plage des coordonnées permet une division 32 bits. Gain non mesuré.
- À faire : `v1_axis` et `v1_ramp` divisent encore à chaque pixel ; un pas
  incrémental (accumulateur d'erreur, comme le matériel) supprimerait ces
  divisions.
- À faire : `v1_texel` retrie le mode couleur, le code de fin et la transparence
  à chaque pixel ; une boucle par mode les sortirait de la boucle.
- À faire : `v1_plot` reteste le clipping, le maillage et le mélange à chaque
  pixel, même quand PMOD les désactive.
- Le shader `video/shaders/vdp1.comp` n'a pas été audité.

## 16 décembre 2026 : échéances du lot de ticks (`runtime/saturn_devices.c`)

- **Fait** (fidélité) : DMAC SH-2, DSP SCU et VDP1 bornent le lot. Le coût n'est
  pas mesuré : un DSP en marche force un lot d'un cycle.
- À faire : exécuter le DSP par tranches jusqu'à son prochain accès à la work RAM
  au lieu de couper le lot à chaque instruction.
- **Fait** : `chainable()`, les réponses de commande CD et les diagnostics de fin
  de trame lisent leur variable d'environnement une seule fois. Gain non mesuré.

## 16 décembre 2026 : profil du rejeu NiGHTS (2000 trames, `perf`, capture WRAM)

`step_inner` 31 %, `sequential` 9 %, `slave_catch_up` 7 %, `saturn_step` 5 %,
`saturn_devices_tick` 5 %, `cache_read` 5 %, `fetch` 4 %, `write_bus` 4 %,
`read_bus` 4 %, `load_interlock` 4 %. Le SH-2 domine : c'est la cible de la
recompilation. `getenv` n'apparaît pas (moins de 0,5 %) : sa mise en cache,
notée plus haut, n'est pas prioritaire.

## 16 décembre 2026 : interlock de chargement (`runtime/sh2.c`)

- **Fait** : `load_interlock` faisait deux `switch` par instruction ; une table de
  64 Kio d'entrées (registres lus et registre chargé par opcode), construite au
  démarrage à partir des mêmes règles, les remplace. Sur 2 000 trames de NiGHTS :
  41,4–43,6 s avant, 39,2–40,7 s après, capture WRAM identique bit à bit.
- Réserve : les deux appelants jettent le résultat (`(void)load_interlock`,
  interlock non facturé depuis `fa33d58`, voir la réserve dans
  `docs/platform/saturn/SYNC.fr.md` de deepeel). La table n'allège donc qu'un
  calcul aujourd'hui sans effet ; il sert si la pénalité est rétablie.

## 16 décembre 2026 : recompilation depuis la couverture (NiGHTS)

Chaîne : `deepeel saturn explore --sh2-coverage F` puis
`m0recomp --system saturn --coverage F`. Couverture de 9 000 trames de film :
10 587 opcodes distincts, 9 037 spécialisés.

- **Fait** (fidélité) : le chemin natif oubliait `saturn_sh2_extra_cycles`, donc
  toute instruction multi-cycle spécialisée coûtait un cycle. Natif et `--interp`
  divergeaient (trame 2300 contre 2303) ; ils sont identiques après correction,
  sur 600 millions d'instructions.
- **Fait** : le projet généré ne se construisait plus (`saturn_scudsp.c` absent de
  la liste, champ `reference_sound_write` disparu encore écrit par l'hôte).
- Mesure (même charge, sans film, une machine) : natif 37,0 s, interprété 37,3 s.
  La spécialisation par opcode n'apporte pratiquement rien : le temps est dans le
  pas SH-2 (bus, échéances, pipeline), pas dans le décodage. La suite utile est la
  recompilation par blocs de base, avec les échéances comptées par bloc.

## 16 décembre 2026 : 68000 son (`runtime/saturn_m68k.c`)

- **Fait** (fidélité) : le dépassement d'une tranche est reporté sur la suivante ;
  chaque lecture du bus son coûte 2 cycles de plus (6 au lieu de 4, comme
  Saturnus) ; le décodeur de boucles d'attente (`md_m68k_wait.h`) ne facture plus
  ces cycles quand il ne fait que lire le code.
- À faire : `md_wait_branch` redécode à chaque branchement arrière d'une boucle
  non reconnue ; mémoriser les échecs par adresse.

## 16 décembre 2026 : PGO sur le projet recompilé (NiGHTS)

- Le projet généré par `m0recomp` se compile avec profil d'exécution par son
  script `m0boy_pgo.cmake`. Commande (depuis n'importe où, `<projet>` étant le
  dossier généré) :
  `cmake "-DTRAIN=saturn_host;<image.cue>;--bios;<bios>;--mute;--steps;150000000" -DTARGET=saturn_host -P <projet>/m0boy_pgo.cmake`
- Mesure (600 millions d'instructions, sans film, deux passes) : 37,0 s sans PGO,
  29,3 s avec (−21 %), capture WRAM identique bit à bit. L'entraînement porte sur
  le début de l'exécution : le gain sur le reste du jeu n'est pas mesuré.
- Profil du pas SH-2 (`perf`, 2 000 trames interprétées) : `step_inner` 29 %,
  `sequential` 9 %, `slave_catch_up` 7 %, `saturn_step` 5 %, `fetch` 5 %. Le
  décodage est déjà une table ; une recompilation par blocs devra donc replier le
  modèle de temps (FetchIF, `MA_until`, échéances) par bloc pour rapporter.

## 16 décembre 2026 : recompilation par blocs, étude préalable

Mesure (compteurs temporaires sur le projet recompilé, NiGHTS, 600 millions de
pas, retirés ensuite) : 434,9 millions de pas du maître, dont 6 % avec l'esclave
éteint et 94 % avec l'esclave actif (état échantillonné un pas sur 64 ; aucune
boucle d'attente de l'esclave reconnue par `wait_loop`). Suites d'adresses
consécutives du maître : l'essentiel des pas est dans des suites de 2 à 15
instructions, avec un second mode de 64 à 127.

Conséquences :

- `chain()` s'arrête dès que l'esclave tourne : il ne sert presque pas ici.
- Un bloc recompilé doit rattraper l'esclave après chaque instruction du maître
  (`slave_catch_up`) pour garder l'ordre des accès au bus. Il ne supprime alors
  que le prologue du pas (arrêt, IRQ, BIOS, lecture et décodage de l'opcode).
- Replier `sequential()` par opcode a déjà été mesuré sans gain.

Plan, chaque étape devant donner une WRAM identique à l'interpréteur :

1. Chaînage avec esclave actif : `chain()` accepte l'esclave et appelle
   `slave_catch_up` après chaque pas. Mesure le gain maximal du prologue sans
   générateur ; si le gain est nul, les blocs générés n'en donneront pas.
2. Blocs depuis la couverture : une fonction par bloc, qui vérifie l'opcode lu
   (code recopié ou modifié en WRAM) et rend la main à la moindre différence.
3. Gain au-delà : retarder l'esclave jusqu'au prochain accès partagé. Cela
   change l'ordre interne et demande une preuve sur le temps de bus avant tout
   code.

### Étape 1 faite : chaînage avec l'esclave actif

`chain()` accepte l'esclave, le rattrape après chaque pas du maître et s'arrête
dès qu'une IRQ ou une NMI devient possible.

- 600 millions de pas (NiGHTS, sans film) : 37,0 s avant, 33,1 s après (−11 %) ;
  avec la PGO, 25,9 s (−30 % au total).
- Identité : WRAM et sortie de l'hôte identiques avec et sans
  `DEEPEEL_SAT_NOCHAIN=1` à 50, 150, 300, 450 et 900 millions de pas.
- Portée : seuls les appelants de `saturn_run` (hôte recompilé) en profitent ;
  deepeel avance par `saturn_step` et n'est pas concerné.
- `ctest -R "saturn|sh2"` : les neuf mêmes échecs qu'avant.
- Le prologue valait donc environ 11 % : les blocs générés (étape 2) ne peuvent
  plus gagner sur lui que ce qui reste (lecture de l'opcode et décodage).

## 16 décembre 2026 : arrêt du bus par DMA SCU et coût des DMA du DSP

- `bus_halt` : un test prévisible par instruction dans `step_body` (`sh2.c`) ; le
  vidage est hors ligne (`noinline`) et avance les périphériques d'évènement en
  évènement. Coût non mesurable.
- `dsp_dma` : les coûts s'ajoutent à `t0_until`, sans travail supplémentaire par
  cycle.
- Relevé, non traité : `bus_read32`/`bus_write32` du DSP
  (`runtime/saturn_scudsp.c`) passent octet par octet par
  `saturn_peek`/`saturn_poke` (4 à 8 appels par mot). Les remplacer demande de
  vérifier les effets de bord des registres écrits ; pas trivial.

## 16 décembre 2026 : ce que vaudrait l'étape 2 (blocs générés)

Relecture du plan après l'étape 1. Le générateur spécialise déjà chaque opcode
couvert (`native_sequential`, saut calculé) et la mesure donne 37,0 s contre
37,3 s interprété. Un bloc qui revérifie l'opcode lu et rattrape l'esclave après
chaque instruction ne retire que ce saut et le décodage : le profil situe
`fetch` à 5 %, qui reste nécessaire pour la vérification et le modèle de temps.
Gain attendu : proche de zéro (estimation, non mesurée). Le gain possible est à
l'étape 3 (temps replié par bloc, esclave retardé jusqu'au prochain accès
partagé), qui demande d'abord une preuve sur le temps de bus.

## 16 décembre 2026 : PGO du rejeu deepeel (NiGHTS)

Le chaînage ne profite pas à deepeel (il observe chaque pas), la PGO si :

    cmake "-DROM=<image.cue>" -DSATURN_TAS=<film.bk2> -DOUT=<dossier> -P cmake/pgo.cmake

(depuis le dépôt deepeel). Rejeu de 3 000 trames avec écriture DSY : 61,5 s avec
la construction ordinaire, 52,5 s avec la PGO (−15 %, une mesure par binaire),
WRAM échantillonnée identique. L'entraînement porte sur les 2 500 premières
trames.

## Audit du chemin par instruction (16 décembre 2026)

Mesures sur le rejeu deepeel de NiGHTS, 3 000 trames, sans LTO, temps utilisateur, deux passes, flux WRAM
identique dans tous les cas (référence : 66,16 et 66,37 s).

- Les diagnostics par instruction (`DEEPEEL_SAT_HISTF`, `ICOUNT`, `PCSPAN`, `INSTR`, `SLAVEDBG`) sont sortis
  du chemin chaud derrière un seul drapeau : 65,92 et 66,02 s. Le gain (−0,4 %) est de l'ordre du bruit ;
  gardé parce qu'il ne coûte rien.
- Table de décodage compactée de 12 à 4 octets par mot (768 Ko à 256 Ko) : 66,90 et 67,60 s. Aucun gain,
  **rejetée**.
- `perf annotate` de `step_inner` : le temps est réparti ; le reste du gain disponible sur ce rejeu vient de
  la PGO (−15 %), pas d'une ligne isolée.

## 18 décembre 2026 : profil du rejeu NiGHTS (1500 trames, `perf`, build-nolto)

`step_inner` 33,3 %, `sequential` 8,3 %, `slave_catch_up` 6,3 %, `saturn_devices_tick` 5,8 %,
`cache_read` 4,2 %, `fetch` 4,1 %, `read_bus` 3,7 %, `saturn_step_branch` 3,6 %, `write_bus` 3,4 %,
`cd_advance_events` 2,9 %, `block` 2,1 %, `cycles_to_event` 2,0 %, `saturn_cd_deadline` 1,6 %.
Profil plat : aucun point chaud isolé. Audit rapide de `saturn_devices_tick`, `cycles_to_event` et
`saturn_cd_deadline` (`runtime/saturn_devices.c`, `runtime/saturn_cd.c`) : `saturn_line_cycles` ne prend que deux
valeurs et est dans la même unité de compilation (les divisions par la ligne sont déjà factorisées par le
compilateur) ; `cycles_to_event` est un minimum de seuils sans boucle coûteuse. Rien de trivial à optimiser ;
le gain restant demande l'étape 3 (temps replié par bloc), voir plus haut.

## 21 décembre 2026 — Blocs SH-2 compilés par adresse

1. Lancer le lecteur avec `SATURN_BLOCK_PROFILE=/tmp/jeu.blocks` et quitter
   normalement. Le fichier est remplacé à chaque collecte. Le garder hors du
   dépôt car il contient des extraits de RAM du jeu.
2. Ajouter `--coverage /tmp/jeu.blocks` à la commande de génération
   `m0recomp --system saturn --target desktop`. Le profil par opcode reste
   facultatif et peut être fourni par un autre `--coverage`.
3. Recompiler le projet généré. Inspecter `runtime/saturn_blocks.inc`
   pour voir les opérations C émises. Avec `SATURN_NATIVE_STATS=1`, le
   compteur inclut les instructions exécutées par ces blocs et les
   spécialisations par opcode.

Format `saturn-blocks-v1` suivi de lignes hexadécimales minuscules de
48 caractères (8 pour le nombre de passages, 8 pour le PC et 32 pour
les 16 octets lus à cette adresse). La collecte échantillonne les entrées
de bloc du maître quand l'esclave est arrêté ou en attente. La table de
65 536 entrées sonde huit positions puis ignore la nouvelle entrée en cas
de saturation. Ce profil sert à sélectionner du code chaud, sans garantie
de couverture. Le générateur retient au plus 32 adresses, avec au moins
10 000 passages et un seizième du maximum (arrondi inférieur).

Les blocs arithmétiques regroupent trois à huit instructions. Une trace
conditionnelle traite aussi la reprise de boucle TST / BT / DT / BT.
Le contrôle des octets en RAM, du budget de pas, de l'attente de bus et
de la prochaine échéance précède toute mutation. Le chemin habituel
reste responsable des accès matériels et de la remise des interruptions.

Pour la boucle TST / BT / DT / BT / MOV.B @R2,R0 sur FTCSR, le C émis
revient directement au TST après la lecture. Les dix octets sont vérifiés
à l'entrée. Toute écriture en WRAM par le bus invalide le lien, même sur
une autre page. La validité expire à la sortie de boucle, avant tout
retour à l'hôte ou au HLE. Aucun pointeur de code ne survit à une
restauration d'état. Le profilage des entrées désactive ce raccourci.

Après une première lecture synchronisée, la boucle calcule en C le
nombre de tours complets qui précèdent la prochaine échéance. Le calcul
tient compte de l'alignement du fetch, de la parité du cycle, du compteur
DT, du budget de pas et du mixeur HLE. Le dernier MOV.B reste synchronisé.
Le statut courant est retesté car le timer peut déborder pendant le cycle
qui suit la lecture. Une IRQ masquée ne dispense pas de respecter cette
échéance. Le test saturn_traces couvre les deux alignements, le débordement
avec et sans IRQ et le remplacement de DT R3 par DT R4 via DMA.

## 26 décembre 2026 : port, aides mémoire et registres (audit T5 et T6)

Éclaireur Burning Rangers, 12 000 trames sans envoi d'images, `perf stat -e instructions:u` (observation de l'outil, état
final identique octet pour octet) :

| Version | Instructions hôte | Aiguillages | Binaire |
|---|---:|---:|---:|
| avant | 87,73 G | 108,8 M | 17,3 Mo |
| accès mémoire intégrés, sauts suivis dans `port_call` | 87,79 G | 105,0 M | 22,2 Mo |
| et registres SH-2 laissés dans le contexte | 81,79 G | 105,0 M | 14,4 Mo |

- Intégrer les accès mémoire ne gagne presque rien : les aides hors ligne coûtaient peu, les registres en locales
  coûtaient leur chargement et leur rangement à chaque entrée, sortie et appel.
- `port_call` ne retire que 3,5 % des aiguillages : la plupart suivent une fin de tranche, sans appelant C.
- Reste, hors de ce lot : `port_exec` (environ 100 instructions par aiguillage, dont la recherche d'une interruption
  masquée, T7) et les fins de tranche elles-mêmes (T1, T2).

## 27 décembre 2026 : synchronisation native (`SATURN_NATIVE_SYNC`, étapes 1 à 3 du vrai portage)

Option de construction (`-DSATURN_NATIVE_SYNC=ON` en CMake, variable `SATURN_NATIVE_SYNC` à la génération par
`m0recomp`) ; le mode par défaut, fidèle, est inchangé (C préprocessé identique, même état final de l'éclaireur).

1. Le traducteur marque les boucles d'attente (sans écriture, sans valeur portée d'un tour à l'autre hormis des
   compteurs) et les délais à décompte, et liste dans `port/port_waits.txt` les boucles qui attendent peut-être et ne sont
   pas reconnues. Burning Rangers : 75 attentes, 12 délais, 254 boucles non reconnues (surtout des recherches et des
   appels, rarement des attentes).
2. Aucun cycle compté dans le code traduit ; le temps avance aux attentes et aux accès aux périphériques (64 cycles par
   accès, plus le coût du bus). Soupape : une tête de boucle atteinte 4096 fois (`SATURN_VALVE`) sans attente ni accès
   termine la tranche (262 144 fois pour une boucle qui écrit) ; les déclenchements par adresse sont affichés avec
   `SATURN_PORT_STATS=1`. La soupape n'est pas dans la conception d'origine : elle garantit qu'une attente non reconnue
   avance.
3. Les transferts du SCU ne prennent plus de temps machine. La résolution des registres à adresse connue en appels
   directs n'est pas faite.

Éclaireur Burning Rangers, 4000 trames sans envoi d'images, `perf stat -e instructions:u` (observation de l'outil) :

| Mode | Instructions hôte | Aiguillages | Accès périphériques lus |
|---|---:|---:|---:|
| fidèle | 24,21 G | 24,8 M | 20,9 M |
| natif | 18,77 G | 16,1 M | 10,1 M |

Le travail comparé n'est pas identique : le jeu avance autrement dans le temps (2 383 déclenchements de la soupape). Le
logo, la cinématique et le titre s'affichent ; les images ne tombent pas aux mêmes trames et les sauvegardes et le son ne
sont pas comparés. À 16 cycles par accès, les délais de garde du lecteur CD expiraient et la cinématique manquait : ce
coût reste un réglage empirique. Restent les étapes 4 (fonctions C, registres en locales) et 5 (second SH-2 sur son fil).

## Régions coupées aux entrées signalées (27/12/2026)

La règle du 26/12 (pas de fusion à travers une adresse qu'un passage a signalée sans réponse) coupait aussi la suite
d'instructions contiguë. Avec un relevé complet de NiGHTS, presque chaque adresse finit signalée : 41 000 régions sur
51 600 ne tenaient qu'une instruction, et le répartiteur passait de 12 à 190 millions d'appels. La coupure ne porte plus
que sur les sauts (`saturn_port_cuts`).

4 300 trames d'une partie jouée, machine seule, instructions hôte, mêmes images aux trames 1500, 3000 et 4299 :

| Règle | Régions | Instructions |
|---|---|---|
| coupure partout (26/12) | 51 663 | 75,1 G |
| coupure sur les sauts seuls | 11 715 | 57,7 G |
| aucune coupure | 7 812 | 56,6 G |
| binaire du 27/12 (ancien émetteur) | 7 730 | 53,9 G |

Reste à expliquer : 4 à 7 % face à l'ancien binaire.

## Recul du 27/12 après les corrections de fidélité

Même partie et mêmes appuis, mêmes images aux trames 1500, 3000 et 4299.

| NiGHTS porté | Machine seule (instructions) | Avec rendu logiciel |
|---|---:|---:|
| avant les corrections SCSP, VDP2 et SH-2 esclave (`08c4f84d`) | 57,69 G | 295,0 G |
| après (`968b1d4d`) | 58,95 G (+2,2 %) | 304,4 G (+3,2 %) |
| binaire de référence du 27/12 | 53,9 G | — |

Le critère « pas plus coûteux que le binaire du 27/12 » n'est pas tenu : +9 %. La part de chaque correction n'est pas
mesurée. Film NiGHTS : mêmes scènes aux mêmes trames ; le temps de jeu diffère sur les trames isolées 41909, 42959 et
44561, rattrapées à la trame suivante (correction `ISEL`/`IMXL` du DSP son, conforme à ST-077, conservée).

Avec l'optimisation guidée par profil (entraînée sur la partie mesurée, rendu logiciel) : 55,46 G machine seule et
290,7 G avec rendu, images et film NiGHTS identiques au binaire sans profil. Reste +2,9 % sur la référence du 27/12.
L'entraînement porte sur la partie même qui est mesurée : le gain sur une autre partie peut être moindre.
