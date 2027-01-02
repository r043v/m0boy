# WonderSwan / WonderSwan Color : recompilation V30MZ

Le projet WonderSwan traduit maintenant le code V30MZ de la cartouche en
régions C (`ws_gen.c`), comme les modèles fidèles Saturn, NES, PC Engine et
Neo Geo Pocket. L'ancienne copie du décodeur par opcode (`WS_WIDE_DECODE`,
un décodeur compilé par opcode) n'est plus le chemin de vitesse : le runtime
garde l'interpréteur complet comme repli et comme oracle (`--interp`).

## Fichiers

- `recompiler/include/m0boy/cpu/x86.h`, `recompiler/src/cpu/x86/decoder.cpp` :
  décodeur x86 16 bits / V30MZ partagé (préfixes, ModRM, déplacements,
  immédiats, transferts relatifs et lointains, flot). Il ne dépend ni de la
  cartouche ni du bus ; le traducteur DOS pourra le réutiliser avec un autre
  émetteur de mémoire/temps.
- `recompiler/include/m0boy/ws_emitter.h`,
  `recompiler/src/system/wonderswan/emitter.cpp` : traducteur V30MZ → C
  (régions, entrées, aiguilleur, analyse de vivacité des drapeaux, attentes,
  comptage des cycles).
- `targets/wonderswan/runtime/ws_gen.h` : aide en ligne des régions
  (mémoire RAM directe, formules de drapeaux paresseuses, piles, division,
  boucles d'attente).
- `targets/wonderswan/runtime/ws_cpu.c` : l'interpréteur reste l'oracle ;
  sous `WS_NATIVE`, un aiguilleur entre dans une région si l'octet d'opcode
  traduit est encore celui de la cartouche, sinon il exécute une instruction
  par l'interpréteur. Les évènements (fin de ligne, UART, RTC) bornent le
  budget de chaque région ; les interruptions, HLT, `TF`, les ombres
  `STI`/`POPF`/`MOV SS` restent prises par le prologue de l'interpréteur.
- `targets/wonderswan/host/ws_gen_host.c` : harnais de bureau généré
  (sans SDL2), empreintes `run_hash` et `state_hash`, `--ppm`, `--ram-dump`,
  `--save-state`/`--load-state`, `--interp` sur le même binaire natif.
- `targets/wonderswan/platform/ws_pc.c` : fenêtre SDL2 ; options
  `--ram-dump`, `--save-state`/`--load-state`, affiche aussi `state_hash`.

## Modèle fidèle

- **Régions** : suites contiguës d'instructions traduites, découpées aux
  cibles de saut, appels et sorties ; un saut direct dans la même région est
  un `goto` C, un saut hors région passe par l'aiguilleur avec indication
  d'entrée. Une entrée est gardée par les premiers octets de l'instruction
  (comparaison sur 4 octets, masqués par la longueur) et par le mapping
  cartouche (`ws_rom_offset`).
- **Registres en variables C** : `ax_`, `cx_`, `dx_`, `bx_`, `sp_`, `bp_`,
  `si_`, `di_`, `cs_`, `ip_`, `ds_`, `es_`, `ss_`, `fl_`, chargés à l'entrée
  et réécrits à la sortie.
- **Drapeaux paresseux** : l'analyse arrière par bloc ne calcule que les
  bits CF/PF/AF/ZF/SF/OF vivants ; les formules sont celles de
  l'interpréteur (`ws_gen_flags_add`, `ws_gen_flags_logic`,
  `ws_gen_shift`, `ws_gen_decimal`, etc.). Un écrivain de drapeaux suivi
  d'un autre écrivain sans lecture voit son calcul supprimé.
- **Temps** : les blocs sont bornés à quelques cycles (≤ 32) ; à chaque tête
  de bloc/point de contrôle, si le budget jusqu'au prochain évènement est
  plus court que le pire cas du bloc, la région sort et l'interpréteur
  exécute les quelques instructions qui traversent l'évènement, à l'instant
  exact où il l'aurait fait. Aucune instruction d'un bloc ne franchit un
  évènement ; la région ne compte que `budget_`, et les cycles pas encore
  donnés à la machine valent `mark_ - budget_`. Ils sont versés par
  `ws_video_clock` à la sortie, avant tout accès aux ports et avant toute
  écriture dans une zone de RAM que le son lit (table d'onde, source du DMA
  sonore).
- **Attentes sautées** : les boucles reconnues (lecture d'un port ou d'une
  case mémoire fixe, test/comparaison, branchement arrière, sans écriture)
  avancent par `ws_gen_wait_skip` de tous les tours complets avant le
  prochain évènement ; un `JMP` sur lui-même avance par `ws_gen_spin` en
  conservant le dépassement exact de l'horloge. Le dernier tour reste à
  l'interpréteur, qui applique l'évènement et les interruptions.
- **Mémoire directe** : la RAM de travail ordinaire (`< WS_RAM_SIZE`) est lue
  et écrite directement (`ws->ram[...]`) ; BIOS, SRAM, cartouche et flash
  gardent `ws_read`/`ws_write`. Les observateurs (`instruction_sink`,
  `memory_*_sink`, `io_sink`) désactivent le natif pour laisser passer
  chaque accès.
- **Repli et oracle** : toute forme non traduite (chaînes `REP`, `HLT`,
  `BOUND`, code en RAM, entrée absente ou garde modifiée) est interprétée
  instruction par instruction. `m0recomp --system ws --interp` produit un
  projet sans `ws_gen.c` ; le harnais de bureau natif accepte aussi
  `--interp` pour basculer sur `ws_native = 0`. La remontée de couverture
  (`M0_COVERAGE=1`) signale les instructions interprétées dans le format
  `bank offset flags hits run` + `# rom OFFSET`.

## Formation des régions (2 janvier 2027)

Une région est une fonction C. L'unité est une suite d'instructions qui tombent l'une dans l'autre (une routine ou un
morceau). Les suites qui s'appellent ou se sautent sont réunies d'abord, un transfert dans une boucle pesant plus, puis
les petits groupes voisins partagent une fonction, sans dépasser 512 instructions. Un `CALL` proche et son `RET`
restent ainsi dans la même fonction, registres en locales, au lieu de passer deux fois par l'aiguilleur comme avec les
anciennes tranches d'adresses. Les appels et retours lointains passent toujours par l'aiguilleur : la banque n'est pas
prouvée à la traduction.

Mesure sur un jeu réel hors dépôt (Rockman & Forte, couverture du film TASVideos 3199M, 20 000 trames, sans LTO,
`--ws-port`) :

| | tranches d'adresses | régions par appels |
|---|---:|---:|
| Entrées de région | 7 329 245 | 5 404 059 (-26 %) |
| Instructions hôte | 35,42 milliards | 34,88 milliards (-1,5 %) |
| Temps (observations) | 2,90 à 3,09 s | 2,84 s |

Le gain est faible parce que ce jeu passe 60 % de son temps dans la vidéo, 7 % dans le son, 16 % dans le code traduit
et 10 % dans l'aiguillage. Les replis interprétés sont déjà négligeables (environ 6 instructions par trame, toutes sans
entrée). Essais écartés : des régions de 2 048 instructions sans tenir compte des appels ne changent pas le nombre
d'instructions ; 1 024 avec les appels donne -2,0 % pour une compilation plus longue. Exactitude : natif fidèle égal à
l'interpréteur (RAM, empreinte d'état, image) sur les 78 461 trames du film.

Les entrées par trame se décalent en `--ws-port` lorsque des trames en retard disparaissent.
Le banc de bureau peut désormais les servir aux écritures du port manette.

### Rejeu sur les accès manette (2 janvier 2027)

L’hôte instrumenté produit le relevé en mode fidèle, puis le portage l’utilise avec
le même fichier d’entrées (un masque hexadécimal par trame). Exemple pour le profil
Cygne de BizHawk 1.11.6, après résolution de la publication par TASVideos :

```sh
faithful/build/proof_host --legacy-cygne --input keys --frames 78461 --pad-record calendrier --pad-reads ref.bin --pad-ram ref.hash
fast/build/proof_host --legacy-cygne --input keys --frames 80000 --pad-replay calendrier --pad-reads port.bin --pad-ram port.hash
```

Le calendrier indique pour chaque accès après amorçage le sens, la trame (dès 1)
et le sélecteur. Les touches proviennent du film. Le profil BizHawk les mémorise
à l’écriture de `$B5`, même si la lecture a lieu à la trame suivante. Un sélecteur
ou un sens inattendu, un relevé tronqué ou un plafond de trames atteint avant la
fin du relevé font échouer le rejeu. La capture s’arrête au dernier accès consigné.
Le bloc natif peut poursuivre son exécution jusqu’au retour à l’hôte.

Au premier passage de `irq_shadow` à vrai, avant le traitement de l’interruption,
l’hôte insère une ligne `I trame CSIP masque actives`. La trame est le compteur
interne en décimal (dès 0). Les autres champs sont hexadécimaux. CSIP assemble
CS puis IP sur 16 bits chacun. Les requêtes actives valent `irq_pending & irq_enable`.
Les anciens relevés sans ligne I restent lisibles.

Au rejeu, si le portage est en retard à ce repère et qu’une requête est attendue,
il avance les périphériques par événements jusqu’à une requête active, la fin de la trame
indiquée ou 512 appels à `ws_gen_port_wait`. Il ne force aucune interruption.
L’adresse, le masque et les requêtes actives doivent alors concorder, sinon
l’hôte signale `pad IRQ` et échoue. La trame borne l’attente sans imposer
l’égalité des compteurs. Sans relevé, ce mécanisme reste inactif.

À chaque lecture, `--pad-reads` écrit l’octet lu et `--pad-ram` l’empreinte FNV-1a
64 bits de la RAM en petit-boutiste. Les comparer par `deepeel desync ingest`
avec `--raw wram:1` ou `--raw wram:8` et `--aligned --first 0`, puis `desync timeline`.
Pour la lecture d’indice i, `--pad-dump N fichier` avec N = i + 1 donne la RAM
complète (`--raw wram:65536` sur l’hôte couleur). Le plan WS/DOS de deepeel
consigne les résultats et les écarts restants.

## Mode `--ws-port`

Le défaut reste le **modèle fidèle** décrit ci-dessus, qui est aussi la
référence exacte. `--ws-port` est le [portage](../../RECOMPILATION-PORTAGE.fr.md) :
il vise la vitesse et un résultat juste à l'oreille et à l'œil, pas au cycle.

- **Aucun cycle compté.** Ni échéances aux têtes de bloc ni temps versé : le
  compilateur élimine les décomptes. Le temps avance d'une ligne (ou jusqu'au
  prochain évènement UART/RTC) à chaque attente reconnue, `JMP` sur soi
  compris ; les interruptions du jeu (HBlank, VBlank, timers) sont alors
  servies. La voix logicielle, le DMA sonore et les tables d'onde sont donc
  cadencés ligne par ligne par les évènements de la machine.
- **Budget de secours.** Les retours en arrière et les passages ordinaires
  par le répartiteur dépensent un budget de 4096 unités (`WS_GEN_FUEL`).
  Son épuisement force une attente pour faire progresser les périphériques.
  Chaque attente du portage et chaque période de sommeil effectif en `HLT`
  renouvelle ce budget. Une boucle sans attente reconnue reste bornée entre
  deux avances du temps.
- **Raccourcis.** Ports constants en accès directs, mêmes régions et retours
  locaux de `CALL` que le fidèle. `MOVS` et `STOS` se traduisent en C avec
  ou sans `REP`. Sans répétition, un repli ordinaire faute d'entrée native
  exécute aussi le transfert sans avancer la vidéo. Le pas à pas, les
  observateurs et les instructions sous protection d'interruption gardent
  le temps de l'interpréteur.

**Ce que le portage ne rend pas.** L'instant d'une écriture à l'intérieur
d'une ligne ; les trames en retard du jeu d'origine (le calcul ne prend pas de
temps) ; l'amorçage, instantané, qui décale la phase des voix ; une boucle de
délai calibrée en instructions (un son échantillonné cadencé ainsi, sans
timer, serait faux : garder le fidèle) ; deux écrivains d'une même voix dont
l'ordre dépend du cycle (DMA sonore et IRQ sur la voix 2 : le spectre du
haut-parleur de la fixture couleur tombe à 0,78 de similarité).

| `bench_platforms.py`, instructions hôte par instruction invitée | avant le 28 décembre | portage au cycle | portage actuel |
|---|---:|---:|---:|
| `ws` (fidèle) | 44,50 | 47,32 | 47,30 |
| `ws_port` | 75,78 | 47,32 | 26,44 |

Le banc n'a presque pas d'entrées-sorties ni d'attentes : il mesure le code
traduit seul.

**Écritures en RAM lues par le son.** Une région versait ses cycles à sa
sortie : une table d'onde ou un tampon de DMA sonore réécrit par le programme
agissait sur des échantillons antérieurs à l'écriture. La fixture sonore le
montre (`deepeel desync`, bloc son, trame 5, natif fidèle contre
interpréteur).

Le décodeur x86 séparé et les formules sans dépendance à la WonderSwan
gardent aussi cette porte ouverte pour la cible DOS.

## Vérification

- `ctest --test-dir build --output-on-failure -R wonderswan_end_to_end` :
  la cartouche synthétique `tests/ws_fixture.py` (sans ROM) couvre les
  groupes d'instructions V30MZ, drapeaux, pile, appels, interruptions
  logicielles, faute de division, chaînes, ports, IRQ VBlank avec
  acquittement, boucle d'attente et écran qui évolue. Les projets natif,
  `--interp` et sans profil doivent imprimer le même `run_hash` et le même
  `state_hash`, la même image PPM et le même vidage RAM ; le même binaire
  natif avec `--interp` aussi. La boucle d'attente doit réduire fortement le
  nombre d'étapes du harnais. La variante couleur est vérifiée de la même
  façon, le mode `--ws-port` doit donner la même image (et la même RAM sur la
  fixture qui finit en attente), et la fenêtre SDL2 est lancée si SDL2 est présent. Son son est jugé par
  `deepeel desync audible` dans la preuve `ws_recomp_proof` de deepeel.
- La variante d'attente (`fixture(halt=True)`, mono et couleur) dort en `HLT`,
  réveillée par le VBlank et par le timer VBlank, et lance un DMA général à
  chaque réveil en couleur. Sur 20 trames, le portage rend la même image que le
  natif fidèle et le même nombre d'IRQ du timer ; le compte de réveils diffère
  au plus de un (constant de 5 à 160 trames : l'amorçage du portage ne coûte
  aucun cycle). Un état sauvé à la trame 10, en pleine attente, puis rechargé,
  rend les mêmes empreintes que l'exécution d'une traite.
- La variante sonore de la fixture (`fixture(av=True)`) joue une voix
  logicielle au timer HBlank, réécrit des tables d'onde en cours de lecture
  et, en couleur, utilise le DMA sonore et l'Hyper Voice.
- Les tests C existants (`wonderswan_cpu`, `_color`, `_mapper`, `_uart`,
  `_rtc`) passent inchangés.
- Mesure hôte sur fixture synthétique dédiée avec le code courant (`memscan/tests/bench_platforms.py`,
  `perf stat -e instructions:u`) : cartouche V30MZ synthétique (HLT VBlank + boucle de
  9 instructions avec lecture/écriture RAM et CALL/RET), deux charges K=64/128, 20 trames,
  coût fixe de trame et attente VBlank annulés par différence. Le relevé du 27 décembre 2026
  donne **134,22** instructions hôte par instruction invitée pour le code traduit et
  **287,24** pour l'interpréteur du même projet (observations d'outil, pas mesures
  matérielles).

## Ce que mesuraient les anciens chiffres (relevé du 27 décembre 2026)

L'ancien rapport de 259 à 20,3 instructions par pas (27 648 442 → 2 166 963 sur la fixture de
10 trames, 106 734 pas) venait d'une fixture qui finit sur `jmp $` : sur 10 trames, presque
tous les pas sont cette attente, que la version native saute. Il ne mesure pas la traduction
et ne doit pas être présenté comme un coût par instruction traduite. L'ancien chiffre « boucle
de calcul sans attente » (41 natif / 301 interpréteur) venait d'une autre fixture et est
remplacé par la mesure ci-dessus.

Les observations sur jeu restent des observations de jeu, pas des mesures de traduction :
Rockman & Forte, 1800 trames, total 9,9 contre 12,2 milliards d'instructions hôte (rapport
1,24), et part processeur estimée par `perf record` environ 0,8 contre 2,5 (rapport environ 3).
Sur ce jeu, l'affichage fait environ 90 % du coût natif (`palette_pixel`, `tile_pixel`,
`capture_line`) : c'est le levier suivant.

## Correctif et mesures du 28 décembre 2026

**Correctif.** Le code traduit évaluait `JBE`/`JA` comme « CF et ZF » au lieu de « CF ou ZF » : les deux jeux
essayés (Rockman & Forte, Ganso Jajamaru-kun, 1800 trames) donnaient d'autres `run_hash` et `state_hash` que
`--interp`. Ils sont identiques depuis le correctif. `tests/test_ws_random.py` (ctest `wonderswan_random`) compare
natif et interpréteur sur des cartouches aléatoires, avec une couverture complète puis trouée.

**Blocs et retours.** La couverture deepeel nomme chaque instruction exécutée comme entrée : chacune portait un test
de budget et gardait tous les drapeaux vivants. Les blocs commencent désormais aux cibles de saut de la région et
après les transferts ; les autres entrées passent par un talon qui vérifie le reste du bloc. Un `RET` proche vers un
site d'appel de la région reste en C. Un décalage de compte nul conserve les drapeaux.

| Mesure | Avant | Après |
| --- | ---: | ---: |
| `bench_ws`, instructions hôte par instruction invitée | 100,65 (interpréteur 287) | 44,44 (interpréteur 271) |
| Rockman & Forte, 1800 trames, à correctif égal | 6,10 G | 6,18 G |
| Ganso Jajamaru-kun, 1800 trames, à correctif égal | 4,35 G | 4,35 G |

Le gain est celui du code de calcul : sur ces deux jeux l'affichage fait plus de 80 % du coût et le total ne bouge
pas (+1 % sur le premier).

**Rendu logiciel.** Les octets de plan sont étalés par une multiplication (hôtes 64 bits) et, avec SSSE3, une rangée
de tuile d'un plan ou d'un sprite non rogné est composée d'un coup. Mêmes points (`wonderswan_vulkan`, 15 006 trames
aléatoires, empreintes des deux jeux).

| Mesure | Avant | Après |
| --- | ---: | ---: |
| `ws_video_bench soft`, couleur 4 bpp, instructions par trame (lignes jetées déduites) | 1 453 000 | 1 108 000 (-24 %) |
| `ws_video_bench soft`, mono | 3 079 000 | 1 361 000 (-56 %) |
| Rockman & Forte, 1800 trames : instructions / cycles | 6,18 G / 1,52 G | 3,85 G / 0,98 G |
| Ganso Jajamaru-kun, 1800 trames : instructions / cycles | 4,35 G / 1,07 G | 2,39 G / 0,56 G |

La décision sur Vulkan ([VULKAN.fr.md](VULKAN.fr.md)) ne change pas : le logiciel reste le défaut, et l'écart qui le
séparait de la capture seule se réduit encore. Observations de l'outil sur un x86-64-v3 (projets générés, options par
défaut ; bancs compilés par clang sans LTO), pas des mesures de matériel.

## Preuve de bout en bout et deux correctifs (28 décembre 2026)

**Saut d'attente faux (fidèle et portage).** Une interruption prise entre la lecture d'une boucle d'attente et son
branchement rend la main au natif sur le branchement, avec les anciens drapeaux : il sautait alors des tours sans avoir
relu la cellule. Le saut n'est plus fait que si le corps de la boucle vient d'être exécuté dans la même région. Sur la
fixture sonore, le natif « fidèle » divergeait de l'interpréteur à la trame 3 (un coup d'horloge), sans effet sur
l'image ni la RAM. `test_ws_e2e.py` rejoue désormais les variantes sonores mono et couleur.

**`state_hash` non reproductible d'un hôte à l'autre.** L'empreinte couvre les octets de bourrage de `Ws` ;
`ws_boot_model` et `ws_attach_flash` recopiaient des structures entières, donc le contenu de la pile de l'appelant.
Les champs sont affectés un à un (`ws_cpu_test` vérifie deux empreintes avec une pile empoisonnée).

**Instrumentation du banc de bureau** (`WS_INSTRUMENT`, absente des jeux) : `--trace f.drp` (une capture par trame,
ou par ligne avec `--trace-lines` : RAM, image, son, interruptions et écritures de ports, registres, état nommé champ
par champ dans `f.drp.fields`), à passer à `deepeel desync ingest` ; `--sync-log f` (horloge et PC à chaque point
observable) pour `deepeel desync syncpoints interp.sync natif.sync` ; `--stats` (régions entrées, attentes, pas
interprétés par motif).


## Éclaireur (`deepeel scout-run`)

Sous `M0_SCOUT_FD` / `M0_TRAIN_STATES` (`m0_train.h`), le programme PC ne crée pas de fenêtre : il reprend les
instantanés de l'exploration avec des boutons aléatoires (`select` porte la croix sur le pavé X), rend le code
interprété et des états (la structure machine seule, sans SRAM) et ne touche pas au fichier `.sram`. `--load-state`
accepte aussi un instantané sans SRAM.
