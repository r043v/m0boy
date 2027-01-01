# Plan — base commune de reconnaissance de motifs

**Contexte permanent.** Lire ce fichier avant de toucher à un détecteur de motif (attente, temporisation, copie,
remplissage) dans un recompilateur ou un runtime de m0boy, et le mettre à jour avec le changement.

## 0. Règles de conduite

- **Une étape à la fois.** Une étape = une case de la section 7. À la fin de chaque étape, même partielle ou bloquée :
  mettre à jour l'état (section 8) et le journal (section 9), de sorte que la session puisse être vidée à tout moment
  et que la suivante reprenne avec ce seul fichier.
- **Plan tenu à jour.** Une découverte qui contredit le plan corrige le plan avant le code. L'état et la « prochaine
  action » doivent toujours être vérifiables par une commande.
- **Commit et push à chaque avancée majeure** (étape finie, cible migrée, divergence comprise), avec la
  documentation dans le même commit. Seulement les fichiers de l'étape, jamais de ROM ni de sortie de jeu.
- **Tests de l'étape seulement** (section 6) ; la suite complète à la fin d'un lot de migration.
- Toute divergence se traque avec `deepeel desync`, et ce que la traque fait à la main doit ensuite entrer dans desync.
- **Décision de l'utilisateur (31/12/2026) : pas de pause** (la pause ne vaut que pour GPT). Priorité à ce qui
  s'implémente vite ; vérifications ciblées de quelques minutes, pas de suite longue entre deux étapes.

## 1. Problème et but

Chaque recompilateur a ses propres détecteurs. Une amélioration faite pour une console ne profite pas aux autres, et
chaque copie a ses trous : le cœur SM83 reconnaît les temporisations à compteur 8 et 16 bits, le 6502 NES ne
reconnaît que l'attente sur `$2002`, le 68000 cinq instructions sur adresse absolue.

**But : qu'un motif écrit une fois serve à toutes les plateformes qui savent le justifier.** Migrer à comportement
égal n'est que le moyen ; chaque cible migrée est suivie d'une étape de gain (section 7).

Hors champ : les raccourcis de compatibilité qui reproduisent un émulateur de référence (le `CPUShutdown` de snes9x),
les HLE de BIOS, les instructions de bloc (section 3.4), PICO-8 (du Lua, pas de boucle machine).

## 2. Inventaire de départ (relevé le 31/12/2026)

| Cible | Où (`recompiler/src/`) | Reconnaît | Effet |
|---|---|---|---|
| GB, GBC | `codegen/meta_emitter.cpp` `detect_spin_loops`, `spin_effects` | attente avec sorties ; temporisation à compteur DEC 8/16 bits ; au plus une lecture qui varie avec le temps ; rien d'autre porté d'un tour à l'autre | tours comptés d'un coup (mode non précis) |
| Z80 (SG, SMS, GG, MSX, NGP son, MD son) | `cpu/z80/translate.cpp` `detect_port_waits`, `poll_skip` | attente sur `IN` ou RAM surveillée ; `BIT`/`CP (HL)` + `JR` ; boucle courte sans écriture par pointeur ; les boucles sur registres seuls sont des temporisations (`delay_cycles`) | portage : saut à l'évènement suivant ; la temporisation garde sa durée |
| NES | `system/nes/emitter.cpp` `detect_waits` | branche arrière, lecture et test seulement, doit lire `$2002` ; `JMP` sur soi | portage |
| PC Engine | `system/pce/emitter.cpp` `detect_waits`, `poll_head`, `poll_bytes` ; repris à l'exécution dans `targets/pce/runtime/huc6280.c` | lecture zp/abs sans écriture ; `JMP` sur soi | portage |
| SNES | `system/snes/emitter.cpp` `port_wait_loop` puis remplacement par expression régulière ; `spx_emitter.cpp` (SPC700, `s9x_idle_skip`) | lecture et test seulement | `SNES_PORT_WAIT()` |
| WonderSwan | `system/wonderswan/emitter.cpp` `detect_wait_loops` | liste d'opcodes x86 idempotents (conditions redondantes et contradictoires sur `08-0B` et `20-23`, à éclaircir) | période comptée |
| DOS | `system/dos/emitter.cpp` `detect_waits`, `emit_wait_skip` | corps sans effet ; l'égalité des registres entre deux tours est vérifiée à l'exécution | tours sautés dans le bloc audio |
| 68000 (MD, Neo Geo, son Saturn) | `targets/m68k/runtime/m68k_time.h` `m68k_idle_loop`, `m68k_wait.h` `m68k_wait_decode` ; options dans `cpu/m68k/emitter.cpp` | `TST`, `BTST #n`, `CMPI` sur adresse absolue, sorties au milieu ; compteurs `ADDQ` et `CLR` à l'exécution | tours comptés, deux tours de marge |
| NGP (TLCS-900) | `system/ngp/emitter.cpp`, `ngp_rt_idle` | décidé à l'exécution sur les sauts arrière | retour à la boucle de trame |
| Saturn (SH-2) | `saturn_port.h` `idle_loop`, `delay_loop`, `wait_loop`, `wait_loops` | **graphe de blocs** (jusqu'à 32), temporisations, flot de données sur les registres, catégorie selon le registre matériel lu ; boucles « qui peuvent attendre » | attente jusqu'à un évènement extérieur ; inventaire `port_waits.txt` |
| GBA | `system/gba_aot.cpp` `thumb_poll`, `arm_poll` | boucle de lecture ARM/Thumb, invariante ou itérée | évènement suivant, ou boucle en C avec soupape |
| GP32 | `system/gp32_aot.cpp` `poll_loop`, `paired_poll` | lecture simple ou double, sortie conditionnelle possible | évènement ou itération, soupape à 4096 tours |
| M0+ | `system/m0plus/generator.cpp` | `ldr ; cmp #n ; bcond` ; et toute boucle d'au plus 40 octets sans écriture | `idle_spin`, `loop_spin` |
| Vectrex (6809) | `system/vectrex/emitter.cpp` | lecture possible de l'IFR du VIA ; comparaison des registres à l'exécution | tours sautés |
| SG-1000 | `system/sg1000/emitter.cpp` `polled_ram` | fournit seulement la zone RAM surveillée au Z80 | — |

Déjà commun, en aval seulement : `targets/common/runtime/m0_idle.h` (compte des tours), `m0_divide`. (`m0_copy.h`
copie des blocs de taille fixe, ce n'est pas un motif.)

Copies et remplissages : les **instructions de bloc** sont déjà traitées (`LDIR`/`LDDR`/`OTIR` en boucles C hors mode
précis, `TII` et famille, `REP`). Aucune reconnaissance d'une boucle **écrite en logiciel** n'a été trouvée (mots-clés,
à confirmer en E0).

### 2.1 Reconnaissances à l'exécution (en C, hors recompilateur)

L'interpréteur et le code généré doivent s'accorder : un raccourci changé d'un seul côté casse la comparaison avec
`--interp`.

| Où (`targets/`) | Quoi |
|---|---|
| `meta/runtime/gbl_core.c`, `gbl_cpu.c`, `gbl_core_asm.S` | `gbl_spin`, `gbl_spin_kind` ; temporisation `DEC A ; JR NZ` (`gbl_spin_n`) ; désactivées en couverture et en trace |
| `common/runtime/z80_region.h`, `sg1000/runtime/z80_fast.h` | `SG_IDLE` (saut sur soi) ; `z80_idle` : `HALT`, `DJNZ $`, attentes courtes |
| `pce/runtime/huc6280.c` | `BBR`/`BBS` sur soi ; `LDA`/`CMP` + `BEQ`/`BNE` sur mémoire ; `JMP`/`BRA` sur soi |
| `nes/runtime/6502.c` | portage : avance ligne par ligne jusqu'à un changement de `$2002` ou une interruption |
| `ngp/runtime/ngp.c` | `idle_scan` (boucle fermée par `JR`, RAM de travail), un tour vérifié, minuteries et Z80 entrelacés |
| `m68k/runtime/m68k_wait.h`, `m68k_interp.h` | décodage à l'exécution partagé par l'interpréteur et le code généré |
| `saturn/runtime/sh2.c` | `wait_loop`, dont dépend aussi le code généré (`saturn_blocks.h`) |
| `dos/runtime/dos_x86.c` | détecteur dynamique complet (bus intercepté, mémoire des boucles qui travaillent) |
| `snes/runtime/snes_cpu.c`, `snes_smp.c` | compatibilité snes9x : hors champ |

L'analyseur est en C++ dans le recompilateur : **il ne remplace pas ces reconnaissances**. Côté exécution, le commun
se limite au compte des tours et à la règle d'horizon ; chaque décodeur reste celui de son CPU. Pour chacune, E0 décide
« table produite à la génération et lue par le runtime », « petit cœur C partagé » ou « reste dynamique ».
`tools/meta-compiler/` lance `m0recomp` et ne contient pas de détecteur.

## 3. Cible

**Règle directrice.** La base commune rassemble les motifs **génériques**. Chaque plateforme **l'inclut** et **garde
toujours ses motifs propres** (matériel, BIOS, idiomes du CPU ou des jeux de la console). La base n'a pas vocation à
les absorber, et un motif propre n'est pas un défaut à résorber.

- Est générique : un motif qui se décrit sans nommer une console et sert, ou peut servir, à au moins deux.
- Est propre : tout le reste. Il vit dans le dossier de sa plateforme.
- La plateforme compose : motifs communs plus les siens, les siens essayés d'abord ; ils peuvent préciser ou refuser un
  motif commun (effet de bord, registre particulier).
- Un motif propre qui se révèle utile à une deuxième plateforme monte dans la base, avec ses tests.

**Tout n'est pas générique.** La forme d'une boucle l'est ; la nature d'une adresse, le prochain évènement, le coût
en cycles, les effets d'une lecture et le code émis ne le sont pas.

Pièces : l'analyse dans `recompiler/src/patterns/`, le peu de commun à l'exécution dans `targets/common/runtime/`.

### 3.0 API haut niveau

L'analyseur dit ce que fait la boucle, la plateforme dit ce qu'elle en fait. Esquisse, à fixer en E1 :

```cpp
struct PlatformPatterns {                                 // recompiler, one per platform
    virtual Nature nature(const MemAccess&) const = 0;    // unknown: no proved shortcut
    virtual Verdict own(const Loop&) const { return pass(); }            // tried first
    virtual bool accept(const Motif&) const { return true; }             // veto
    virtual std::string lower(const Motif&) const = 0;    // empty: keep the translated code
};
```

`Verdict` a trois valeurs, jamais confondues : `pass` (pas mon motif, l'analyseur commun essaie), `take(motif)`,
`refuse(raison)` (définitif : aucun motif commun ne s'applique).

L'émission reste à la plateforme : elle seule connaît ses noms de registres, ses compteurs de cycles, sa façon de
quitter une région. La base peut fournir des aides (compte des tours, mise à jour des compteurs portés), pas un appel
unique du type `m0_wait()` qui cacherait ces différences.

### 3.1 Description neutre d'une instruction

Chaque décodeur fournit, par instruction, sans dépendance à sa console :

```cpp
struct PatternIns {
    uint32_t at, next, target;            // keys of the translator, not bus addresses
    Flow flow;                            // seq, jump, cond, call, ret, stop, other
    uint64_t reg_read, reg_write;         // registers and flags, one bit per part written alone (x86 AH/AL), per ISA
    Alu alu; uint8_t dst, src; int32_t imm; // copy, add, sub, and, cmp, bit, shift, other; on which register
    Cond cond;                            // of a branch: flag and sense, or decrement-and-branch
    MemAccess mem[2];                     // read/write, width, address (constant or register form), nature
    // a block instruction (REP, LDIR, TII, MOVEM) lists more through `effect`
    uint16_t cycles, cycles_taken;        // port mode uses them for delays only
    Effect effect;                        // none, interrupt mask, port I/O, bank switch, stack, unknown
};
```

`MemAccess.nature` : `rom`, `ram`, `device_stable` (ne change qu'à un évènement), `device_timed` (varie avec le temps),
`device_effect` (la lecture agit), `runtime`, `unknown`. La nature vient de l'adaptateur de la machine, pas du décodeur
CPU.

`runtime` : l'adresse passe par un registre (`(HL)`, `@Rn`, `[r0]`, `(A0)`). Le motif est accepté **sous garde** : le
code généré demande la nature de l'adresse à l'entrée de la boucle (comme `gbl_spin_kind`), et le registre d'adresse
ne doit pas changer dans la boucle. Sans cela, les attentes SM83, SH-2 et ARM actuelles seraient perdues.

Les masques seuls ne distinguent pas une décrémentation d'une autre écriture du même registre : `alu`, l'opérande
et `cond` sont ce qui prouve un compteur, son pas et sa fin.

**Ce qui n'est pas décrit est `unknown`, et `unknown` interdit tout raccourci prouvé** (la soupape de portage reste
possible, voir `may_wait`).

### 3.2 Un seul analyseur de boucles

`recompiler/src/patterns/`, avec un point d'extension par plateforme : à partir des `PatternIns`, il construit le **graphe des blocs** de chaque boucle (arêtes
arrière ; branches internes et sorties admises, comme sur Saturn ; taille bornée) et calcule par flot de données ce qui
est porté d'un tour à l'autre. Limites à écrire et à compter : boucle à cheval sur deux régions de traduction (coupées
à 128 instructions sur certaines cibles) ou sur un changement de banque. Il rend un motif :

| Motif | Condition | Paramètres |
|---|---|---|
| `wait_forever` | saut sur soi | — |
| `wait_event` | rien de porté, aucune écriture, lectures `ram`/`device_stable` | lectures surveillées |
| `wait_timed` | idem avec une seule lecture `device_timed` | lecture, position dans le tour |
| `delay` | un compteur seul porté, sans lecture variable | compteur, largeur, pas |
| `wait_counted` | `wait_event` avec des compteurs que rien d'autre ne lit | compteurs |
| `fill` | boucle logicielle : écriture à pointeur qui avance, valeur invariante, compteur | destination, longueur, largeur |
| `copy` | lecture puis écriture, deux pointeurs, compteur | source, destination, longueur, sens |
| `may_wait` | **portage seulement**, pas une preuve : boucle courte sans écriture par pointeur, appels et écritures à adresse fixe tolérés (`port_spin` du Z80, `unknown` de Saturn, soupape GP32) | soupape |

Deux preuves à écrire dans l'analyseur, avec leurs tests :

- `delay` : le nombre de tours se calcule dans la largeur du registre (débordement, compteur initial nul qui vaut
  256 ou 65536, pas différent de 1 qui ne tombe jamais sur zéro, conditions signées) ; sinon refus ;
- `wait_timed` : il faut un horizon pendant lequel la valeur est prouvée stable. Sans lui, une valeur passagère
  serait manquée : les lectures intermédiaires sont conservées (refus).

Il dit aussi **pourquoi** il refuse (comme `wait_loop` sur Saturn), pour le rapport.

### 3.3 Règles des raccourcis

- `wait_*` : tours entiers jusqu'à l'évènement suivant (`m0_idle.h`) ; la machine fournit l'horizon et la valeur
  stable. L'horizon compte les interruptions armées, les minuteries et l'autre processeur, pas seulement la vidéo ;
- `delay` : **la temporisation garde sa durée**, dans les deux modes qui raccourcissent (cycles et compteur d'un coup,
  bornés par l'horizon) ;
- tout raccourci rend l'état architectural (registres, drapeaux, adresse de reprise, compteurs portés) correct à
  chaque point où l'on peut en sortir, y compris une interruption prise au milieu de la boucle ; le « dernier tour »
  ne suffit pas pour elle ;
- `fill`, `copy` : boucle C native si la destination est entièrement de la RAM inscriptible (jamais de la ROM, où
  une écriture commande souvent un mapper) et la source `ram`/`rom`, sans alias physique (miroirs compris), sans recouvrement ni
  franchissement de banque, et sans interruption à prendre avant la fin ; les écritures gardent leur effet sur le
  code traduit (invalidation de la RAM exécutée) ; sinon l'exécution normale ;
- le dernier tour reste exécuté instruction par instruction : le raccourci ne met à jour que ce qui est porté d'un
  tour à l'autre, et les drapeaux de sortie viennent de ce dernier tour ;
- un raccourci est **coupé** dans les constructions de couverture, de trace et de profil (règle actuelle du SM83 et
  du Z80) : elles doivent voir chaque tour.

Contraintes des cibles embarquées : aucune division (M0+), RAM et flash dans le rapport du firmware, versions
assembleur comparées à la version C.

### 3.4 Ce qui n'est pas un motif

Une instruction de bloc (`LDIR`, `TII`, `REP`, `MOVEM`) se traduit par l'émetteur du CPU ; la partager relève du CPU,
pas de l'analyseur de boucles.

## 4. Ce qui reste propre à chaque machine

L'adaptateur de la machine répond : nature d'une adresse, prochain évènement, banques, et pièges :

- banques : une adresse logique stable ne l'est pas forcément physiquement ; le contexte de mapping fait partie des
  gardes, et un changement de banque les invalide ;
- Z80 et SM83 : une interruption n'est prise qu'après l'instruction qui suit `EI` ; `HALT` et le bug HALT du SM83 ;
- NES : la lecture de `$2002` efface le drapeau ; DMA OAM ; sprite 0 à l'intérieur d'une ligne ;
- SNES : lectures qui acquittent (`$4210`, `$4211`) ; HDMA ; dialogue avec le SPC700 ;
- 68000 : états d'attente du bus ; arbitrage Z80 ;
- x86 : segments, préfixes, `REP` déjà natif ;
- SH-2 : créneau de retard, cache, second SH-2 qui écrit pendant l'attente ;
- tous : DMA ou second CPU écrivant la mémoire surveillée → nature `device_timed`, ou refus ;
- code en RAM (Z80 `ram_code.cpp`, programmes RAM 68000) : l'analyse vaut pour les octets vus ; la garde existante
  sur le contenu doit couvrir **tout le corps** de la boucle.

Si l'adaptateur ne sait pas répondre, pas de raccourci.

## 5. Modes

Trois comportements existent aujourd'hui :

- **Fidèle** (`--meta-precise`, interpréteur de référence) : les détecteurs statiques SM83 sont **désactivés**
  (`if (!opt_.precise) detect_spin_loops()`). Activer un raccourci ici demande les mêmes empreintes avec et sans ;
  ce n'est pas un objectif de la migration.
- **Cycles comptés, non précis** (défaut GB, MD sans `--md-port`, etc.) : les raccourcis rendent les cycles des tours
  sautés.
- **Portage** (`--port` et variantes) : aucun comptage de cycles (`memscan docs/RECOMPILATION-PORTAGE.fr.md`), une
  attente va à l'évènement suivant ; les temporisations font exception. Une boucle non reconnue ne doit jamais tourner
  sans fin : soupape conservée.

La soupape de portage (`m0::port_spin`, 1024 tours d'un saut arrière non reconnu) est **indépendante des motifs** :
couper un motif pour diagnostiquer ne doit jamais bloquer le jeu.

La migration **ne change le comportement d'aucun mode** ; un gain de reconnaissance est une étape séparée, mesurée.

## 6. Preuves exigées

Quatre configurations comparées pour chaque cible migrée :

| Configuration | Ce qu'elle prouve |
|---|---|
| ancien détecteur | référence de migration |
| nouveau détecteur sans gain | équivalence stricte |
| raccourcis coupés, soupape active | contrôle indépendant de fidélité |
| nouveau détecteur avec gain | bénéfice, validé |

Le relevé porte : CPU, contexte de banque, adresse, cible, type, origine (commun ou plateforme), décision, raison, et
à l'exécution le nombre d'activations et de tours économisés. Un motif reconnu n'est ni un raccourci exécuté ni un
gain : les trois se comptent séparément.

Par cible migrée, avec les ROMs de fixtures et les bancs locaux (hors dépôt) :

0. **Corpus** : liste nommée des jeux, couvertures et entrées de chaque cible, fixée en E0 (ROMs hors dépôt). Sans
   jeu réel pour une cible, sa migration n'est pas déclarée validée.
1. **Relevé avant** : liste triée des motifs reconnus (adresse, type) et empreintes, gardée hors dépôt
   (`patterns.txt` contient des adresses de jeux : jamais committé).
2. **Aucune perte** : tout ce que l'ancien détecteur reconnaissait l'est encore ; chaque écart est expliqué ici.
3. **Même résultat** : empreintes, image et son identiques à ceux d'avant la migration, sur le mode migré. Pour
   isoler une divergence, chaque type de motif se désactive à la génération (`--no-pattern=<type>`) et à l'exécution
   pour les reconnaissances du runtime ; à la génération c'est cette option ; à l'exécution on compile le projet
   avec `-DM0_NO_WAIT_SHORTCUT` (NES, PC Engine, 68000).
4. **Pas plus lent** : instructions par trame non augmentées (`docs/PERFORMANCES.fr.md`) ; firmwares mesurés avec
   `m0bench`, taille RAM/flash comparée.
5. `ctest` de la cible, dont les tests d'attente existants (`saturn_wait`, `test_z80_msx_wait`, `z80_flag_wait`) ;
   les règles de `AGENTS.md` de la cible restent valables (MSX : firmware SG-1000 identique).
6. **Compteurs** : si un raccourci change un nombre d'instructions ou un relevé que lit `desync`, le dire et adapter
   desync dans la même étape.
7. **Rejeu** : là où la cible a un film TAS ou un enregistrement de commandes, il se rejoue jusqu'au même point
   qu'avant ; un état sauvé avant la migration se recharge.

Tests unitaires de l'analyseur : `tests/test_patterns.cpp`, suites de `PatternIns` écrites à la main, au moins un cas
accepté et un cas refusé par condition du tableau 3.2.

## 7. Étapes

Chaque étape de cible se fait en deux commits : **a** migration à comportement égal (preuves de la section 6), puis
**b** gain : activer les motifs de la base que la cible n'avait pas, un type à la fois, mesuré (couverture des
attentes, instructions par trame). Une étape n'est finie qu'avec **b**, ou avec la raison écrite de son absence.

- [x] **E0a — Interrupteurs et soupapes** : `--no-pattern` coupe le raccourci émis et pas seulement sa ligne du
      relevé ; soupape NES ; contexte de banque dans le relevé ; coupure des reconnaissances du runtime.
- [x] **E0b — Faux positifs historiques** : détecteur PC Engine (écritures mémoire, compteurs, pile, `SET`, boucle non
      refermée) corrigé avant toute référence ; même relecture des autres détecteurs au moment de leur migration.
- [x] **E0c — Références du corpus local** : corpus, relevés et empreintes reproductibles, hors dépôt ; lignes incertaines de la
      section 2 confirmées ; sort de chaque reconnaissance du runtime (2.1).
- [x] **E1a — Contrats** : `PatternIns` (opération, constantes, condition), effets, gardes, `Verdict`.
- [x] **E1b — Analyseur** : `patterns/`, motifs `wait_forever`, `wait_event`, `wait_timed`, `delay`, `wait_counted`,
      `may_wait`, garde `runtime`, tests unitaires et différentiels contre les détecteurs actuels. Base : le graphe de
      blocs de `saturn_port.h` et les conditions de `detect_spin_loops`.
- [x] **E2 — 6502** (NES puis PC Engine). Analyse statique commune, décodeur court HuC6280
      partagé avec le runtime. Mesures séparées dans le journal.
- [x] **E3 — Z80** (le plus de consoles). Adaptateur, comparaison des relevés, retrait de `detect_port_waits` et
      `poll_skip`.
- [x] **Bilan.** Après E3 : deux familles de CPU migrées. Mesurer lignes retirées, lignes ajoutées et gains obtenus ;
      si la base coûte plus qu'elle ne rend, s'arrêter là et l'écrire.
- [x] **E4 — SM83** (GB, GBC) : retrait de `detect_spin_loops`.
- [x] **E5 — 65816 et SPC700** (SNES) : remplace le passage par expression régulière. Coordonner avec le plan son.
- [x] **E6 — 68000** : l'analyse statique donne les formes, `m68k_wait.h` garde la vérification à l'exécution.
- [x] **E7 — ARM** (GBA, GP32, M0+). Les motifs GP32 existaient déjà. Mesure des gains après E10.
- [x] **E8 — SH-2, x86, V30MZ, TLCS-900, 6809.**
- [x] **E9 — `fill` et `copy`** logiciels : d'abord compter en E0 ce que les jeux du corpus en font ; sans gain
      mesurable, l'étape est abandonnée.
- [x] **E10 — Bouclage.** Plus de copie propre d'un motif générique dans une cible ; les motifs propres restent, rangés
      et déclarés par leur plateforme ; rapport commun « motifs reconnus / refusés », avec leur origine (commun ou
      plateforme) ; `AGENTS.md` : un motif générique s'ajoute à la base, un motif propre à sa plateforme.

Coordination : avant E5 (SPC700), E6 (68000) et E7 (ARM), vérifier qu'aucun autre agent ne travaille sur les mêmes
fichiers (`git log`, journaux des plans de ces cibles) ; sinon passer à l'étape suivante.

Abandon d'une cible : si elle ne peut pas tenir les preuves après extension de l'analyseur, la laisser hors de la
base, écrire la raison technique ici et continuer.

Quand le détecteur actuel d'une cible reconnaît un cas que la base n'exprime pas : s'il est générique, la base
s'étend ; sinon il devient un motif propre de la plateforme. Dans les deux cas rien n'est perdu.

## 8. État

- **E3 migrée** et bilan E2–E3 consigné en fin de journal. E0c et E10 terminées.
  Gains par portage et soupapes mesurés le 01/01/2027 (NES, PC Engine, SMS, Mega Drive) : aucun site ne justifie
  un nouveau motif. Restent les soupapes ARM et SH-2, et les validations E6/E8 sur jeux réels.

- **E7 migrée** depuis `1f34a81c`. Empreintes conservées sur cinq jeux, avec un correctif de
  compilation commun aux deux exécutions M0+. E2 NES terminée depuis (voir journal).
  Relire les notes avec `rg -n 'NMI|AND A|mesure E3' docs/PLAN-MOTIFS-COMMUNS.fr.md`.

- **E6 implémentée** sur la base de `0ae3061f`. Relevés et exécution du portage Mega Drive
  stables sur Sonic. La validation sur jeux Neo Geo et Saturn et les mesures de coût restent
  ouvertes.
  Suite demandée : E2 (NES puis PC Engine), E3, E0c, E10, puis mesures et traitement de la
  boucle la plus coûteuse de chaque portage. La coordination ne bloque plus ces étapes.

- **E9 close sans implémentation.** Sept jeux, 1 800 trames chacun. Aucun gain mesurable établi.
  Voir le décompte en section 9. Fin du premier lot.

- **E5, 516ea15a.** Le 65816 émet les débits, contrôles et attentes selon le mode,
  sans réécriture du C par expression régulière. L’analyse commune examine les opérations
  sur registres et les lectures directes de WRAM, largeur comprise. Les lectures indirectes,
  indexées ou matérielles restent sur le chemin ordinaire avec la soupape du portage.
  Le relevé inclut les boucles `wait_event`. Le SPC700 partage la fin de branche et
  la décision d’appeler `smp_shutdown_check` selon son opcode. Les adresses de lecture
  des ports et temporisateurs, les opérandes vivants et la cadence restent au moteur son.
- Coordination avec `docs/platform/snes/PLAN-PORTAGE-SON.fr.md` en lecture seule.
  La branche locale `main` à `e54f240c` comporte onze commits absents du point de départ,
  dont les attentes d’écho et les transferts directs. Vérification d’application du diff
  SNES à un contexte de ligne réussie (`git diff -U1`, `git apply --check -C1`).
  Aucun essai intégré de ces deux historiques. Ne pas écraser le travail local.
- **E8, base 714ac8b1.** DOS et V30MZ partagent le parcours des régions contiguës.
  DOS garde la comparaison dynamique des registres. Sur WonderSwan les groupes AND/OR
  08–0B et 20–23 exigent ModRM registre, comme le résultat effectif des anciens tests.
  Sur SH-2, DT ou ADD/TST suivi de BF sans slot passe par la preuve commune de temporisation.
  Les graphes multi-blocs, slots et classes de périphériques restent propres à Saturn.
  Sur TLCS-900, le relevé et le code utilisent le même filtre sur les instructions couvertes
  (lecture RAM et logique immédiate, au plus quatre instructions). Un simple retour court
  ou DJNZ ne suffit plus. Le contrôle de la cartouche et de la RAM reste actif.
  Exception 6809 selon §7, sans changement du code. Le VIA compare deux lectures IFR,
  le PC, les accès, les écritures et les registres entre ces lectures. Le chemin entre
  elles peut traverser l’interpréteur, sans branche de fermeture visible dans la région.
  Tests ciblés réussis sur fixtures avec `patterns`, `saturn_wait`, `dos_end_to_end`,
  `ngp_port_end_to_end`, `vectrex_end_to_end`. WonderSwan validée en monochrome et en couleur, fenêtre comprise. Les preuves sur jeux
  réels et les mesures de performance d’E8 restent ouvertes.

- **E4 faite** (GB et GBC). Les quatre relevés et le C généré sont identiques à la référence.
  Vérification : `ctest --test-dir build -R '^(patterns|gb_port_end_to_end)$' --output-on-failure`.


- **E0a et E0b faits** (6502) : `--no-pattern` appliqué à l'émission (NES, PC Engine), `m0::port_spin` commun et
  ajouté au NES, banque dans le relevé, faux positifs PC Engine exclus (tests de portage NES et PCE réussis). Sur le
  corpus : NES identique (0 et 5 motifs), PC Engine 4 « attentes » retirées (48 → 44 ; `pce7` non mesuré, disque
  plein). Raccourcis de `huc6280.c` et `6502.c` coupés par
  `-DM0_NO_WAIT_SHORTCUT`.
- Corpus local, hors dépôt : `deepeel-data/patterns-corpus` (2 NES, 5 PC Engine, couverture deepeel à 200 M
  instructions).
- **E1a et E1b faits** : `m0boy/pattern_loop.h` (`Ins`, `Loop`, `Motif`, `Platform`) et
  `recompiler/src/patterns/loop.cpp`, test `ctest -R patterns`. Limites de cette première version, à étendre quand
  une cible le demande : corps linéaire avec sorties et branches internes en avant (pas de graphe de blocs complet),
  temporisations de pas ±1 terminées par « non nul », pas de `fill`/`copy` (E9). La comparaison différentielle avec
  les détecteurs actuels se fait en E2, avec l'adaptateur 6502.
- **E0c** — archive externe de 19 cas, périmètre et limites en fin de journal.
- **E2a fait** : `cpu/m6502/patterns.{h,cpp}` décrit les boucles NES et PC Engine à l'analyseur commun ; les deux
  détecteurs propres sont retirés. Aucune attente perdue sur le corpus (quelques `TST` en plus). L'analyseur admet
  qu'un registre seulement accumulé par AND/OR se stabilise en un tour, et signale `exit_watched` (toutes les
  sorties conditionnelles dépendent d'une lecture), ce qui permet les attentes « brouillon » (registres agités,
  sans écriture).
- **E2b, NES (fait)** : attentes en mode portage sur la RAM, pas seulement `$2002`. Corpus : Super Mario Bros 5 → 7,
  DuckTales 0 → 5. La table NES ne donne une forme qu'aux groupes ALU : l'adaptateur la déduit de l'opération
  (sinon `inc`/`sta` étaient invisibles et 42 boucles de calcul passaient pour des attentes).
- **Trouvé en mesurant** (corrigé, commun) : `CovLine::code()` écartait le code exécuté dont les octets sont aussi
  lus comme données (DuckTales 19 754 → 32 783 instructions) ; une chute absorbée par un décodage parti au milieu
  d'une instruction tombait dans l'interpréteur (nouvelle entrée) ; le portage NES pouvait geler le temps sur une
  boucle interprétée (soupape : une ligne tous les 2048 blocs, `JMP` sur soi reconnu). DuckTales, 600 trames :
  blocage → 0,19 s.
- **DuckTales (corrigé)** : le saut sur `JAM` venait d'un second NMI imbriqué par la soupape ; boucle
  d'ordonnanceur reconnue (journal).
- **PC Engine** : `BBR`/`BBS` sur elles-mêmes reconnues ; l'essai des branches internes ne gagnait rien, annulé.
- **E3 relancée** à la demande du propriétaire. La mesure SMS du 31/12 sert de point
  de départ pour les huit consoles.

## 9. Journal

- 31/12/2026 — E7. `cpu/armv4t/poll.h` décrit les lectures indirectes, les registres et les
  branches pour `patterns::analyse`. ARMv4T conserve le veto sur les dépendances à la retenue,
  les instructions conditionnelles et les drapeaux incomplets. Les machines gardent leurs
  gardes mémoire, leurs échéances et leurs soupapes. Le projet autonome GP32 embarque et
  recompile aussi l’analyseur. Aucun nouveau raccourci activé à ce stade. Le gain et les
  boucles résiduelles seront mesurés après E10 dans l’ordre demandé.
  - GBA, profils `--code` puis `--gba-port`, 120 trames chacun sur A Link to the Past,
    Super Mario Advance 2 et Fushigi no Boushi. Mêmes pas, état, images et son avant/après.
    Sur 36, 68 et 40 retours, respectivement 0, 1 et 0 attentes stables. Le relevé omettait
    le portage. La seule différence du C produit est un commentaire sur Mario.
    `--no-pattern=wait_event` fait passer ce site en mode itéré.
  - GP32, Pinball Dreams, carte locale `native-pinball/pinball.code`, `--gp32-port`,
    `m0_gp32_bench --hle 50000000 --exec`. Même état après 48 trames, 7 sites stables sur
    392 retours. Seul changement du C produit, une annotation déplacée de la sortie au retour.
  - M0+, Celeste sur META, profil interprété de 60 trames puis 10 654 entrées recompilées.
    Sources identiques avant correction de compilation. Le générateur omettait `blocal`
    pour `MOV pc, r3` hors chemin générique. Ajout de cette seule déclaration au témoin
    temporaire et vérification de l’identité des sources. Sur 60 trames, mêmes empreintes
    exécution, image et audio, 31 938 074 cycles sautés, 2 sites `idle_spin` et 121
    `loop_spin`. Pokitto couvert uniquement par le test synthétique.
  - Tests ciblés réussis, `patterns`, `m0plus_cpu_core`, `m0plus_native_end_to_end`,
    `gba_native_end_to_end`, `gp32_native_end_to_end`. Les tests des motifs et du projet
    M0+ ont été rejoués après ajout des cas ARM et de la régression de compilation.

- 31/12/2026 — inventaire des détecteurs (section 2), à partir de la lecture du code ; aucun code modifié. Les lignes
  GP32 et SG-1000 viennent d'une recherche par mots-clés et sont à confirmer en E0.
- 31/12/2026 — audit du plan contre le code. Manques corrigés : reconnaissances à l'exécution absentes ; graphe de
  blocs (le « corps droit » aurait perdu des attentes Saturn) ; adresses par registre ; `may_wait` (le relevé Z80
  `port_spin` et la soupape GP32 n'avaient pas de motif) ; trois comportements et non deux (SM83 précis sans
  détecteur) ; interrupteur de bissection, corpus, contraintes embarquées, code en RAM, coordination, abandon.
- 31/12/2026 — précision de l'utilisateur : base commune pour le générique, motifs propres conservés par plateforme.
- 31/12/2026 — réaudit : reconnaissances à l'exécution lues (PCE, NES, NGP, 68000, GB) ; corrigés : copies (les
  instructions de bloc sont traitées), seconde règle M0+, temporisations Z80 et `poll_skip`, API (l'émission reste à
  la plateforme), cycles des temporisations en portage, coupure en couverture et trace, rejeu et états, étapes de
  gain (le plan ne faisait que migrer), bilan après E3, numérotation des preuves.
- 31/12/2026 — audit par GPT (révision `7b7f2488`), constats vérifiés dans le code et intégrés : interrupteur sans
  effet sur l'émission, portage NES sans soupape, faux positifs PC Engine, relevé sans banque, contrats manquants
  (sémantique de `PatternIns`, trois décisions, débordements de `delay`, interruptions, destination de `fill`/`copy`,
  mapping), protocole à quatre configurations, étapes E0a-c et E1a-b.
- 31/12/2026 — E2a commité ; E2b (NES, attentes sur RAM) en mesure. Décision de l'utilisateur : « perf perf perf ».

### 2026-12-31 — PC Engine : boucles sur elles-mêmes (BBR/BBS)

- Un port PCE du corpus tournait sans fin : `BBR0 $22,*` compilé en `goto` sur elle-même. La détection écartait
  les branches sur elles-mêmes (`target >= addr`) et `BBR`/`BBS` n'avaient pas la soupape `port_spin`. Corrigé.
- Attentes reconnues (avant → après) : 4 → 28, 24 → 24, 24 → 130, 19 → 43. Le port bloqué fait 1200 trames en
  145 ms. Cinq images comparées à `--interp` : cohérentes (décalages de rythme attendus en portage).
- Essai rejeté : autoriser les branches internes dans le corps (veto « corps droit ») ne gagne rien
  (204 contre 207 ms sur 1200 trames) et change le rythme.
- Tests `^(patterns|pce_)` : 10/10.

### 2026-12-31 — E3 (Z80) : mesure avant migration

- Portage SMS d'un jeu du commerce, 3600 trames : une seule boucle passe par la soupape `port_spin`
  (`LD A,(HL) / OR A / JR Z`, environ 1,8 fois par trame). Ajoutée au détecteur actuel (lectures par `(HL)`,
  `BIT n,(HL)`, `OR A` après une lecture mémoire) : 260 → 237 ms, même empreinte d'exécution.
- `AND A` sur un port d'état reste exclu : `IN A,($BF) / AND A / JP P` en attente à la ligne se figeait, le
  gestionnaire d'interruption consommant le drapeau avant l'attente.
- Conséquence : le gain de performance attendu de la migration E3 est faible, la soupape borne déjà le coût d'une
  boucle non reconnue. E3 reste une migration de mutualisation, à faire après les chantiers de performance.


### 2026-12-31 — Portage NES : NMI imbriqué par la soupape

- DuckTales sautait sur un `JAM` vers la trame 3366 puis restait dans l'interpréteur. Cause : la soupape
  `port_spin` (1024 tours) se déclenchait dans une boucle longue du moteur de son, appelé par le gestionnaire
  NMI ; le portage avançait alors jusqu'à l'évènement PPU suivant, soit une trame entière, et livrait un second
  NMI par-dessus le premier, avec une banque non mémorisée.
- Correction (NES seule : sur PC Engine et Z80 une attente ne termine que la tranche) : la soupape ne fait
  d'abord avancer que d'une ligne ; seule une boucle qui dépasse 16384 tours est traitée comme une attente.
- DuckTales : 9000 trames en 2,7 s (plus de 30 s auparavant) ; Super Mario Bros inchangé (1,1 s).
- À faire : faire remonter ce cas par `deepeel desync` (NMI imbriqué absent de la référence).

### 2026-12-31 — Portage NES : boucle sans effet fermée par `JMP`

- Motif « scan inactif » : `tête: … JMP tête` où chaque tour définit les registres avant de les lire, n'écrit que
  des immédiats à des adresses RAM fixes et ne lit que la RAM et la ROM (ordonnanceur de tâches de DuckTales). Un
  tour ne peut changer qu'après une interruption : le portage attend là.
- DuckTales, 9000 trames : 2737 → 1088 ms, même empreinte d'exécution.
- La soupape décide désormais côté runtime : au plus 16 déclenchements d'une ligne entre deux interruptions, puis
  attente réelle.
- À reprendre : la même preuve vaut pour le HuC6280 et le SNES (à faire passer dans `m0boy/patterns.h` avec E4).

### 2026-12-31 — Audit PC Engine : contextes MPR et taille du code

- Couverture Shinobi : 344 638 instances (instruction × contexte MPR, 535 contextes) pour 156 305 instructions
  physiques ; le recompilateur en tire 322 417 instructions en 232 748 régions, un exécutable de 75 Mo et environ
  9 minutes de compilation. Bonk III : 48 536 instances pour 23 314 instructions.
- Exécution non pénalisée (1200 trames en 150 ms). Piste, non commencée : fusionner les instances dont le code
  généré ne dépend pas des registres MPR qui les distinguent.

**31 décembre 2026 — régions identiques fusionnées (6502/HuC6280).** Le pilote commun compile une seule fois les
régions dont le corps C est identique (même routine vue sous plusieurs contextes), les autres sont des `#define`. Bonk
III : 4 860 régions, 1 393 fusionnées ; code généré −15 %, exécutable −8 %, construction 61 → 54 s, même `run_hash` sur
3 600 trames. Les copies qui ne diffèrent que par l'indice de successeur (`ni = …`) restent. Essai abandonné le même jour : fusionner aussi ces copies en retirant `ni` des seules régions jumelles
(2 572 régions, exécutable −15 % au total) change le `run_hash` dès 2 400 trames, alors que retirer `ni` partout sans
fusion ne le change pas et que les alias sont textuellement équivalents. Cause non trouvée : ne pas repartir de cette
piste sans l'expliquer. La fusion exacte, elle, garde l'empreinte à 2 400, 3 600, 10 000 et 30 000 trames.


### 31/12/2026 — E4, SM83 (référence 915c316c)

Le générateur GB décrit le corps à `m0::patterns::analyse`. Le commun vérifie le flot, les dépendances
entre tours (drapeaux compris), les pointeurs et les lectures. Trois options inactives par défaut permettent
les branches qui sortent uniquement, les attentes sans lecture et un décompte prouvé par la cible.
La GB garde les règles après EI, DEC 8 bits et DEC 16 bits suivi de LD/OR dans les deux ordres, la nature
des adresses, la limite d’une lecture à surveiller, son instant et la soupape du portage. Mode précis inchangé.

Pour chaque ROM locale, génération PC puis `game_profile --interp --frames 600 --coverage run.cov`.
Même couverture avant et après avec `m0recomp ROM --target pc --gb-port --coverage run.cov --output-prefix game -o SORTIE`
(ajouter `--cgb` aux deux générations PC pour les deux dernières ROMs). Comparaison par `cmp` de
`gb_waits.txt` et de `src/game_gen.c` : aucune différence sur les quatre paires.

| ROM | Attentes avant → après | Temporisations avant → après |
|---|---:|---:|
| Super Mario Land (World) | 2 → 2 | 0 → 0 |
| Mystic Quest (France) | 2 → 2 | 0 → 0 |
| Pokémon Jaune (France) | 8 → 8 | 1 → 1 |
| cgb-acid-hell | 4 → 4 | 0 → 0 |

Les totaux viennent des en-têtes. Le relevé historique étiquette aussi les sept soupapes de Mystic Quest
comme `delay16` dans le détail. Format conservé pour la comparaison.
Tests ciblés de la section 8 réussis (2/2). La fixture couvre les deux largeurs, un second registre modifié,
`--no-pattern=delay` et la comparaison image, son, WRAM et empreinte sur dix trames. Sur ROMs locales,
comparaison à la génération uniquement, sans mesure de performance.

### 31/12/2026 — validation E8 et E5

E8 (`14cacdfd`) après reconstruction des hôtes manquants et stabilisation du générateur,
les cinq tests de la section 8 et `python3 tests/test_ws_e2e.py "$PWD/build/bin/m0e8"`
passent. Empreinte WonderSwan commune aux deux modes vidéo `335f02488ea29067`.

E5 (`516ea15a`) sur Dr. Mario (Japon, NP), `test_snes_spx_random.py` sur 600 trames avec
le pilote complet et deux couvertures partielles, résultat identique (jeu `0081e34d`,
image `07fa777d`, son `dbdf40a9`). Le premier binaire 65816 manquait la tête de boucle
du drapeau NMI. Avec le correctif, la même couverture donne `008015 -> 008013 wait_event`.
Les variantes de génération vérifient que seule la lecture RAM est retenue face à $4210,
$2140 et EOR porté entre tours. Depuis le 1er janvier 2027, une scrutation de port son ou de drapeau PPU rend de
nouveau la main dans le portage (sans elle, il ne finissait pas 60 trames), mais sous l'étiquette `may_wait` : ce n'est
pas une preuve.

Après `cmake --build build --target m0recomp -j4`, les hôtes générés avec Clang sans LTO
à -O0 passent les deux tests ciblés de
`ctest --test-dir build -R '^(snes_port_end_to_end|snes_audio)$' --output-on-failure`.

### 31/12/2026 — E9, mesure du corpus E0 et abandon

Générateur de `14cacdfd`, jeux locaux du corpus E0. Sur les entrées naturelles de `r.cov`
(bits 1 et 32 présents, bit 4 absent), compter une fois par position ROM les branches conditionnelles
arrière de déplacement −32 à −1 dans la même page de 8 Kio. Corps linéaire avec une variation de X
ou Y de ±1, écritures indexées par ce registre, éventuellement comparaison. Pour `copy`, une lecture
indexée en tête sur le même indice. Pour `fill`, valeur conservée, immédiate ou zéro, y compris les
séries de plusieurs écritures. Ce filtre compte des candidats, sans prouver les effets mémoire.
Il exclut notamment les boucles à plusieurs blocs, les pointeurs incrémentés en mémoire et les
transferts matériels.

Génération `m0recomp ROM --system nes --target desktop --nes-interp --output-prefix seed -o SORTIE`
(remplacer `nes` par `pce` pour les HuCards), puis `seed_host ROM --frames 1800 --interp --coverage jeu.cov`,
sans commandes. Pour PCE, instrumenter uniquement les hôtes temporaires pour incrémenter un compteur
par couple PC/MPR avant agrégation par position ROM. L’hôte standard répète le total du PC pour
chaque contexte. Aucune saturation à 128 contextes par PC, mêmes empreintes avant et après sur les cinq jeux.

| Jeu | fill actifs / sites | Passages en fin de fill | copy actifs / sites | Passages en fin de copy |
|---|---:|---:|---:|---:|
| DuckTales | 3/8 | 2 062 | 4/10 | 303 |
| Super Mario Bros. | 6/6 | 2 250 | 3/3 | 54 |
| Bonk III | 7/8 | 1 423 | 2/4 | 9 496 |
| Legend of Hero Tonma | 1/1 | 12 | 0/0 | 0 |
| Neutopia | 5/14 | 1 616 | 1/2 | 85 760 |
| Raiden | 7/8 | 613 | 0/3 | 0 |
| Shinobi | 8/8 | 3 647 | 2/3 | 5 400 |
| Total | 37/53 | 11 623 | 12/25 | 101 013 |

Passages en fin de boucle × instructions du tour, branche comprise, donne environ 446 112 instructions
sur 278 553 722 relevées (0,160 %). Neutopia concentre 85 760 passages sur une copie à destination
indirecte `STA ($18),Y`. Si l’on exige une destination directe dont toute la plage d’index tient en
RAM ($0000–$07FF NES, $2000–$3FFF PCE, page directe comprise), il reste 52 091 instructions
(0,019 %), avant vérification des banques et des lectures. Ces proportions ne mesurent ni le temps
hôte ni les parties au-delà des écrans de démarrage. Aucun gain de temps démontré, aucun raccourci ajouté.

### 31/12/2026 — E6, attentes 68000

- `cpu/m68k/patterns.h` décrit les sauts sur place et les lectures absolues
  (`TST`, `BTST #n`, `CMPI` puis Bcc court) pour `analyse`. Le décodage des opérandes
  reste partagé avec l’interpréteur dans `m68k_time.h`. Le seuil RAM et la limite de ROM
  fixe restent propres à la machine. Les retours courts vers du code modifiable passent
  encore par `m68k_wait.h` qui vérifie les accès, les sorties et les écritures ADDQ/CLR
  à l’exécution avant de compter des tours.
- Référence reconstruite depuis `0ae3061f` hors dépôt. Sonic The Hedgehog (USA, Europe),
  600 trames sans entrée, couverture produite par `--interp --coverage sonic.cov`,
  puis `--system megadrive --target pc --md-port --coverage sonic.cov`. Même attente
  dans `md_waits.txt` et `port_waits.txt` avant et après (comparaison octet par octet).
  Avec `--no-pattern=wait_event --no-pattern=wait_forever` et `-DM0_NO_WAIT_SHORTCUT`,
  zéro attente statique. Les trois portages donnent les mêmes fichiers PPM et WAV,
  198 035 entrées natives, aucun repli et les mêmes empreintes d’exécution, image et
  son (`70787430`, `b37b5596`, `d4caa465`).
- Limite de fidélité déjà présente à la référence : en mode interprété, même image,
  exécution `eefc2ccc` et son `76cea929` avant comme après. Cause non établie.
  Aucune conclusion de gain ni de parité du portage avec l’interpréteur.
- Sept tests ciblés réussis sur le binaire final :
  `ctest --test-dir build -R '^(patterns|md_port_end_to_end|megadrive_m68k_end_to_end|m68k_runtime|ng_wake|m68k_forms_md|m68k_forms_ng)$' --output-on-failure`.

### 31/12/2026 — E2 NES, référence `b3afde9a`

Les attentes RAM et PPU utilisaient déjà la base commune. Pour le balayage fermé par
`JMP`, `m6502tr::idle_lap` décrit les instructions et `patterns::idle_scan` vérifie les
dépendances, branches et écritures constantes à adresse fixe. La NES garde les banques,
les plages mémoire et la soupape progressive contre les NMI imbriquées, inchangée.

Corpus E0 hors dépôt, `m0recomp ROM --system nes --target desktop --coverage r.cov --nes-port --output-prefix game -o SORTIE`,
hôtes Clang Release `-O1`, `game_host --frames 9000` sans commandes. Comparaison exacte des
répertoires `src`, de `nes_waits.txt` et de `port_waits.txt` réussie. Six paires par jeu,
ordre alterné, médianes murales avant et après.

| Jeu | Attentes avant et après | run_hash commun | Avant | Après |
|---|---:|---|---:|---:|
| DuckTales | 6 | `66ac1699` | 1,779 s | 1,798 s |
| Super Mario Bros. | 7 | `f9cccde2` | 1,773 s | 1,815 s |

Aucun gain de vitesse établi sur cette migration, les plages de temps se recouvrent.
Les deux compteurs de divergence restent nuls. Tests ciblés réussis avec
`ctest --test-dir build -R '^(patterns|nes_port_io|nes_port_end_to_end)$' --output-on-failure`.

### 31/12/2026 — E2 PC Engine, référence `dd629ffd`

L’analyse statique des branches utilise déjà `loop_of` et `analyse`. Le répartiteur teste
aussi des adresses hors couverture et la RAM avant la recherche d’entrée compilée. Une
table des seules attentes du portage ne couvre donc pas ses décisions. Le petit décodeur C
`huc6280_poll.h` partage désormais les règles BBR/BBS et LDA/CMP suivi de BEQ/BNE entre
le runtime, les entrées précises et les appels directs. L’émetteur garde la lecture sous
le contexte MPR de l’appel et renvoie les fins de fenêtre au répartiteur. Celui-ci garde
les fenêtres actives, les tests du bus et le budget de cycles.

Corpus E0 hors dépôt, `m0recomp ROM --system pce --target desktop --coverage r.cov --output-prefix game -o SORTIE --pce-port`.
Pour chaque jeu, comparaison de `pce_waits.txt`, `port_waits.txt`, des sources du jeu et
de l’hôte. Réutilisation des objets inchangés après comparaison des sources. Clang
`-O0`, `game_host --frames 3600 --ppm end.ppm --wav audio.wav` sans commandes.
Empreinte, PC, cycles, image finale et WAV identiques avant et après.

Pour isoler le coût du décodeur, recompiler seulement `huc6280.c` à `-O2` des deux côtés
et mesurer `perf stat -e instructions:u game_host --frames 3600`. La première variante
ajoutait 1 027 instructions hôte par trame sur Bonk III. Avec les prédicats finaux,
objets HuC6280 et exécutables de mesure identiques octet pour octet. Gain nul sur ce
changement. Les mesures portent sur ce montage local, sans extrapolation au firmware.

| Jeu | Attentes avant et après | run_hash commun | Instructions hôte/trame avant | Après |
|---|---:|---|---:|---:|
| Bonk III | 5 | `3aa79eaa` | 4 049 939 | 4 049 939 |
| Legend of Hero Tonma | 28 | `bb8b4adf` | 4 555 954 | 4 555 954 |
| Neutopia | 24 | `ead20fa4` | 3 763 485 | 3 763 485 |
| Raiden | 130 | `c09f0f7d` | 5 363 090 | 5 363 090 |
| Shinobi | 43 | `cc18090f` | 4 495 433 | 4 495 432 |

Sur Shinobi, l’écart d’une instruction par trame après arrondi relève du bruit de mesure.
Quatre tests ciblés réussis avec
`ctest --test-dir build -R '^(patterns|pce_(port_end_to_end|end_to_end|cd_end_to_end))$' --output-on-failure`.

### 2026-12-31 — E3, Z80 commun et bilan E2–E3

Depuis `51d3ee78`, `port_lap` parcourt une seule fois les boucles du portage et distingue
attente directe (32 instructions au plus), temporisation sur registres et soupape (64).
Le Z80 décrit les opcodes admissibles et les écritures. Les attentes RAM gardées passent
par `analyse`, avec relecture à l’exécution et comptabilité Z80 des cycles et du rafraîchissement.
Le test SMS exige `LD A,(HL) / OR A / JR Z` et exclut `IN A,($BF) / AND A / JP P`.

- Sonic The Hedgehog (UE) et Sonic The Hedgehog 2 (UE V1.0), SMS. Couvertures locales
  par `M0_COVERAGE` sur 3 600 trames, réutilisées avant et après. Sources générées
  identiques dans les deux modes. En `--sms-port` (Clang -O1, 3 600 trames), deux attentes
  par jeu, mêmes relevés, sorties complètes, PPM et WAV. Empreintes respectives
  `c5c95960` et `0ec11cd1`. Sonic 2 garde 8 581 passages interprétés.
- `perf stat -e instructions:u` avant/après, une exécution par version et par jeu,
  3 557 694 523 → 3 557 694 513 et 3 757 599 895 → 3 757 599 872. Aucun gain mesurable.
  Les autres machines Z80 restent à mesurer sur jeux réels.
- CTest ciblé, 5/5 (`patterns`, `sms_port_end_to_end`, `z80_msx_wait`,
  `z80_flag_wait`, `z80_branch_next`).
- Bilan depuis `b3afde9a` sur `recompiler` et `targets`, hors tests et documentation,
  213 lignes ajoutées et 166 retirées (+47, dont +68 dans l’en-tête commun).
  Les migrations E2 et E3 ne procurent aucun gain d’exécution observé. Elles centralisent
  les contrôles et réduisent de 21 lignes le reste du code. Poursuivre les références
  et l’audit demandés, puis mesurer séparément les raccourcis sur les boucles réelles.

### 31/12/2026 — E0c, références locales sur 19 cas

Base de rejeu `3a5a1615`. Dans `/run/media/m/Windows/deepeel-data/patterns-corpus/e0c-3a5a1615`,
`sha256sum -c SHA256SUMS` vérifie l’archive. Exécuter depuis ce répertoire chacun des scripts
avec `bash SCRIPT /chemin/absolu/vers/m0recomp`. Prévoir un TMPDIR assez grand pour le C
de Shinobi et les objets. Versions des outils dans `versions`, jeux dans `corpus` et les
`*.path`, couvertures locales figées, aucune entrée manette. Chaque fichier de référence
commence par les SHA-256 du jeu et de sa couverture. Suivent les relevés triés et empreintes
du mode testé. Les chemins locaux, données et scripts restent hors Git.

- `replay` — deux NES (9 000 trames), cinq PC Engine et deux SMS (3 600 chacune).
  Rejeu des hôtes conservés avant et après E2/E3. Neuf comparaisons identiques,
  y compris relevé, sortie de l’hôte, SHA-256 de l’image finale et du WAV. Les deux
  séries réutilisent les compilations des étapes précédentes.
- `replay-gb` — quatre reconstructions GB/GBC rejouées deux fois sur 600 trames.
  Même état, mêmes empreintes vidéo et son. SHA-256 du C généré identique à celui
  d’avant E4 dans les quatre cas. Exécution mesurée uniquement après E4.
- `replay-arm-md` — Sonic MD (600 trames), trois GBA (120), Pinball Dreams GP32
  (50 millions de pas) et Celeste META (60). Deux passages des hôtes E6/E7 identiques.
  GP32 compare l’état et les compteurs hors temps hôte, sans oracle image ou son.
  Reconstruction des six hôtes vérifiée, avec l’image mémoire annexe de GP32.
  Les relevés ARM incluent les sites non classés et les appels de soupape M0+.

Audit des sections 2 et 2.1. SG-1000 fournit bien le prédicat RAM à partir de $C000,
le Z80 décide du motif. GP32 essaie la lecture simple puis la paire et borne le portage
à 4 096 tours hors flux. Pour NGP, ajouter au bilan dynamique le filtre statique
`poll_loop` de E8. Les boucles logicielles de copie et remplissage sont traitées en E9.

Décision pour les reconnaissances à l’exécution. Conserver les petits cœurs C partagés
HuC6280 et 68000 (décodage sur les octets courants). Garder dynamiques SM83 (mode et
cycles), Z80 (HALT, RAM et interruptions), NES (état PPU et NMI), NGP (minuteries et Z80),
SH-2 (blocs exécutés) et DOS (effets observés sur le bus). La compatibilité SNES reste
hors champ. Aucune nouvelle table statique imposée au code modifiable.

Limites du corpus. Aucun fichier pilote SPX du test Dr. Mario retrouvé dans les entrées
locales examinées pour cette archive. E5 conserve son résultat historique. Les machines
E8 et les autres variantes sans référence réelle restent à valider lors des mesures
par cible. Une fixture ne vaut pas validation sur jeu.

### 31/12/2026 — E10, décisions statiques et partage des motifs

Base `22f7648c`. NES et PC Engine partagent maintenant `port_poll` pour la preuve
sans garde et les sorties qui dépendent d’une lecture malgré les registres modifiés.
La NES exclut toujours les recherches indexées dans ce second cas. Le contrôle
des accès à $2002 et celui des pages HuC6280 restent dans leurs adaptateurs.
Les sauts sur place des 6502 et du 68000 passent par `self_wait`. Le Z80 et le
65816 conservent leur traitement obligatoire avec `self_yield`. La soupape à
1 024 tours est émise une fois dans la base, avec les actions de sortie NES, PCE
et Z80 fournies séparément. Règle de rangement précisée dans `AGENTS.md`.

Activer `M0_PATTERN_REPORT=1` à la génération et filtrer les lignes de stderr qui
commencent par `pattern` suivi d’une tabulation. Colonnes TSV après ce préfixe
dans l’ordre CPU, contexte, branche, cible (trois champs hexadécimaux), type,
origine (`common` ou `platform`), décision (`accepted` ou `refused`), raison.
Le contexte vaut zéro en l’absence de contexte séparé. Les clés Z80 de l’analyse
RAM incluent la page. Pour DOS et V30MZ le contexte est la région.

Une ligne décrit une décision du détecteur, avec répétitions possibles entre passes.
Une acceptation commune peut être suivie d’un veto de plateforme (NES, PCE, SM83).
Le relevé commence aux candidats soumis aux helpers communs, après décodage.
Il ne compte ni les instructions écartées avant analyse ni les décisions purement
dynamiques (VIA, moteur son, contrôles RAM). Les activations et tours économisés
sont à mesurer séparément. Les fichiers `port_waits.txt` gardent leur format.

Validation ciblée après reconstruction de `m0recomp` et `test_patterns`. Une première
série a chevauché la réédition de liens du CLI (six erreurs de lancement). Relance
sur le binaire final, 9/9 réussis avec `patterns`, `saturn_wait`, `dos_end_to_end`
et les tests `port_end_to_end` NES, PCE, SMS, GB, SNES et NGP.
Rejeu E0c restreint à `nes1` (9 000 trames), `pce3` et `sms1` (3 600 chacune)
avec reconstruction et rapport activé. Trois comparaisons identiques, relevé trié,
sortie hôte, image et audio compris. 988 lignes TSV à neuf champs (321, 561 et 106).
Ce contrôle d’équivalence ne mesure aucun gain.

### 31/12/2026 — boucles résiduelles : déclenchements de la soupape (NES, PC Engine, SMS)

Base `d2c8c959`, jeux et couvertures du corpus E0c. Le C produit est instrumenté hors dépôt (une ligne écrite à chaque
déclenchement, c'est-à-dire tous les 1 024 tours non reconnus), puis compté par site.

| Cas | Trames | Déclenchements | Site le plus fréquent |
|---|---|---|---|
| nes1, nes2 | 9 000 | 194, 42 | 61, 42 |
| sms1, sms2 | 3 600 | 24, 6 | 15, 2 |
| pce3 à pce7 | 3 600 | 520, 170, 226, 449, 794 | 72, 28, 43, 60, 715 |

Au pire 0,2 déclenchement par trame, soit de l'ordre de quinze mille instructions hôtes perdues à chaque fois : moins
d'un millième du travail d'une trame émulée (estimation, pas une mesure de temps). **Aucun site ne justifie un nouveau
motif sur ces trois portages.** La soupape reste telle quelle. Non mesurés : GB, Mega Drive, SNES et ARM, dont les
soupapes sont différentes.

### 01/01/2027 — soupapes des cibles restantes

Les générateurs GB, Mega Drive et SNES n'appellent pas `port_spin` : leurs portages rendent la main par la fenêtre
d'évènements, testée par le code produit. Il n'y a pas de soupape à mesurer sur ces trois cibles, contrairement à ce
qu'annonçait le relevé du 31/12. En ont une : NES, PC Engine et Z80 (mesurées ci-dessus), ARM (GP32, META) et SH-2,
non mesurées.

### 01/01/2027 — ce que rapportent les attentes reconnues

Mêmes jeux et couvertures que ci-dessus. Instructions x86 de l'hôte avec les motifs, puis avec les six types coupés par
`--no-pattern` (il ne reste que la soupape). Image finale et WAV identiques entre les deux, sauf `nes2` (l'image sans
motifs diffère de la référence, celle avec motifs lui est identique).

| Cas | Avec (G) | Sans (G) | Facteur |
|---|---|---|---|
| nes1, nes2 | 23,4 ; 22,4 | 184 ; 26,9 | 7,9 ; 1,2 |
| sms1, sms2 | 3,65 ; 3,86 | 35,5 ; 25,9 | 9,7 ; 6,7 |
| pce3, pce4, pce5 (`-O0`) | 16,0 ; 17,1 ; 14,2 | 20,6 ; 17,1 ; 28,7 | 1,3 ; 1,0 ; 2,0 |
| md (Sonic, 600 trames) | 0,79 | 0,82 | 1,03 |

Trouvé en mesurant : le parcours `port_lap` (Z80) ignorait `--no-pattern`. Corrigé ; une attente d'évènement ainsi
coupée passe par une soupape qui avance d'une ligne, sans quoi une boucle sur le compteur de ligne ne finissait jamais.
Le mode par défaut ne change pas (mêmes empreintes).
