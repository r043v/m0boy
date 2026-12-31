# Plan — base commune de reconnaissance de motifs

**Contexte permanent.** Lire ce fichier avant de toucher à un détecteur de motif (attente, temporisation, copie,
remplissage) dans un recompilateur ou un runtime de m0boy, et le mettre à jour avec le changement.

## 0. Règles de conduite

- **Une étape à la fois.** Une étape = une case de la section 7. À la fin de chaque étape, même partielle ou bloquée :
  mettre à jour l'état (section 8) et le journal (section 9), puis **faire une pause** : la session peut s'arrêter là
  et être vidée, la suivante reprend avec ce seul fichier.
- **Plan tenu à jour.** Une découverte qui contredit le plan corrige le plan avant le code. L'état et la « prochaine
  action » doivent toujours être vérifiables par une commande.
- **Commit et push à chaque avancée majeure** (étape finie, cible migrée, divergence comprise), avec la
  documentation dans le même commit. Seulement les fichiers de l'étape, jamais de ROM ni de sortie de jeu.
- **Tests de l'étape seulement** (section 6) ; la suite complète à la fin d'un lot de migration.
- Toute divergence se traque avec `deepeel desync`, et ce que la traque fait à la main doit ensuite entrer dans desync.

## 1. Problème

Chaque recompilateur a ses propres détecteurs. Une amélioration faite pour une console ne profite pas aux autres, et
chaque copie a ses trous : le cœur SM83 reconnaît les temporisations à compteur 8 et 16 bits, le 6502 NES ne
reconnaît que l'attente sur `$2002`, le 68000 trois formes de test.

## 2. Inventaire de départ (relevé le 31/12/2026)

| Cible | Où (`recompiler/src/`) | Reconnaît | Effet |
|---|---|---|---|
| GB, GBC | `codegen/meta_emitter.cpp` `detect_spin_loops`, `spin_effects` | attente avec sorties ; temporisation à compteur DEC 8/16 bits ; au plus une lecture qui varie avec le temps ; rien d'autre porté d'un tour à l'autre | tours comptés d'un coup (mode non précis) |
| Z80 (SG, SMS, GG, MSX, NGP son, MD son) | `cpu/z80/translate.cpp` `detect_port_waits` | attente sur `IN` ou RAM surveillée ; boucle courte sans écriture par pointeur ; exclut les boucles purement registres | portage : saut à l'évènement suivant |
| NES | `system/nes/emitter.cpp` `detect_waits` | branche arrière, lecture et test seulement, doit lire `$2002` ; `JMP` sur soi | portage |
| PC Engine | `system/pce/emitter.cpp` `detect_waits`, `poll_head`, `poll_bytes` ; repris à l'exécution dans `targets/pce/runtime/huc6280.c` | lecture zp/abs sans écriture ; `JMP` sur soi | portage |
| SNES | `system/snes/emitter.cpp` `port_wait_loop` puis remplacement par expression régulière ; `spx_emitter.cpp` (SPC700, `s9x_idle_skip`) | lecture et test seulement | `SNES_PORT_WAIT()` |
| WonderSwan | `system/wonderswan/emitter.cpp` `detect_wait_loops` | liste d'opcodes x86 idempotents (conditions redondantes et contradictoires sur `08-0B` et `20-23`, à éclaircir) | période comptée |
| DOS | `system/dos/emitter.cpp` `detect_waits`, `emit_wait_skip` | corps sans effet ; l'égalité des registres entre deux tours est vérifiée à l'exécution | tours sautés dans le bloc audio |
| 68000 (MD, Neo Geo, son Saturn) | `targets/m68k/runtime/m68k_time.h` `m68k_idle_loop`, `m68k_wait.h` `m68k_wait_decode` ; options dans `cpu/m68k/emitter.cpp` | `TST`, `BTST #n`, `CMPI` sur adresse absolue ; compteurs `ADDQ` et `CLR` à l'exécution | tours comptés, deux tours de marge |
| NGP (TLCS-900) | `system/ngp/emitter.cpp`, `ngp_rt_idle` | décidé à l'exécution sur les sauts arrière | retour à la boucle de trame |
| Saturn (SH-2) | `saturn_port.h` `idle_loop`, `wait_loop`, `wait_loops` | flot de données sur les registres (gen/kill/live), catégorie selon le registre matériel lu | attente jusqu'à un évènement extérieur ; inventaire `port_waits.txt` |
| GBA | `system/gba_aot.cpp` `thumb_poll`, `arm_poll` | boucle de lecture ARM/Thumb, invariante ou itérée | évènement suivant, ou boucle en C avec soupape |
| GP32 | `system/gp32_aot.cpp` (`port_spins`) | pas de motif : soupape au bout de 4096 tours | rend la main |
| M0+ | `system/m0plus/generator.cpp` | `ldr ; cmp #n ; bcond` sur un mot de RAM | `idle_spin` |
| Vectrex (6809) | `system/vectrex/emitter.cpp` | lecture possible de l'IFR du VIA ; comparaison des registres à l'exécution | tours sautés |
| SG-1000 | `system/sg1000/emitter.cpp` `polled_ram` | fournit seulement la zone RAM surveillée au Z80 | — |

Déjà commun, en aval seulement : `targets/common/runtime/m0_idle.h` (compte des tours), `m0_copy`, `m0_divide`.
Aucune cible ne reconnaît les copies et les remplissages comme motif commun.

## 3. Cible

Trois pièces, dans `recompiler/` pour l'analyse et `targets/common/` pour l'exécution.

### 3.1 Description neutre d'une instruction

Chaque décodeur fournit, par instruction, sans dépendance à sa console :

```cpp
struct PatternIns {
    uint32_t at, next, target;            // keys of the translator, not bus addresses
    Flow flow;                            // seq, jump, cond, call, ret, stop, other
    uint64_t reg_read, reg_write;         // registers and flags, one bit each, per ISA
    MemAccess mem[2];                     // read/write, width, address form, nature
    uint16_t cycles, cycles_taken;        // ignored by port mode
    Effect effect;                        // none, interrupt mask, port I/O, bank switch, stack, unknown
};
```

`MemAccess.nature` : `rom`, `ram`, `device_stable` (ne change qu'à un évènement), `device_timed` (varie avec le temps),
`device_effect` (la lecture agit), `unknown`. La nature vient de l'adaptateur de la machine, pas du décodeur CPU.

**Ce qui n'est pas décrit est `unknown`, et `unknown` interdit tout raccourci.**

### 3.2 Un seul analyseur de boucles

`recompiler/src/patterns/` : à partir des `PatternIns` d'une région, il cherche les boucles (branche arrière, corps
droit avec sorties) et calcule par flot de données ce qui est porté d'un tour à l'autre. Il rend un motif :

| Motif | Condition | Paramètres |
|---|---|---|
| `wait_forever` | saut sur soi | — |
| `wait_event` | rien de porté, aucune écriture, lectures `ram`/`device_stable` | lectures surveillées |
| `wait_timed` | idem avec une seule lecture `device_timed` | lecture, position dans le tour |
| `delay` | un compteur seul porté, sans lecture variable | compteur, largeur, pas |
| `wait_counted` | `wait_event` avec des compteurs que rien d'autre ne lit | compteurs |
| `fill` | une écriture à pointeur qui avance, valeur invariante, compteur | destination, longueur, largeur |
| `copy` | lecture puis écriture, deux pointeurs, compteur | source, destination, longueur, sens |

Il dit aussi **pourquoi** il refuse (comme `wait_loop` sur Saturn), pour le rapport.

### 3.3 Raccourcis à l'exécution

Dans `targets/common/runtime/m0_pattern.h`, construits sur `m0_idle.h` et `m0_copy` :

- `wait_*` : tours entiers jusqu'à l'évènement suivant ; la machine fournit l'horizon et la valeur stable ;
- `delay` : en fidèle, cycles et compteur d'un coup, bornés par l'horizon ; en portage, **la temporisation garde sa
  durée** (règle actuelle du Z80 : le jeu la veut) ;
- `fill`, `copy` : boucle C native si source et destination sont entièrement `ram`/`rom`, sans recouvrement ni
  franchissement de banque ; sinon l'exécution normale.

Le premier tour et le tour de sortie restent exécutés instruction par instruction : les drapeaux et registres de
sortie sont alors justes sans les recalculer.

## 4. Ce qui reste propre à chaque machine

L'adaptateur de la machine répond : nature d'une adresse, prochain évènement, banques, et pièges :

- Z80 et SM83 : une interruption n'est prise qu'après l'instruction qui suit `EI` ; `HALT` et le bug HALT du SM83 ;
- NES : la lecture de `$2002` efface le drapeau ; DMA OAM ; sprite 0 à l'intérieur d'une ligne ;
- SNES : lectures qui acquittent (`$4210`, `$4211`) ; HDMA ; dialogue avec le SPC700 ;
- 68000 : états d'attente du bus ; arbitrage Z80 ;
- x86 : segments, préfixes, `REP` déjà natif ;
- SH-2 : créneau de retard, cache, second SH-2 qui écrit pendant l'attente ;
- tous : DMA ou second CPU écrivant la mémoire surveillée → nature `device_timed`, ou refus.

Si l'adaptateur ne sait pas répondre, pas de raccourci.

## 5. Modes

- **Fidèle** (`--meta-precise` et équivalents) : un raccourci est admis seulement s'il rend les mêmes `run_hash`,
  `image_hash`, `audio_hash` que sans lui.
- **Portage** : aucun comptage de cycles (`memscan docs/RECOMPILATION-PORTAGE.fr.md`) ; une attente va à l'évènement
  suivant. Une boucle non reconnue ne doit jamais tourner sans fin : soupape conservée.

## 6. Preuves exigées

Par cible migrée, avec les ROMs de fixtures et les bancs locaux (hors dépôt) :

1. **Relevé avant** : liste triée des motifs reconnus (adresse, type) et empreintes, gardée hors dépôt.
2. **Aucune perte** : tout ce que l'ancien détecteur reconnaissait l'est encore ; chaque écart est expliqué ici.
3. **Même résultat** : empreintes identiques avec et sans raccourci (fidèle) ; image et son identiques à `--interp`
   là où c'est déjà le cas (portage).
4. **Pas plus lent** : instructions par trame non augmentées (`docs/PERFORMANCES.fr.md`).
5. `ctest` de la cible ; les règles de `AGENTS.md` de la cible restent valables.

Tests unitaires de l'analyseur : `tests/test_patterns.cpp`, suites de `PatternIns` écrites à la main, au moins un cas
accepté et un cas refusé par condition du tableau 3.2.

## 7. Étapes

- [ ] **E0 — Relevés.** Option commune d'inventaire : chaque générateur écrit `patterns.txt` (adresse, type ou
      raison du refus) à partir des détecteurs **actuels**, sans changer le code généré. Relevés avant.
- [ ] **E1 — Analyseur.** `patterns/` avec `PatternIns`, motifs `wait_forever`, `wait_event`, `wait_timed`, `delay`,
      tests unitaires. Base : la logique de `detect_spin_loops` (la plus complète) et le flot de `saturn_port.h`.
- [ ] **E2 — Z80** (premier client : le plus de consoles). Adaptateur, comparaison des relevés, retrait de
      `detect_port_waits`.
- [ ] **E3 — 6502** (NES, PC Engine) puis retrait des deux détecteurs et de `poll_bytes` si le runtime peut lire la
      table générée.
- [ ] **E4 — SM83** (GB, GBC) : retrait de `detect_spin_loops`.
- [ ] **E5 — 65816 et SPC700** (SNES) : remplace le passage par expression régulière. Coordonner avec le plan son.
- [ ] **E6 — 68000** : l'analyse statique donne les formes, `m68k_wait.h` garde la vérification à l'exécution.
- [ ] **E7 — ARM** (GBA, GP32, M0+) ; GP32 gagne des motifs au lieu de sa seule soupape.
- [ ] **E8 — SH-2, x86, V30MZ, TLCS-900, 6809.**
- [ ] **E9 — `fill` et `copy`** dans l'analyseur et `m0_pattern.h`, activés cible par cible avec mesure.
- [ ] **E10 — Bouclage.** Plus aucun détecteur propre à une cible ; rapport commun « motifs reconnus / refusés » ;
      `AGENTS.md` : tout nouveau motif s'ajoute à l'analyseur, jamais dans un émetteur.

Une cible dont le détecteur actuel reconnaît un cas que l'analyseur ne sait pas exprimer **étend l'analyseur** ;
elle ne garde pas un second détecteur.

## 8. État

- Plan écrit le 31/12/2026. Aucune étape commencée.
- **Prochaine action** : E0, en commençant par le Z80. Vérification : générer deux fois le même projet, avec et sans
  inventaire, et comparer les sources (`diff -r`, identiques hors `patterns.txt`).

## 9. Journal

- 31/12/2026 — inventaire des détecteurs (section 2), à partir de la lecture du code ; aucun code modifié. Les lignes
  GP32 et SG-1000 viennent d'une recherche par mots-clés et sont à confirmer en E0.
