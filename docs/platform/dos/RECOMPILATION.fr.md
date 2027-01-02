# DOS x86 : recompilation par régions

## État actuel (27 décembre 2026)

`m0recomp --system dos` existe : le générateur (`recompiler/src/system/dos/generator.cpp`) charge les images
LE/DPMI plates, lit la couverture v1 commune (`m0boy/deepeel_cov.h`), embarque le programme et le runtime
`targets/dos/runtime`, et produit un hôte C avec `--interp` comme oracle. L'émetteur
(`recompiler/src/system/dos/emitter.cpp`) traduit des régions x86 plates en C ; le repli interpréteur
`dos_x86_execute` couvre le reste.

- `deepeel dos explore-hle PROGRAM.EXE --cov program.cov` explore l'image LE avec la machine DOS HLE commune
  (MZ/COM en mode réel restent le profil `dos`). La clôture statique est activée pour ce profil : elle part de
  l'entrée LE et marque les octets de code atteints, y compris les drapeaux statiques de la couverture v1 ; les
  appels `INT` ne sont pas suivis dans le désassemblage statique au-delà du service.
- `m0recomp` lit directement cette couverture v1. Seules les lignes portant `kStart` sont des têtes
  d'instruction ; les lignes sans `kStart` ne fournissent plus de tête et l'ancien format ou l'ancien
  repli statique borné sont refusés. L'analyse statique reste entièrement dans deepeel.
- Le sous-ensemble traduit couvre les opérandes et adresses 16/32 bits (`66/67`), ModRM/SIB 32 bits, `MOV`
  `moffs`, chaînes `MOVS/STOS/LODS/CMPS/SCAS` avec `REP/REPE/REPNE`, `MUL/IMUL/DIV/IDIV` 8/16/32 bits,
  décalages/rotations, `IMUL` deux et trois opérandes, `TEST`, `NEG/NOT`, appels/sauts indirects `FF /2 /4`,
  `PUSH/POP`, branches, etc. Les autres formes (x87, ports, `INT`, transferts lointains, `LOOP/JCXZ`)
  restent à l'interpréteur.
- Les boucles d'attente locales reconnues (corps purs, branche conditionnelle vers une tête antérieure) sont
  sautées dans les régions générées : les ticks et `n_` avancent jusqu'à la frontière de l'évènement d'horloge
  suivant sans dépasser le budget demandé, ce qui garde les empreintes identiques à l'oracle.
- `M0_COVERAGE=FICHIER` sur l'hôte généré écrit les têtes interprétées au format v1 commun, relisible par
  `m0recomp --coverage` et par deepeel.

### Chemin DOS actuel (interpréteur optimisé)

- `dos_host.c:228-256` lit le fichier, charge les objets LE avec `dos_le_load`
  (`dos_le.c:18-118`), initialise le CPU en mode protégé plat 32 bits via
  `dos_x86_init_flat` (`dos_x86.c:72-79` : bases 0, limites `UINT32_MAX`, `default32`,
  `cr0 |= 1`), et fournit RAM directe, services, ports, horloge et audio.
- `dos_x86_execute` (`dos_x86.c:1229-1281`) décode une instruction : préfixes reconnus
  `26/2e/36/3e/64/65/66/67/f2/f3` (`:1239-1253`), grand `switch` (`:955-1223`), travail sur
  une copie puis `commit` (`:347-356`) ; `dos_x86_run` saute les boucles d'attente reconnues
  (`:1288-1425`, contrat en `dos_x86.h:69-76`).
- Optimisations hôte : une copie spécialisée du décodeur par opcode sur x86_64/aarch64/GCC
  (`dos_x86.c:89-96`, `:1255-1269`), accès directs à la RAM (`:98-133`, champ `direct` en
  `dos_x86.h:41-45`), opérandes/ALU en ligne (`:174-261`).
- Mode protégé partiel : `segment_load` lit GDT/LDT (limites, base, `default32`, refuse
  expand-down) (`:302-331`) ; saut lointain (`:340-345`) ; x87 partiel (`:599-746`,
  `README.fr.md:28-29`). Les formes non prises renvoient `DOS_X86_UNSUPPORTED`.

## Décodeur x86 partagé

Fichiers : `recompiler/include/m0boy/cpu/x86.h` (`Insn`), `recompiler/src/cpu/x86/decoder.cpp`
(`decode`). Les consommateurs sont l'émetteur WonderSwan (mode V30MZ 16 bits) et l'émetteur
DOS (mode plat 32 bits).

- Mode V30MZ 16 bits : préfixes segment, `f0`, `f2/f3` et `rep` sur les chaînes, ModRM 16 bits,
  immédiats 8/16, relatifs 8/16, transferts lointains 16:16 ; le jeu d'instructions décrit par
  la table ci-dessus.
- Mode plat DOS (`flat=true`) : préfixes `66/67/64/65`, ModRM 32 bits avec SIB, déplacements
  8/32 bits, immédiats 16/32 bits, relatifs 16/32 bits, `0f 8x`, `0f b6/b7/be/bf`, `0f af`,
  `0f ba`, `0f 9x`, `0f 20/22`, `0f 01`, `9a/ea` 16:16 et 16:32, `moffs` (`a0-a3`), `mul/div`,
  décalages, chaînes ; une instruction peut franchir 64 Kio. Le test `x86_decoder`
  (`tests/test_x86_decoder.cpp`) couvre ces formes ; les formes non décodées retombent à
  l'interpréteur.

## Lire la couverture deepeel

`recompiler/include/m0boy/deepeel_cov.h` :

- Format texte : `bank offset flags hits [run]`, `bank/offset/flags/run` hexadécimaux,
  `hits` décimal ; lignes `#` ignorées ; en-tête
  `# deepeel <console> coverage v1 …` (`:1-4`, `:25-34`, `:43-46`).
- Drapeaux (`:14`) : `kExecuted=1`, `kEntered=2`, `kSpeculative=4`, `kData=8`,
  `kSuspect=16`, `kStart=32`. `hits`/`run` valent 1 par défaut ; `at()` donne
  `bank * 0x4000 + (offset & 0x3fff)` (`:16-22`) ; `played()` exclut spéculatif et données.
- `each_cov_line` lit toutes les lignes valides (`:36-41`). `each_cov_head` garde le code
  (`kExecuted` ou `kSpeculative`, jamais `kData`) et seulement les lignes portant `kStart` ;
  une couverture sans `kStart` ne fournit aucune tête. Le générateur DOS utilise
  `each_cov_line` avec `l.code()` pour la couverture exécutée et `l.flags & kStart` pour les
  têtes ; il n'y a plus de distinction avec un ancien rapport sans `kStart`.
- Exemples : WonderSwan remplit `executed`/`starts` avec `each_cov_line`
  (`wonderswan/generator.cpp:100-109`) ; Mega Drive et NES vérifient l'en-tête puis
  utilisent `each_cov_head` (`megadrive/generator.cpp:93-104`, `nes/generator.cpp:64-86`).
  `build.cpp:122-151` lit aussi chaleur, données et suspects.
- Pour le DOS plat, `at()` donne l'index physique du fichier LE ; le générateur le mappe
  vers l'adresse invitée chargée par `file_to_guest` (les octets sans source, remplissage,
  sont ignorés). `deepeel dos explore-hle` écrit la couverture v1 avec la clôture statique.

## Tests existants

- `dos_x86_test` (`CMakeLists.txt:137-139`) : bus plat 32 bits/SIB, `67` en mode 32 bits,
  REP, décalage, division, INT 21h et faute de segment, x87, IRQ clavier,
  horloge/audio/STK, passage en mode protégé (LGDT, MOV CR0, saut lointain, imm32, `66`,
  HLT, boucle, AND 32/16 bits).
- `x86_decoder` (`tests/test_x86_decoder.cpp`) : décodeur 16 bits V30MZ et formes plates
  `66/67/64/65`, SIB, déplacements, immédiats, `0f`, `9a/ea`, refus des opcodes non pris.
- `dos_end_to_end` (`tests/test_dos_e2e.py`) : construit les projets interpréteur, natif
  avec couverture et natif sans couverture, compare au harnais `dos_host` (`steps=650`,
  `run_hash=95b94a2b`, `state_hash=cb868ff0ea198e84`, `audio_hash=cbf29ce484222325`, RAM
  et PPM mode 13h identiques), vérifie le retour `M0_COVERAGE` puis la régénération avec
  la couverture cumulée.
- `wonderswan_end_to_end` reste le test de non-régression du décodeur 16 bits partagé.

## Plan par étapes courtes et vérifiables

1. **Figer l'oracle** : ajouter au harnais DOS des empreintes déterministes
   (`run_hash`/`state_hash`, RAM, image, audio) sans changer le comportement ; conserver
   les références. Vérifier `ctest -R '^dos_x86_test$'` et la reproductibilité.
   **Fait (27 décembre 2026)** : `dos_host` imprime `run_hash` (images VGA 13h + palette
   + audio), `state_hash` (registres, x87, segments, RAM 16 Mio) et `audio_hash`, avec
   `--ram-dump FICHIER` ; les formules sont dans `targets/dos/runtime/dos_hash.h`, partagées
   avec les projets générés. `tests/dos_fixture.py` construit une image LE plate 32 bits
   synthétique (13 056 octets, deux exécutions identiques : 650 pas,
   `run_hash=95b94a2b`, `state_hash=0966678beb3761bc`, `audio_hash=cbf29ce484222325`,
   arrêt `INT 21h`). Ces nombres sont des observations de l'outil sur une machine, pas une
   mesure matérielle. Question ouverte : le harnais SDL ne transmet l'audio que par le
   périphérique, l'empreinte couvre le rappel du mixeur dans les deux modes.
2. **Tests du décodeur d'abord** : ajouter des cas table-driven couvrant le 16 bits actuel,
   puis `66/67`, ModRM/SIB 32 bits, imm32/rel32, `0f` et `9a/ea` 16:32, et la frontière
   des 64 Kio. Vérifier avant toute sémantique.
   **Fait (27 décembre 2026)** : `tests/test_x86_decoder.cpp` (CTest `x86_decoder`) couvre
   le V30MZ 16 bits existant et les formes plates : préfixes `66/67/64/65`, SIB avec/sans
   base, déplacement 8/32 bits, immédiats 16/32 bits, `0f 8x` rel16/rel32, `0f b6/b7/be/bf`,
   `0f af`, `0f ba`, `0f 9x`, `0f 20/22`, `0f 01`, `0f a0/a1/a8/a9`, `9a/ea` 16:16 et 16:32,
   refus du `0f 0b`/`0f 1f` et de `66/67/64/65/0f` en mode V30MZ. Le décodeur en mode
   plat ne coupe plus aux 64 Kio.
3. **Étendre `x86.h`/`decoder.cpp`** : mode 16/32 explicite, préfixes manquants, champs
   32 bits, sous-ensemble `0f` du runtime, sans casser `wonderswan_end_to_end` ; petites
   étapes vérifiées par le test unitaire et le test WonderSwan.
   **Fait (27 décembre 2026)** : `x86::Insn` porte `flat`, `operand32`/`address32`, les
   préfixes `66/67`, le SIB et `0f` (`ext`, `ext_op`, `far_offset32`, `addr32`, `imm[8]`).
   `decode(..., flat=false)` garde le comportement V30MZ ; `flat=true` active le 386 plat.
   `m0boy_cpu_x86` est une bibliothèque à part ; `x86_decoder` et `dos_x86_test` passent,
   `wonderswan_end_to_end` reste vert (229,83 s sur cette machine).
4. **Enregistrer la source DOS** : `SystemId`/`CpuId`, inspection LE, `--system dos`,
   générateur lisant l'image LE et `deepeel_cov.h`, projet C avec `dos_x86` en repli et
   `--interp` comme oracle. Vérifier `--list-systems`, compilation du projet et hashes
   identiques à l'interpréteur sur une petite fixture.
   **Fait (27 décembre 2026)** : `CpuId::x86`, `SystemId::dos`, inspection des images
   MZ+LE (`recompiler/src/system/dos/cartridge.cpp`), détection `.exe/.com`, cible
   `desktop` ; `m0recomp --list-systems` affiche `dos cpu=x86 inspect=yes disasm=yes
   codegen=desktop`. Le générateur (`recompiler/src/system/dos/generator.cpp`) embarque
   le programme, copie le runtime `targets/dos/runtime` et produit `host/CMakeLists.txt`
   + `dos_gen_host.c` avec `--interp`, `--steps/--frames`, `--ram-dump`, `--ppm` et la
   déclaration de couverture `M0_COVERAGE` (format `# deepeel dos coverage v1`, lignes
   `bank offset 21 1 1`). Le harnais interpréteur et `dos_host` donnent la même ligne
   (`steps=650`, `run_hash=95b94a2b`, `state_hash=cb868ff0ea198e84`,
   `audio_hash=cbf29ce484222325`, RAM et PPM identiques) sur la fixture de
   `tests/dos_fixture.py` ; `dos_end_to_end` passe. Limites : seules les images LE plates sont générées (MZ/COM réels restent à deepeel).
5. **Émetteur par régions** (modèle WonderSwan : découpage aux cibles de saut/appel/sortie,
   garde des octets d'origine, registres en variables C, drapeaux paresseux, RAM directe,
   budget d'évènements/ports/IRQ) ; toute forme non traduite passe à l'interpréteur.
   Vérifier image/RAM/audio/hashes identiques et que `wonderswan_end_to_end` reste vert.
   **Fait (27 décembre 2026)** : `recompiler/src/system/dos/emitter.cpp` traduit les régions
   contiguës (128 instructions au plus) trouvées par le parcours statique depuis l'entrée et
   les têtes de couverture deepeel lue par `m0boy/deepeel_cov.h`. Sous-ensemble traduit :
   ALU 8/16/32 bits, `mov`/`movzx`/`movsx`/`mov moffs`, `lea`, `inc/dec`, `push/pop`, `xchg`,
   `test`, `jcc`, `jmp/call` directs et indirects (`FF /2 /4`), `ret`, drapeaux, `imul`
   (1/2/3 opérandes), `mul/imul/div/idiv`, `not/neg`, décalages/rotations, chaînes et `rep`.
   Les registres et `eflags` restent dans les variables C de la région ; chaque entrée est
   gardée par les octets de son instruction (`dos_gen_guard`) ; les accès mémoire passent
   par la RAM directe du bus et les limites de segment (`dos_gen_mem_ok`), avec repli sur
   l'interpréteur si l'octet gardé change ou si la région n'est pas en mode plat
   (`cr0.PE`, `CS.default32`, `CS.base=0`, `SS.default32`). Le bus horloge est appelé avec
   le compteur de ticks et l'EIP mis à jour ; pour `dos_services_clock` le garde de bloc
   (`DOS_AUDIO_CHUNK_STEPS`) est appliqué dans `dos_gen_after`.
   Les boucles d'attente locales (corps pur, branche conditionnelle vers une tête antérieure)
   sautent des itérations entières en avançant ticks et budget jusqu'à la frontière d'horloge
   suivante, sans dépasser la limite de pas demandée.
   Formes laissées à l'interpréteur : `int`, ports `in/out`, x87, transferts lointains,
   `loop/jcxz`, opcodes hors du sous-ensemble. L'option `--interp` du même binaire reste
   l'oracle. Vérification : `dos_end_to_end` (`tests/test_dos_e2e.py`) compare les projets
   interpréteur, natifs avec couverture et sans couverture au harnais `dos_host` (mêmes
   `run_hash`, `state_hash`, `audio_hash`, RAM, PPM) ; un banc synthétique plus large
   (opérandes 16 bits, chaînes, mul/div signés, décalages) compare l'état natif et `--interp`
   après chaque instruction, et la fixture à boucle d'attente d'horloge donne les mêmes
   empreintes à 1 048 583 pas (105,0 M instructions hôte contre 387,8 M pour l'oracle).

6. **Boucle de couverture et mesure** : `M0_COVERAGE=FICHIER` signale les têtes interprétées
   au format deepeel v1 ; recompiler avec la couverture cumulée et revérifier les hashes.
   **Fait (27 décembre 2026)** : dans `dos_gen_host.c`, `M0_COVERAGE=FICHIER` (ou `=1` →
   `<hôte>.partial.cov`) écrit l'en-tête `# deepeel dos coverage v1…` puis une ligne
   `bank offset flags hits run` (`flags=21`, 5 colonnes) par tête interprétée, suivie de
   `# rom OFFSET` ; la forme linéaire du noyau générique est respectée (`bank = offset
   >> 14`, `offset` = index physique complet). `tests/test_dos_e2e.py` exécute le hôte
   natif sans profil avec `M0_COVERAGE`, relit le fichier, régénère avec `--coverage` et
   compare empreintes et RAM : identiques, 11 lignes de repli / 43 instructions traduites
   sur la fixture de 100 itérations.
   Mesure du 27 décembre 2026 avec le code courant, `perf stat -e instructions:u`, via
   `memscan/tests/bench_platforms.py` sur la fixture `tests/dos_fixture.py` : deux charges
   `loop_count=500000` et `1000000` (boucle de 6 instructions, arrêt `INT 21h`, sans attente),
   différence des instructions hôte divisée par le delta de 3 000 000 d'instructions invitées,
   même couverture `deepeel dos explore-hle` :
   - hôte généré `--interp` (oracle) : **336,29** instructions par instruction invitée ;
   - hôte natif à régions : **68,56** instructions par instruction invitée.
   L'ancien relevé (86,3 / 354,0) divisait un total de 6 000 050 pas incluant le coût fixe de
   démarrage par le nombre de pas ; sa méthode et ses totaux ne sont plus comparables.
   Ce sont des observations de l'outil sur cette machine, pas une mesure matérielle.

### 28 décembre 2026 : drapeaux paresseux, ticks locaux et segments plats

Le profil `perf` de `bench_dos` montrait trois coûts par instruction : la lecture/écriture de
`cpu->ticks`, les contrôles de segment et de RAM directe à chaque accès, et le calcul complet
des drapeaux à chaque opération arithmétique.

- `ticks_` reste dans un registre local de la région et n'est écrit dans `cpu->ticks` qu'à la
  sortie, avant un service, un port ou l'horloge ;
- `flat0_`…`flat5_` sont résolus une fois par région (`dos_gen_seg_flat`) et recalculés après
  un chargement de segment ; un accès à un segment plat évite `dos_gen_mem_ok` et l'addition
  de base, tout en gardant le contrôle de borne pour un offset proche de 4 Gio ;
- `DosGenLazy` garde les drapeaux arithmétiques en attente (un emplacement CF et un
  emplacement pour PF/AF/ZF/SF/OF) ; `dos_gen_lazy_need` les matérialise aux sauts
  conditionnels, aux helpers qui les lisent et à la sortie de région (donc exactement au
  budget `--steps` près), tandis que `INC`/`DEC` préservent CF et que `AND`/`OR`/`XOR`
  préservent AF comme l'interpréteur.

| Mesure `bench_dos` | Avant | Après |
|---|---:|---:|
| Sans LTO (nos builds) | 38,53 | **22,29** |
| Script `bench_platforms.py` (LTO par défaut) | 36,24 | **19,29** |
| Interpréteur du même projet (sans LTO / script) | 355,63 / 337,13 | 355,63 / 337,13 |

Reculs/trade-offs : le code généré est plus gros (descripteur de drapeaux et test de borne par
accès), sans régression mesurée sur le banc ni sur `dos_x86_test`. Nouveau test
`tests/test_dos_random.py` : 6 graines de code x86 plat aléatoire, 9 budgets de pas dont des
arrêts en pleine boucle, empreintes `run_hash`/`state_hash`/`audio_hash` et RAM de 16 Mio
identiques à `--interp`.

### Limites restantes

- Seules les images LE/DPMI plates sont recompilées ; MZ/COM réels restent à l'hôte
  interprété de deepeel.
- Le sous-ensemble traduit laisse à l'interpréteur `int`, ports `in/out`, x87, transferts
  lointains, `loop/jcxz` et les opcodes hors du sous-ensemble.
- Les attentes reconnues localement dans une région sont sautées ; une boucle d'attente
  qui traverse une région ou un appel reste à l'interpréteur.
- Les segments non plats ou un `CS.base` non nul repassent à l'interpréteur ; les accès
  mémoire gardent néanmoins le contrôle des limites de segment du modèle plat.
- Le coût par instruction invitée (19,29 hôte pour le natif, 337,13 pour l'oracle avec le
  LTO du script ; 22,29 / 355,63 sans LTO) reste mesuré sur fixture synthétique ; aucune
  mesure sur programme DOS réel n'est avancée ici.

## Éclaireur de deepeel (2 janvier 2027)

L'hôte généré sait jouer en éclaireur (`host/dos_scout.c`, protocole `m0_train.h`) : sans fenêtre, depuis la mise
sous tension, touches aléatoires, têtes interprétées envoyées en couverture v1. Il ne charge aucun état : la machine
DOS de deepeel n'en enregistre pas. `M0_SCOUT_ROM` donne le chemin du programme, pour les fichiers voisins.
`IRET` reste à l'interpréteur.

## EMS, XMS et timer en mode protégé (2 janvier 2027)

`targets/dos/runtime/dos_memext.c` sert les programmes en mode réel, dans l'hôte généré comme dans deepeel :

- **EMS** (`INT 67h`, fonctions `40h`-`48h`, `4Bh`, `4Ch`), cadre de pages en `E000h`, signature `EMMXXXX0` ;
- **XMS** (`INT 2Fh` `4300h`/`4310h`, fonctions `00h`, `03h`-`0Bh`, `0Eh`-`10h`) ;
- réserve de 2 Mio, moitié EMS, moitié XMS, identique dans tous les hôtes. Les pages EMS sont recopiées dans le cadre
  à chaque changement de correspondance.

**Timer en mode protégé (LE).** `INT 8` et `INT 1Ch` sont livrés aux gestionnaires posés par `INT 21h` `25h`, avec
chaînage vers l'ancien (deux relais écrits en `0580h` et `0587h`). Les ports `$40` et `$43` sont acceptés. Comme en
mode réel, une nouvelle valeur du PIT prend effet à l'échéance suivante : la première période reste celle par défaut
(65536 ticks, environ un million d'instructions).

Restent dehors : canaux PIT 1 et 2, lecture des ports `$40`-`$43`, EMS et XMS pour un programme en mode protégé.

La capture (`--capture`) d'un programme en mode réel écrit désormais le bloc CPU dans la disposition de deepeel
(quatorze mots), après l'interruption éventuelle ; `deepeel desync` compare les deux côtés.

Tests : `dos_real` (`memext`, `le_timer` : natif égal à `--interp`) et, côté deepeel, `tests/dos_desync.py`.

## Sortie console et essai d'un programme compacté (2 janvier 2027)

Ni l'hôte généré ni deepeel ne servaient `INT 21h` `02h`, `09h` et `40h` (sorties standard et erreur) : un programme
qui affiche un message s'arrêtait. `dos_console.h` les écrit comme le téléscripteur du BIOS dans l'écran texte
(curseur en `0040:0050`, défilement) ; le passage en mode 3 efface l'écran. En mode 13h rien n'est dessiné.

Essai avec UPX 5.2.0 (paquet Arch à la signature vérifiée), hors dépôt : un COM et un EXE MZ écrits pour l'essai
(détournement d'`INT 1Ch`, écran texte, somme sur une table, message), compactés `--8086` à environ 4 % de leur
taille. Couverture de `deepeel dos explore` puis `M0_RAMCODE` : 113 et 147 têtes en RAM traduites, 4 et 5 restent
interprétées ; natif égal à `--interp` à sept budgets, jusqu'à la fin du programme. Ce n'est pas un programme du
commerce, et LZEXE, PKLITE et EXEPACK n'ont pas été essayés.

