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
  évènement ; le temps est cumulé dans `cyc_` et reversé par
  `ws_video_clock` à la sortie ou avant tout accès aux ports.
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

## Modèle fidèle et début du portage natif

Le défaut reste le **modèle fidèle** décrit ci-dessus : il conserve l'horloge,
les évènements ligne par ligne et les interruptions de l'interpréteur au bit
près. L'option `--ws-port` produit un projet en mode portage :
les régions traduites ne comptent plus les cycles (`budget_`/`cyc_` muets),
les boucles d'attente reconnues deviennent un appel explicite
`ws_gen_port_wait` qui avance jusqu'au prochain évènement et rend la main à
l'aiguilleur pour prendre les interruptions, et les accès aux ports constants
restent dans la région au lieu d'en sortir à chaque fois. Le relevé
`ws_waits.txt` liste les attentes reconnues (2 sur la fixture : une boucle
d'attente et un `JMP` sur lui-même). L'image de la fixture aux mêmes trames
reste identique ; l'état interne (horloge, pile morte) n'est plus garanti
identique, comme le prévoit le portage.

**Suite du portage (27 décembre 2026, toujours sous `--ws-port`)** :

- **Étape 3 — registres à adresse connue en appels natifs, DMA compris** :
  pour un port constant (`E4-E7`), le code généré appelle
  `ws_gen_port_in_const`/`ws_gen_port_out_const` (en ligne, `always_inline`) ;
  les accès connus vont directement aux champs ou aux fonctions du
  périphérique : affichage `0x00-0x3F`, audio `0x80-0x9E` et couleur
  `0x4A-0x52`/`0x64-0x6B`, EEPROM interne/cartouche `0xBA-0xBE`/`0xC4-0xC8`,
  timers/recharges `0xA4-0xAB`, contrôle système/IRQ/clavier/NMI
  `0xA0/0xA2/0xB0-0xB7`, mapper/bancs `0xC0-0xC3/0xD1/0xD3/0xD5` via
  `ws_map_linear`/`ws_map_bank`, RTC/UART, et DMA couleur `0x40-0x48` via
  `ws_dma_read`/`ws_dma_write` (drain immédiat sous bizhawk_timing). Les ports
  dynamiques `DX` (`EC-EF`) gardent `ws_gen_in`/`ws_gen_out` ; les
  observateurs forcent toujours l'interpréteur. `ws.c` expose désormais
  `ws_map_linear`, `ws_map_bank`, `ws_dma_read`, `ws_dma_write`.
- **Étape 4 — fonctions, registres en locales, appels directs** : chaque
  cible statique d'un `CALL` (`E8`) traduit commence une région propre
  (fonction C) et le `CALL` devient un appel C direct
  (`r_<région>(ws, budget_, entrée, sink, context)`) après avoir poussé
  l'adresse de retour et recopié les locales dans `Ws` ; la cible s'exécute
  avec ses propres locales et rend la main aux locales de l'appelant par
  `Ws`. Les appels/transferts indirects (`FF /2,/3,/4,/5`, lointains, `RET`)
  restent seuls dans l'aiguilleur. Les sauts directs hors région gardent
  l'indication d'entrée de l'aiguilleur (le `goto` C dans la même région).
  Le relevé de port compte 48 régions/fonctions et 70 entrées sur la fixture
  après cette séparation ; l'image PPM aux 10 trames reste identique.
- **Étape 5 — processeur secondaire sur son fil** : **sans objet** sur
  WonderSwan, qui n'a qu'un seul V30MZ (le son et l'affichage sont des
  périphériques, pas des processeurs programmables) ; rien à synchroniser
  par drapeaux. Cette limite est une propriété matérielle, pas un manque
  d'implémentation.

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
  façon, le mode `--ws-port` compare aussi son image, et la fenêtre SDL2 est
  lancée si SDL2 est présent.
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

