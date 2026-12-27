# DOS x86 : état des lieux et plan de recompilation par régions

## Constat : aucun générateur DOS n'existe aujourd'hui

- `m0boy` n'a pas de `CpuId` ni de `SystemId` DOS (`recompiler/include/m0boy/system.h:14-15`)
  et `system_table` n'en contient pas (`recompiler/src/system.cpp:78-136`). Il n'y a pas de
  `recompiler/src/system/dos/` ; `--system dos` n'existe donc pas (à vérifier en exécution,
  rien n'a été compilé ici).
- Le seul chemin DOS est un interpréteur : `targets/dos/README.fr.md:3-5` décrit `dos_host`
  qui charge un programme DOS/4GW LE et exécute le x86 en C portable. `CMakeLists.txt:46-57`
  ne construit que le runtime et `dos_host` (plus `dos_x86_test` en `:137-139`), et
  `docs/PERFORMANCES.fr.md:22` attribue le gain à « une copie du décodeur par opcode,
  attentes sautées », pas à une recompilation.
- **Ce que fait le « générateur DOS » aujourd'hui : rien.** Ce qui existe est décrit ci-dessous ;
  le plan suppose que le futur générateur vise le même modèle que le runtime actuel.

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

## Décodeur x86 partagé : couvert et manquant

Fichiers : `recompiler/include/m0boy/cpu/x86.h:21-46` (`Insn`), `recompiler/src/cpu/x86/decoder.cpp`
(`decode`, `:36-288`). Le seul consommateur est l'émetteur WonderSwan
(`recompiler/src/system/wonderswan/emitter.cpp:9-12`, `:542-545`).

### Couvert

- Préfixes segment `26/2e/36/3e`, `f0`, `f2/f3` et `rep` seulement sur les primitives chaîne
  (`decoder.cpp:45-63`).
- ModRM **16 bits** uniquement : `mod` 0/1/2, déplacement 8/16, cas absolu `mod=0 rm=6`
  (`:91-112`) ; immédiat 8/16, relatif 8/16, lointain 16:16 (`:183-280`).
- Le jeu V30MZ 16 bits (ALU 8 bits, MOV/TEST/XCHG, PUSH/POP, Jcc, MOV imm, chaînes, ports,
  boucles, CALL/JMP, INT/IRET/RET, HLT, drapeaux…) (`:117-226`). Pas de sémantique, de
  mémoire, de temps ni de bus ; une instruction ne franchit pas une banque de 64 Kio
  (`:68-69`). Les formes non prises renvoient `false`.

### Manquant pour le DOS plat 32 bits (386)

Le runtime et ses tests utilisent bien le 32 bits protégé, les préfixes `66/67` et les
opcodes `0f` (`dos_x86_test.c:18-20`, `:190-198`, `:219-226` ; `dos_x86.c:803-931`,
`:1123-1161`) : le décodeur partagé ne couvre **aucune** de ces formes.

- Préfixes `66` (taille d'opérande) et `67` (taille d'adresse), `64/65` (FS/GS) ; modes
  `default32` et surcharges : `decoder.cpp:45-52` ne reconnaît ni `64/65/66/67`.
- ModRM 32 bits avec SIB, déplacement 32, immédiat 32, relatif 32, pointeur lointain
  16:32 (aujourd'hui `9a/ea` lisent toujours 16:16, `:274-280`) ; `Insn` n'a pas de champ
  de mode/taille d'adresse et `imm`/`parse_imm` plafonnent à 4 octets bruts (`:36-38`,
  `:81-87`).
- Tout le préfixe `0f` utilisé par le runtime : `Jcc rel`, `SETcc`, `BT/BTS/BTR/BTC`,
  `IMUL`, `MOVZX/MOVSX`, `BSF/BSR`, `LAR/LSL`, `PUSH/POP FS/GS`, `LGDT/LIDT/SGDT/SIDT`,
  `MOV CR0`/`SMSW` (`dos_x86.c:803-931`).
- x87 `D8-DF` (le runtime n'en couvre qu'une partie ; peut rester au repli interpréteur).
- Le décodeur devra aussi accepter le mode plat (ne plus refuser le franchissement de
  64 Kio) et rester indépendant du bus ; EIP, segments, GDT/LDT, `CR0`, mémoire, ports,
  IRQ, horloge et x87 appartiennent au futur émetteur/runtime.
- **386** : oui, le runtime vise le 386 protégé plat (PE=1, `default32`, `CR0` limité à
  PE/ET, `~0x11`, sans pagination, `dos_x86.c:901-906`). La liste ci-dessus est le minimum pour ce modèle ; la
  présence d'instructions 486+ ou hors du sous-ensemble `extended()` reste **à vérifier**
  sur les profils deepeel.

## Lire la couverture deepeel

`recompiler/include/m0boy/deepeel_cov.h` :

- Format texte : `bank offset flags hits [run]`, `bank/offset/flags/run` hexadécimaux,
  `hits` décimal ; lignes `#` ignorées ; en-tête
  `# deepeel <console> coverage v1 …` (`:1-4`, `:25-34`, `:43-46`).
- Drapeaux (`:14`) : `kExecuted=1`, `kEntered=2`, `kSpeculative=4`, `kData=8`,
  `kSuspect=16`, `kStart=32`. `hits`/`run` valent 1 par défaut ; `at()` donne
  `bank * 0x4000 + (offset & 0x3fff)` (`:16-22`) ; `played()` exclut spéculatif et données.
- `each_cov_line` lit toutes les lignes valides (`:36-41`). `each_cov_head` garde les
  lignes `kExecuted` non `kData` et, dès qu'un `kStart` existe, seulement les `kStart`
  (`:51-61`). Attention : le commentaire `:48-50` dit exclure `kSpeculative`, mais le code
  ne le teste pas — **à vérifier** si c'est voulu.
- Exemples : WonderSwan remplit `executed`/`starts` avec `each_cov_line`
  (`wonderswan/generator.cpp:100-109`) ; Mega Drive et NES vérifient l'en-tête puis
  utilisent `each_cov_head` (`megadrive/generator.cpp:93-104`, `nes/generator.cpp:64-86`).
  `build.cpp:122-151` lit aussi chaleur, données et suspects.
- Pour le DOS plat, `at()` suppose un adressage par banques de 16 Kio : le mapping des
  offsets de couverture vers l'image LE chargée (avant/après relocations) est **à vérifier**
  sur une sortie deepeel DOS ; il faudra un adaptateur explicite dans le générateur.

## Tests existants

- `dos_x86_test` (`CMakeLists.txt:137-139`) : bus plat 32 bits/SIB, `67` en mode 32 bits,
  REP, décalage, division, INT 21h et faute de segment (`tests/dos_x86_test.c:16-73`) ;
  x87 (`:75-89`) ; IRQ clavier (`:91-115`) ; horloge/audio/STK (`:117-174`) ; passage en
  mode protégé (LGDT, MOV CR0, saut lointain, imm32, `66`, HLT, boucle, AND 32/16 bits)
  (`:189-227`).
- Pas de test unitaire du décodeur x86 partagé : `tests/test_cpu_decoders.cpp` ne couvre
  que Z80/SM83/6502. Le décodeur est exercé indirectement par `wonderswan_end_to_end`
  (`CMakeLists.txt:410-413`, `tests/test_ws_e2e.py:44-80`) : natif et `--interp` doivent
  rendre les mêmes `run_hash`, `state_hash`, image et RAM, et sauter les attentes.
- `dos_host.c` n'émet pas de `run_hash`/`state_hash` (seulement EIP/ESP/état) ; il faudra
  en ajouter pour comparer l'oracle interpréteur et le code traduit.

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
   `tests/dos_fixture.py` ; `dos_end_to_end` passe. Limites : seules les images LE
   plates sont générées (MZ/COM réels restent à deepeel), et le décodeur x86 n'est
   pas encore branché dans ce générateur avant l'étape 5.
5. **Émetteur par régions** (modèle WonderSwan : découpage aux cibles de saut/appel/sortie,
   garde des octets d'origine, registres en variables C, drapeaux paresseux, RAM directe,
   budget d'événements/ports/IRQ) ; toute forme non traduite passe à l'interpréteur.
   Vérifier image/RAM/audio/hashes identiques et que `wonderswan_end_to_end` reste vert.
   **Fait (27 décembre 2026)** : `recompiler/src/system/dos/emitter.cpp` (décodeur partagé
   en mode plat) traduit les régions contiguës (128 instructions au plus) trouvées par le
   parcours statique depuis l'entrée et les têtes de couverture deepeel lue par
   `m0boy/deepeel_cov.h` (fichier → adresse invitée via le chargement LE du générateur).
   Sous-ensemble traduit : ALU 8/32 bits (`00-3d`, `04/05`…, `80/81/83`, `a8/a9`, `test`),
   `mov` (`88-8b`, `b0-bf`, `c6/c7`), `lea`, `inc/dec` (`40-4f`, `fe/ff` /0 /1), `push/pop`
   (`50-5f`, `68/6a`), `jcc` (`70-7f`, `0f 80-8f`), `jmp/call/jmp rel` (`e8/e9/eb`), `ret`
   (`c2/c3`), drapeaux `clc/stc/cmc/cld/std/cli/sti/nop`, `movzx/movsx` (`0f b6/b7/be/bf`).
   Les registres et `eflags` restent dans les variables C de la région ; chaque entrée est
   gardée par les octets de son instruction (`dos_gen_guard`) ; les accès mémoire passent
   par la RAM directe du bus et les limites de segment (`dos_gen_mem_ok`), avec repli sur
   l'interpréteur si l'octet gardé change ou si la région n'est pas en mode plat
   (`cr0.PE`, `CS.default32`, `CS.base=0`, `SS.default32`). Le bus horloge est appelé avec
   le compteur de ticks et l'EIP mis à jour ; pour `dos_services_clock` le garde de bloc
   (`DOS_AUDIO_CHUNK_STEPS`) est appliqué dans `dos_gen_after` — observation identique,
   testée par les empreintes.
   Formes laissées à l'interpréteur (`dos_x86_execute`) : préfixes `66/67`, `rep`/chaînes,
   `int`, ports `in/out`, x87, transferts lointains et indirects, `mul/div`, décalages,
   `loop/jcxz`, tout opcode hors du sous-ensemble. Le option `--interp` du même binaire
   reste l'oracle.
   Vérification : `dos_end_to_end` (`tests/test_dos_e2e.py`) construit les projets
   interpréteur, natives avec couverture et sans couverture, puis compare au harnais
   `dos_host` : `steps=650 EIP=000100aa status=1 video=13 run_hash=95b94a2b
   state_hash=cb868ff0ea198e84 audio_hash=cbf29ce484222325`, RAM et PPM mode 13h
   identiques ; le même binaire natif avec `--interp` redonne les mêmes empreintes.
   `wonderswan_end_to_end` reste vert. Limite mesurée : les attentes de l'interpréteur
   `dos_x86_run` (boucles d'attente) ne sont pas encore sautées par les régions ; le
   parcours généré utilise une instruction par pas hors région.
6. **Boucle de couverture et mesure** : `M0_COVERAGE=1` signale les têtes interprétées au
   format deepeel ; recompiler avec la couverture cumulée et revérifier les hashes. Ne
   chiffrer les gains qu'ensuite (observations `perf`, jamais des mesures matérielles).
   **Fait (27 décembre 2026)** : dans `dos_gen_host.c`, `M0_COVERAGE=FICHIER` (ou `=1` →
   `<hôte>.partial.cov`) écrit l'en-tête `# deepeel dos coverage v1…` puis une ligne
   `bank offset flags hits run` (`flags=21`, 5 colonnes) par tête interprétée, suivie de
   `# rom OFFSET` ; la forme linéaire du noyau générique est respectée (`bank = offset
   >> 14`, `offset` = index physique complet). `tests/test_dos_e2e.py` exécute le hôte
   natif sans profil avec `M0_COVERAGE`, relit le fichier, régénère avec `--coverage` et
   compare empreintes et RAM : identiques, 11 lignes de repli / 39 instructions
   traduites sur la fixture de 100 itérations.
   Mesure `perf stat -e instructions:u` sur la fixture `tests/dos_fixture.py` avec
   `loop_count=1000000` (6 000 050 pas invités, arrêt `INT 21h`, mêmes `run_hash`,
   `state_hash`, `audio_hash` pour les trois hôtes) :
   - hôte généré `--interp` (oracle) : 2 093 926 639 instructions, soit 349,0 par pas ;
   - `dos_host` (interpréteur existant, boucle optimisée) : 1 845 733 001, soit 307,6 ;
   - hôte natif à régions (couverture deepeel) : 510 548 992, soit 85,1 par pas
     (**−75,6 %** contre l'oracle généré, **−72,3 %** contre `dos_host`).
   Ce sont des observations de l'outil sur cette machine, pas une mesure matérielle.

### Limites restantes

- Seules les images LE/DPMI plates sont recompilées ; MZ/COM réels restent à l'hôte
  interprété de deepeel.
- Le sous-ensemble traduit laisse à l'interpréteur `66/67`, `rep`/chaînes, `int`, ports,
  x87, transferts indirects/lointains, `mul/div`, décalages et `loop/jcxz`.
- Les attentes reconnues par `dos_x86_run` ne sont pas encore sautées par les régions
  générées ; le budget de pas d'une région est exact, mais le repli interpréteur est
  appelé instruction par instruction.
- Les segments non plats ou un `CS.base` non nul repassent à l'interpréteur ; les accès
  mémoire gardent néanmoins le contrôle des limites de segment du modèle plat.
- Question ouverte : le coût par pas natif (85 instructions hôte) reste dominé par les
  contrôles de segment/registres locaux et l'écriture mémoire générée ; une passe de
  budgets d'évènements et de boucles d'attente devra être comparée avant toute
  affirmation de portage natif complet.
