# Neo Geo — HLE BIOS : état, faits et plan de travail

Document de travail du 2026-12-07. Il remplace, pour la partie HLE, les
affirmations optimistes de `deepeel/docs/NEOGEO-SYNC.fr.md` et sert de contexte
pour la suite : ce qui marche, ce qui est prouvé, ce qui est faux, et par quoi
commencer.

Le HLE vit dans **m0boy** (`targets/neogeo/runtime/neogeo_bios_hle.c`), pas dans
deepeel. Le BIOS réel reste la référence de synchronisation ; le HLE est la
voie de livraison (aucune image BIOS SNK expédiée).

## 1. Résumé exécutif

- **P0 est fait** : `H_RETURN` (`$C00444`) n'est plus un `rts` générique. Il
  saute à `$C112D2`, et `$C112D2` + le handshake VBlank `$C1870C` sont
  maintenant du **code 68000 invité** placé aux adresses BIOS réelles de l'image
  synthétique. Le hand-off s'exécute donc sur le CPU, traverse la frontière de
  trame comme le vrai BIOS et ne part plus à `0`.
- **Correction de mesure importante (2026-12-07)** : le comparateur
  `snapshot_diff` de l'hôte traitait un écart négatif (`real < hle`) comme
  « égal ». Toutes les mesures « bit-identique » d'avant ce correctif étaient
  donc fausses dès que le premier octet divergent baissait. Après correctif, au
  point de hand-off (trame 285/286), la **WRAM, la SRAM et la palette sont
  identiques**, mais l'état n'est pas encore bit-identique : les registres CPU
  de travail, `board.cycle` et les registres YM diffèrent encore. Le hand-off
  invité doit donc être complété (dispatch réel, cycles exacts) pour retrouver
  la parité complète.
- Deux vrais bugs de transcription du HLE ont été trouvés et corrigés grâce à
  ce correctif : le second enregistrement du lecteur de porte utilisait `0xFF`
  au lieu de `~P2` (`wram+00FD9C..9F`), et les compteurs son-latch/l horloge
  BIOS utilisaient `$D00014/$D0007D` au lieu des vraies adresses
  `$D00038/$D0005D` calculées depuis `a4=$D08000` (ce qui écrasait la chaîne
  « BACKUP RAM OK ! » en SRAM). WRAM/SRAM concordent maintenant à la trame 0.
- La cause n'est pas « l'état gelé est périmé » : les blobs commités sont
  **identiques** à un freeze frais (vérifié pour euro et euro-s1 sur Metal
  Slug). Le problème était le hand-off et deux transcriptions, pas les blobs.
- L'état gelé est capturé **à la fin de la trame** qui contient la première
  exécution cartouche, pas à l'instruction de hand-off. C'est acceptable pour
  Metal Slug et Top Hunter (le hand-off a lieu dans la même trame), mais c'est
  fragile et dépend de la cartouche. Le nom `game entry pc` de l'hôte est
  trompeur : c'est la première exécution cartouche, souvent le handler VBlank.
- Le contrôle actuel compare le HLE depuis l'état gelé au BIOS réel déjà
  hand-offé : il valide la **reprise**, pas le boot complet depuis le reset.
  La route « sans état gelé » (§5, P2) reste à faire.
- Décision recommandée : garder le BIOS réel comme référence, capitaliser sur
  le hand-off invité maintenant exact, puis remplacer l'état gelé par un boot
  HLE depuis le reset (ou, à défaut, un boot BIOS réel à l'exécution comme pont
  de sync). L'état gelé ne doit pas être la livraison finale.
- **Outillage de mesure (2026-12-07)** : deepeel capture désormais le boot réel
  complet (282 trames, sans budget d'exploration) et `deepeel desync events
  --summary` liste ce que le BIOS accomplit avant le hand-off : hand-off
  `f280 $0008F6` cycle 56 752 214, écritures de la page contrat
  (`$10FD80/$10FD81/$10FE8C`), palette, IRQ et changements de banque. C'est la
  spécification à rejouer dans le HLE.

## 2. Modèle HLE actuel

### 2.1 Image BIOS synthétique

`ng_bios_hle_enable()` remplace la région BIOS par une image de 128 Kio
(`$C00000-$C1FFFF`) :

- table d'appels `$C00402-$C004DA` remplie de `rts` de sûreté ;
- vecteurs d'exception vers un stub `rte` partagé `$C0000400` ;
- entrée `sp=$100000F3`, `pc=$C0000204`.

Aucun octet du BIOS SNK n'est embarqué. Le HLE intercepte les entrées de la
table d'appels dans `main_start()` quand `exec_domain == NG_BIOS` :
`ng_bios_hle_step()` sert l'entrée et positionne `md_trace.handled`.

### 2.2 Variantes

`variants[]` dans `neogeo_bios_hle.c` : 16 variantes MVS/AES, avec le nom MAME
(la clé TASVideos), le membre BIOS réellement sélectionné par la table CRC de
`neogeo_rom.c`, et les capacités (`mvs`, `calendar`, `cd`).

> **Correction (2026-12-07).** L'ancien tableau annonçait `euro → sp-e` et
> `euro-s1 → sp-s2` : c'était faux, d'un cran. La clé `--bios-key` sélectionne
> la puce par CRC, et le CRC de `euro` est `9036d879` = **`sp-s2.sp1`**, celui de
> `euro-s1` est `c7f2fa45` = **`sp-s.sp1`**. Seule `sp-s2.sp1` a été validée
> bit-identique par le différentiel ; c'est donc elle, et elle seule, qui sert
> de référence de synchronisation. `--bios-key euro` = `sp-s2.sp1`.

| variante | puce BIOS (CRC) | usage |
|---|---|---|
| `euro` | `sp-s2.sp1` (`9036d879`) | défaut HLE, **référence de sync** |
| `euro-s1` | `sp-s.sp1` (`c7f2fa45`) | euro sans logo |
| `asia-mv1c` | `sp-45.sp1` (`03cc9f6a`) | BIOS asie |
| `asia-mv1b` | `sp-s3.sp1` (`91b64be3`) | BIOS asie |
| `us` | `sp-u2.sp1` (`e72943de`) | BIOS US |
| `us-e` | `sp-e.sp1` (`2723a5b5`) | BIOS US |
| `us-v2` | `sp1-u2` (`62f021f4`) | BIOS US |
| `us-u4` | `sp1-u4.bin` (`1179a30f`) | BIOS US |
| `us-u3` | `sp1-u3.bin` (`2025b7a2`) | BIOS US |
| `japan` | `vs-bios.rom` (`f0e8f27d`) | BIOS japonais |
| `japan-s2` | `sp-j2.sp1` (`acede59c`) | BIOS japonais |
| `japan-s1` | `sp1.jipan.1024` (`9fb0abe4`) | BIOS japonais |
| `japan-mv1b` | `japan-j3.bin` (`dff6d41f`) | BIOS japonais |
| `japan-j3a` | `sp1-j3.bin` (`fbc6d469`) | BIOS japonais |
| `japan-mv1c` | `sp-j3.sp1` (`486cb450`) | BIOS japonais |
| `japan-hotel` | `sp-1v1_3db8c.bin` (`162f0ebe`) | BIOS hôtel |

`--bios-key` choisit la puce de sécurité / le programme BIOS réel ;
`--bios-hle= VARIANTE` choisit la variante HLE. **Les deux doivent matcher**
pour un `--bios-check` significatif : sans clé, l'hôte boote `us-v2` et
l'armement diffère de 4 cycles (faux « divergé trame 0 »).

### 2.3 État de boot reconstruit en C (plus d'état gelé)

Depuis le 2026-12-08, `ng_bios_hle_boot()` ne charge plus aucun blob : il
**calcule** en C l'état exact du hand-off `jmp $122` à partir des constantes du
BIOS (image synthétique, vecteurs, table d'appels) et des données d'en-tête de
la cartouche. `neogeo_bios_boot.h` n'est plus inclus ni consulté ; l'état n'est
pas une copie mémoire, c'est une construction reproductible pour n'importe
quelle cartouche.

`boot_from_cart()` :

1. réinitialise la machine au cycle zéro, installe l'image BIOS synthétique et
   les vecteurs d'exception ;
2. remplit la VRAM du motif de boot réel (voir le journal du 2026-12-08), la SRAM des valeurs
   vierges par page et la page de travail WRAM (`$FD80..$FEF3`) ;
3. lit le pointeur de titre dans l'en-tête cartouche (`$11E`, sélectionné par
   la révision BIOS `$C00401 = 2`), en déduit le décalage physique
   (`(tp & 0xFFFFF) + (tp >= 0x200000 ? p_bank : 0)`), copie le titre de
   16 octets en SRAM `$2A0` et **décode le soft-DIP** des 16 octets qui le
   suivent vers `$FD88..$FD90` ;
4. pose les registres CPU du hand-off (`d0=0, d1=0x80, d7=0xffff`,
   `a0 = tp + 0x22`, `a1=$10FD96`, `a2=$D00124`, `a3=$10FD00`, `a4=$D08000`,
   `a5=$10F300`, `a6=$C11B3E`, `a7=$10F300`), `sr=$2704`, les registres
   LSPC/board (`sys=0xA6`, `vaddr`, `vmod`, `vmode`, `anim`, banques M,
   `board_io[24]=0xDF`, `board_io[32]=0xFF`, DIP `0xFF`), et la phase série
   uPD4990A (`rtc_pulse_origin`, `rtc_data_origin=56022228`,
   `rtc_half_period=1464`) ;
5. se place à la fin de la trame 279, cycle
   `279 * NG_FRAME_CYCLES + 188332 = 56 756 140` (le vrai hand-off), puis
   exécute une trame `ng_frame()` pour atteindre la trame 280, cycle
   `56 770 562`, comme la référence réelle. `ng_bios_hle_offset()` renvoie donc
   280 : une trame de film F se planifie sur la trame machine F-280.
   Ces chiffres datent d'avant le déplacement de la frontière de trame : le code
   actuel finit à la trame 281 (cycle `56 954 900` sur Metal Slug), valeur que
   rend `ng_bios_hle_offset()`. Toujours lire l'offset par cette fonction ;
   l'écart n'a pas été remesuré contre le vrai BIOS.

`ng_bios_hle_set_timeline()` permet aux outils de replacer explicitement cette
frontière. `H_RETURN` force `$10FD81 = 0` avant de sauter à `$C112D2` : le
service `SYSTEM_RETURN` demande normalement le menu BIOS (requête 1), dont le
gestionnaire n'est pas transcrit dans l'image synthétique ; la livraison HLE
choisit donc le chemin de lancement direct (requête 0, « pas de menu »).

**Sans image BIOS.** `ng_cart_load(..., bios = NULL, ...)` construit une
fenêtre BIOS de 128 Kio à zéro plus des `sfix`/`lo` factices ; l'hôte accepte
`neogeo_host CART --bios-hle=euro` sans troisième argument. Le HLE livre la
cartouche sans qu'aucun octet SNK ne soit présent, ni dans le dépôt ni à
l'exécution.

`--bios-freeze` reste un outil de **mesure** : il capture un `NgSnapshot`
(préfixe NGB3) pour comparer le boot reconstruit au vrai BIOS, mais n'est plus
une entrée du HLE. `--check-blob` est supprimé (message explicite). Format NGB3
de la capture :

```
offset 0   : "NGB3"
offset 4   : u64 LE cycle board
offset 12  : u64 LE frame
offset 20  : u64 LE frame_phase
offset 28  : NgSnapshot brut (221 624 octets)
total      : 221 652 octets
```

Pour mémoire, l'ancien état gelé (`neogeo_bios_boot.h`, ~354 809 lignes,
32 blobs = 16 variantes × 2 cartouches, CRC `0x336859a4` Top Hunter et
`0x3aba33bc` Metal Slug) ne couvrait que ces deux jeux. Le fichier demeure
dans l'arbre comme archive historique mais n'est plus lu : la reconstruction
C couvre toute cartouche dont l'en-tête est lisible.

### 2.4 Services

Table interceptée (`hooks[]`) :

| adresse | service |
|---|---|
| `$C00402` | ENTRY |
| `$C00438` | SYSTEM_INT1 (IRQ1) |
| `$C0043E` | SYSTEM_INT2 |
| `$C00444` | SYSTEM_RETURN |
| `$C0044A` | SYSTEM_IO |
| `$C00450` | CREDIT_CHECK |
| `$C00456` | CREDIT_DOWN |
| `$C0045C` | READ_CALENDAR |
| `$C00462` | SETUP_CALENDAR |
| `$C00468` | CARD |
| `$C0046E` | CARD_ERROR |
| `$C00474` | HOW_TO_PLAY |
| `$C0047A` | RTS |
| `$C004C2` | FIX_CLEAR |
| `$C004C8` | LSP_1ST |
| `$C004CE` | MESS_OUT |
| `$C004D4` | CONTROLLER_SETUP |
| `$C004DA` | RTS |

`SYSTEM_INT1` (`$C11646`) est le gros morceau : ack `$3C000C=4`, watchdog
`$300001`, test `$10FEE3`, `movem.l d0-d7/a0-a6,-(a7)` (15 longwords sous le
pointeur de pile), MESS_OUT, SYSTEM_IO, `clr.b $10FE8C`, `addq.b
$1,$10FEE4`, `rte`. Les services sont facturés avec les cycles de la table
`m68k_time.h` ; certains chemins sont approximés (`+100 cycles`,
`+20 instructions`) et le dit `TRACE_UNPORTED`.

Page contrat WRAM utilisée par le BIOS et les jeux :

- `$10FD80` bit 7 : handshake BIOS/jeu ;
- `$10FD81` : `user_request` (3 = demande de lancement) ;
- `$10FD82` : compteur / état de session ;
- `$10FD98-$10FD9F` : miroirs des ports d'entrée ;
- `$10FDAF-$10FDB4` : décision (start/crédits) ;
- `$10FDDA-$10FDDB` : compteur de crédits BCD ;
- `$10FEDC-$10FEDF` : miroirs / fronts ;
- `$10FEE1` : attente de crédit ;
- `$10FEE3` : inhibiteur du chemin movem/MESS_OUT ;
- `$10FEE4` : compteur de VBlank.

### 2.5 Décalage temporel

`ng_bios_hle_offset()` renvoie `frame` et `cycle` du snapshot gelé. Exemples
mesurés (euro, mslug/tophuntr) :

| cartouche | variante | offset | cycle |
|---|---|---|---|
| Metal Slug | `euro` | 280 trames | 56 770 562 |
| Metal Slug | `euro-s1` | 280 trames | 56 770 566 |
| Top Hunter | `euro` | 280 trames | 56 770 568 |

Ce n'est **pas** la trame d'entrée du jeu : c'est la trame du freeze, une
trame après le hand-off réel. Le cycle exact permet à un runner de recaler un
film, mais le chemin TAS utilise aujourd'hui le profil de boot NGB2
(`--boot-profile`, trame 569), pas ce décalage.

### 2.7 Horloge RTC (uPD4990A)

Le calendrier est modélisé au cycle près (`rtc_date`, `rtc_write`) et part
d'une **époque fixe : 2010-01-01T00:00:00 UTC** (Unix `1262304000`, soit
`315619200` dans l'encodage interne du modèle, qui compte en jours depuis
2000-01-01), la même horloge que MAME/BizHawk pour les TAS d'arcade. Ce n'est
ni l'horloge de l'hôte ni une valeur lue au hasard : un rejeu TAS doit être
reproductible, donc le temps est une entrée du problème.

Ordre de priorité :

1. **`--rtc VALEUR` explicite** (hôte m0boy et deepeel). Formes acceptées :
   `YYYY-MM-DD`, `YYYY-MM-DDTHH:MM:SS`, une époque Unix décimale, ou `system`
   (horloge de l'hôte, pour le jeu libre uniquement).
2. **Le temps du film TAS** : le BK2 porte
   `SyncSettings.RTCSettings.InitialTime` ; deepeel l'applique tel quel.
   `UseRealTime` doit valoir `false`, sinon le film est refusé (un rejeu avec
   l'heure réelle n'est pas déterministe).
3. **Défaut** : 2010-01-01 UTC.

Côté m0boy, `NG_RTC` fait la même chose que `--rtc`. L'époque est estampillée
après le chargement du profil/bloc gelé (`ng_set_rtc_epoch`), donc elle
survit au snapshot de boot ; les lectures `READ_CALENDAR` ultérieures, déléguées
au vrai BIOS en mode différentiel, voient la nouvelle date.

```sh
# rejeu fidèle au film : rien à passer, l'InitialTime du BK2 est utilisé
deepeel neogeo explore mslug.zip --bios neogeo.zip --tas 9785S --bios-hle euro

# forcer une date (mise au point, comparaison)
neogeo_host mslug.zip neogeo.zip --bios-hle=euro --rtc 2015-06-15T12:34:56 --frames 120

# jeu libre : horloge de l'hôte
deepeel neogeo explore mslug.zip --bios neogeo.zip --rtc system
```

## 3. Faits mesurés (2026-12-07)

### 3.1 Ce que `--bios-freeze` capture réellement

`neogeo_host --bios-freeze` :

```c
while (!watch.armed && f < 600 && ng_frame(m)) ++f;
int ok = watch.armed && write_freeze(m, freeze_path);
```

`freeze_observe()` arme au premier `NG_EXEC` cartouche (`e->address >= 0x80`)
et peut dumper l'état à cet instant (`NG_FREEZE_ENTRY`), mais le fichier NGB3
est écrit **après** la boucle, donc à la fin de la trame. L'état NGB3 n'est
donc pas l'état de la première instruction cartouche.

Metal Slug (euro) :

| état | trame | cycle board | PC | a7 | SR |
|---|---:|---:|---|---:|---:|
| reset | 0 | 0 | `C00402` | `10F300` | `2700` |
| premier EXEC cartouche (dump entrée) | 279 | 56 752 214 | `08FC` | `10F2F6` | `2104` |
| freeze NGB3 | 280 | 56 770 562 | `089E` | `10F2FC` | `2004` |

Le freeze est 18 348 cycles après le premier EXEC cartouche. Il est dans la
routine de clear RAM du **jeu** (`$868`, appelée depuis `$85E`), pas dans le
BIOS : le hand-off BIOS a déjà eu lieu.

Top Hunter (euro) :

| état | trame | cycle board | PC | a7 | SR |
|---|---:|---:|---|---:|---:|
| premier EXEC cartouche | 279 | 56 752 202 | `0E6E` (dump) | `10F2F6` | `2104` |
| freeze NGB3 | 280 | 56 770 568 | `DA8E` | `10F2FC` | `2704` |

### 3.2 Séquence de boot réelle (Metal Slug)

- Vecteurs CPU dans le P ROM cartouche à `$000000` : SP `$10F300`, PC
  `$C00402`.
- Le BIOS boote ; la première exécution cartouche est le handler VBlank à
  `$0008F6`, trame 279, cycle 56 752 214. Ce handler teste `$10FD80` bit 7 :
  si le bit est clair, il saute à `$C00438` (SYSTEM_INT1 du BIOS) ; sinon il
  exécute le handler jeu `$0906`.
- Le BIOS saute dans le jeu par `$C112CE: jmp $122.w`, trame 279, cycle
  56 756 130. `$122` est `jmp $7CC.l`.
- `$7CC` : `lea $8F2(pc),a0` (callback VBlank = `rts`), `bclr.b #7,$10FD80`,
  `move.w #7,$3C000C`, masque SR, lit `$10FDAE`, saute par la table `$7FC`.
- Le jeu appelle ensuite son helper de clear RAM `$868` (clear
  `$100080-$10E48C`), d'où le freeze à `$89E`.
- Après le clear, le jeu appelle `$C00444` (SYSTEM_RETURN). Le vrai BIOS
  exécute `$C112D2` :

```
C112D2: move.b #$FF,$10FEE1
        move.w #$4000,$3C0006
        bclr.b #7,$10FD80
        move.b d0,$300001          ; watchdog
        move.w #$7,$3C000C
        move.w #$2000,SR
        jsr $C1870C                ; $10FE8C=1, attend 0 (handshake son)
        move.b d0,$3A0003
        lea $10F300,a7
        clear d0-d6/a0 ; d7=$1F
        clear palette $402000 (32*8 longwords)
        jsr $C18462                ; controller setup
        lea $10F300,a5
        clr.b $AC2(a5)             ; $10FDC2
        move.l #$10FF00,$ABE(a5)   ; $10FDBE
        jsr $C13A3C
        jsr $C1839A                ; LSP_1ST
        pea $C11142
        move.b $A81(a5),d0         ; $10FD81 user_request
        lsl.w #2,d0
        jmp table(pc,d0.w)         ; $C1137A
```

`$C11142` refait `a7=$10F300`, `bclr.b #7,$10FD80`, lit `$10FD81` et saute
par la table `$C11168` ; les handlers `$C11396/$C11432/...` finissent par
`jmp $122`. C'est la vraie routine de hand-off, pas un `rts`.

- Pour Metal Slug, `$C112D2` est appelé trame 285, cycle 57 827 240 (après le
  clear RAM du jeu). Pour Top Hunter, trame 280, cycle 56 951 902.

### 3.3 Ce que fait le HLE maintenant (P0 corrigé)

L'ancien `H_RETURN` exécutait un `rts` générique (`pop` de `[a7]`, `a7 += 4`).
Sur le chemin de hand-off la pile ne contient pas l'adresse de retour attendue :
pour Metal Slug, au freeze `a7=$10F2FC`, `[a7]=$00000862` (retour du
`bsr $868`), puis `[a7+4]=$00000000`. Après le clear, le `rts` allait à `$862`,
qui fait `jmp $C00444` ; le HLE popait `0` et le PC partait à `0`. C'était la
signature du bug (PC `0x000004` à la 6e trame mslug ; boucle `$C00444` sur
Top Hunter, 397 appels contre 1 côté réel).

Le HLE fait désormais :

1. `H_RETURN` (`$C00444`) facture le `jmp $C112D2.l` et pose
   `main.pc = $C112D2` — **aucun pop**.
2. `synth_rom()` copie à `$C112D2` une **réimplémentation 68000** de
   `SYSTEM_RETURN`, et à `$C1870C` le handshake VBlank. Ce sont les encodages
   canoniques des mêmes opérations, pas une copie de l'image SNK :
   - `move.b #$FF,$10FEE1`, `move.w #$4000,$3C0006`, `bclr #7,$10FD80`,
     watchdog `$300001`, `move.w #$7,$3C000C`, `move.w #$2000,SR` ;
   - `jsr $C1870C` : pose `$10FE8C=1` et boucle tant qu'il n'est pas à 0.
     C'est `SYSTEM_INT1` (servi par le HLE) qui le remet à 0 ;
   - `$3A0003=d0`, `a7=$10F300`, `d0-d6/a0=0`, `d7=$1F`,
     clear palette `$402000` (8 × `movem.l d0-d6/a0,-(a1)` par itération,
     `dbra`), puis `jmp $122` (entrée cartouche).
3. Comme ce code s'exécute sur le CPU, la boucle d'attente VBlank et le clear
   de palette traversent la frontière de trame **exactement** comme le vrai
   BIOS : le snapshot de fin de trame tombe au même endroit relatif (au milieu
   du clear palette, trame 285→286 pour mslug).

Cette étape ne modélise pas encore le dispatch de lancement réel
(`$C18462`/`$C13A3C`/`$C1839A`, tables `$C1137A`/`$C11168`) : elle saute
directement à `$122`. Pour mslug c'est suffisant et bit-identique sur 400
trames ; c'est à compléter pour les variantes/cartouches qui en dépendent.

Mesures après P0 (comparateur corrigé) :

| cartouche / variante | avant | après P0 + transcriptions |
|---|---|---|
| Metal Slug `euro` | 5 trames (mesure faussée) | WRAM/SRAM/palette identiques à la trame 0 ; CPU/cycles/YM diffèrent |
| Metal Slug `euro-s1` | 5 trames (mesure faussée) | idem euro (même cause) |
| Top Hunter `euro` | diverged at frame 0 | à re-mesurer avec le comparateur corrigé |

### 3.4 Divergence de pile : ce n'est pas « le HLE écrit moins »

`NG_PROBE_WRAM` journalise les écritures `$10F200-$10FF00` des deux machines.
Attention : `ng_poke()` (utilisé par les services pour le `movem` et les
écritures BIOS) **coupe l'observateur**. Les écritures HLE ne sont donc pas
visibles dans la sonde ; leur absence n'est pas une absence d'écriture.

Le vrai `SYSTEM_INT1` écrit 15 longwords (30 mots de 16 bits) sous `a7` :
`a7-4` (a6) jusqu'à `a7-60` (d0). La sonde les voit en writes 16 bits. Le HLE
écrit les mêmes 15 longwords avec `ng_poke`. La divergence observée
(`wram+00f2bc`, `+00f2c4`, `+00f2d8`, `+00f2db`, ...) est donc une divergence
de **registres ou de chemin**, pas de nombre d'écritures.

Dérive de cycles mesurée sur Metal Slug (euro, `--bios-check`) :

| trame comparée | dérive HLE-réel |
|---:|---:|
| 0 | -4 |
| 1 | +4 |
| 2 | +4 |
| 3 | +2 |
| 4 | 0 |
| 5 | +3 080 |

Le saut à +3 080 cycles coïncide avec le chemin `$C00444` divergent. Les
premières trames à ±4 cycles montrent aussi que les services ne sont pas
cycle-exacts au cycle près.

### 3.5 Blobs commités : pas de péremption

Vérifié le 2026-12-07 :

- `euro_p3aba33bc` : header `(cycle=56 770 562, frame=280, phase=0)` ;
  freeze frais identique, **0 octet de différence**.
- `euro_s1_p3aba33bc` : header `(56 770 566, 280, 0)` ; freeze frais
  identique, **0 octet de différence**.

L'ancienne note « les blobs commités sont périmés (cycle 56 770 566 vs
56 770 562) » venait d'un mélange de variantes (`euro` vs `euro-s1`), pas
d'une péremption. Ne pas régénérer les blobs en croyant corriger cela.

### 3.6 Capture du boot complet : budget de pas, pas plafond par trame

`deepeel neogeo explore … --dsy-boot 281` s'arrêtait après **202 trames** sur
281. La cause réelle n'était pas un plafond de 20 M pas/trame : la capture
consommait le **budget global d'exploration** (`cfg->max_total`, 5 M pas par
défaut) avant d'atteindre le hand-off. Le `frame_steps >= 20 000 000` de
`core_dsy_boot` était un garde-fou séparé, jamais atteint ici.

Corrigé dans deepeel (`018b1469`) : `core_dsy_boot` n'est plus borné par
`max_total` et `DEEPEEL_DSY_MAX_STEPS` règle le plafond par trame
(0 = illimité). Une capture complète de 282 trames (f1 → f282) passe
maintenant, et `desync events --summary` remonte le hand-off réel :
`f280`, adresse `$0008F6`, cycle 56 752 214 pour mslug/sp-s2.

### 3.7 Nouveaux points après le hand-off invité

- **Le comparateur de l'hôte était faux** : `snapshot_diff` renvoyait
  `(long)real - (long)hle`, et l'appelant testait `d >= 0`. Dès que le premier
  octet divergent avait `real < hle`, le résultat négatif était pris pour
  « aucun écart ». Conséquence : les succès « 5 trames » et « 400 trames »
  étaient des faux positifs. Corrigé : la fonction renvoie 1/0 et l'octet est
  rapporté indépendamment de son signe.
- **Deux vrais bugs HLE, trouvés par ce comparateur** :
  1. Le second enregistrement du lecteur de porte (`$10FD9A`) passait `0xFF`
     comme valeur courante au lieu de `~P2` (`$340000`). La vraie routine
     `$C18656` utilise `d4` après `swap`, c.-à-d. le port P2. Corrigé :
     `door_record_update(w + 0xFD9A, ~p2b)`. Avant, `$10FD9C..9F` et leur copie
     `$10FEF0..FEF3` restaient à `FF/10` au lieu de `00/07`.
  2. Les blocs « sound latch » et « horloge 60 trames » de `$C12xxx` sont
     adressés via `a4 = $D08000` avec des déplacements négatifs. Le HLE avait
     translaté `-$7FC8(a4)` en `$D00014` (au lieu de `$D00038`), `-$7FD4(a4)`
     en `$D00014` (au lieu de `$D0002C`), `-$7FA3(a4)` en `$D0007D` (au lieu de
     `$D0005D`), etc. Cela écrasait la chaîne SRAM « BACKUP RAM OK ! ».
     Corrigé : `$D00038/$D00039/$D0002C..2D` et `$D0005D/$D0005C/$D0005B/$D0005A`.
- Après ces corrections, à la trame de hand-off : **WRAM, SRAM, ZRAM, palette
  et VRAM sont identiques**. Les octets restants qui diffèrent sont
  `board.cycle` (dérive de quelques cycles), les registres CPU de travail
  (`main.d[]`) et les registres YM. Ce sont les traces du dispatch BIOS réel
  (`$C18462`, `$C13A3C`, `$C1839A`, tables `$C1137A`/`$C11168`) que le
  raccourci `jmp $122` ne rejoue pas. Pour une parité snapshot complète, il faut
  rejouer ce dispatch (cycles et registres compris).
- **Top Hunter** doit être re-mesuré avec le comparateur corrigé : l'ancien
  « diverged at frame 0 » peut être un vrai écart ou un faux négatif.

## 4. Causes racines

1. **`H_RETURN` faux.** `$C00444` n'est pas un `rts` : c'est `$C112D2`, le
   hand-off. Le `pop` générique envoie le HLE à `0` (mslug) ou le fait boucler
   sur `$C00444` (tophuntr). C'est la cause n°1 des échecs actuels.
2. **Capture du freeze à la fin de trame.** Le NGB3 est écrit après
   `ng_frame`, pas à l'instruction de hand-off. Pour mslug/tophuntr le
   hand-off est dans la même trame, donc le freeze reste un état de jeu
   valide ; mais le nom `game entry pc` est faux et une cartouche dont le
   hand-off tombe après la frontière de trame serait mal gelée.
3. **Services non cycle-exacts.** Les chemins `TRACE_UNPORTED` facturent
   `+100 cycles`, `+20 instructions` ; les premières trames dérivent de ±4
   cycles. La comparaison octet par octet exige le cycle près.
4. **Le contrôle valide la reprise, pas le boot.** `bios_check()` boote le
   réel jusqu'au premier EXEC cartouche puis compare N trames ; le HLE part
   du freeze. Il ne compare jamais « réel depuis reset » vs « HLE depuis
   reset ». Un boot HLE sans état gelé a besoin d'un contrôle dédié.
5. **Trace de boot complète : outillée.** Le blocage « 202/282 » venait du
   budget global d'exploration, pas d'un plafond par trame ; il est levé
   (`018b1469`). La capture DSY complète existe et `desync events --summary`
   donne la spécification événementielle du BIOS avant le hand-off. Le reste
   à faire est de **rejouer** ce dispatch dans le HLE, pas de le capturer.

## 5. Décision à prendre

Le propriétaire a demandé : « fonctionner sans état boot gelé ». Le P0 (hand-off
invité) est fait ; il reste à choisir la voie du boot autonome. Deux voies
techniques, à trancher :

### A. Boot HLE pur depuis le reset (recommandé pour la livraison)

Le HLE démarre à `$C00402` et rejoue le boot BIOS en C (ou via des services
de boot), jusqu'à `$C112D2` puis `$122`. Aucune image BIOS, aucun état gelé.
Le BIOS réel reste la référence de `--bios-check-boot`.

- Avantage : cohérent avec la livraison « tout le code invité recompilé »,
  aucune donnée SNK.
- Coût : modéliser les phases de boot (tests RAM/VRAM, checksums, init
  entrées/crédits, RTC, clear palette, hand-off). Le travail est borné mais
  réel ; la trace DSY complète du boot en est la spécification.
- Risque : le boot BIOS contient des boucles de test très longues ; il faut
  reproduire leurs effets observables et leur durée, pas chaque instruction.

### B. Boot BIOS réel à l'exécution (pont de sync)

Le HLE laisse le vrai BIOS booter depuis le reset jusqu'à `$C112D2`, puis
arme les services HLE. Aucun état gelé, exact par construction.

- Avantage : débloque immédiatement la sync sans état gelé ; le BIOS réel est
  déjà fourni par l'utilisateur (`neogeo.zip`).
- Inconvénient : ce n'est pas la livraison sans BIOS propriétaire. C'est un
  pont de validation, pas la cible.

### Recommandation

1. Corriger `H_RETURN`/`$C112D2` tout de suite (utile aux deux voies).
2. Garder l'état gelé uniquement comme **banc de calibration** le temps du
   boot HLE pur ; ne pas le considérer comme livrable.
3. Implémenter le boot HLE pur depuis le reset, valider avec un
   `--bios-check-boot N` qui compare réel et HLE **depuis le reset**.
4. Si le temps manque, utiliser la voie B comme pont de sync, mais laisser la
   voie A comme critère de livraison.

## 6. Plan de travail

### P0 — Hand-off `$C112D2` (fait, à compléter)

- `H_RETURN` saute à `$C112D2` au lieu de popper la pile.
- `$C112D2` et `$C1870C` sont du code 68000 invité aux adresses réelles :
  flags contrat, watchdog, SR, attente VBlank, reset pile/registres, clear
  palette, `jmp $122`.
- État mémoire (WRAM/SRAM/ZRAM/palette/VRAM) identique au hand-off.
- Reste de P0 : modéliser le dispatch réel (`$C18462`, `$C13A3C`, `$C1839A`,
  tables `$C1137A`/`$C11168`) pour les cycles et registres CPU/YM exacts, puis
  viser la parité snapshot complète.

### P1 — Freeze exact (si on garde le banc)

- Détecter le vrai hand-off (`$C112CE`/`$122` ou `$7CC`), pas le premier EXEC
  cartouche.
- Sauver l'état **à l'instruction** de hand-off, pas après `ng_frame`.
- Renommer le rapport `game entry pc` en `first cart exec` ; exposer
  séparément `handoff pc/frame/cycle`.
- Régénérer les 32 blobs séquentiellement (pas en parallèle : deux boots
  parallèles divergent de 19 octets, cf. commit `32dd323`).

### P2 — Boot sans état gelé

- ~~Capturer le boot complet en DSY événementiel~~ : fait (`018b1469`), le
  boot capture n'est plus borné par `max_total` et 282 trames sont capturées ;
  `/tmp/real282.dsy` + `deepeel desync events --summary` servent de référence.
- Enumérer les routines de boot BIOS et leurs effets observables :
  tests RAM/VRAM, checksums, init entrées/crédits, RTC, palette, hand-off.
- ~~Implémenter le boot HLE depuis le reset (voie A)~~ : fait le 2026-12-08.
  L'état du hand-off est reconstruit en C, sans blob ni image BIOS ; le
  lancement `neogeo_host CART --bios-hle=euro` ne demande plus de BIOS. Reste
  la parité complète de la campagne (121/170 sans faute sur 200 trames, voir le
  journal).
- Ajouter `--bios-check-boot N` : deux machines depuis le reset, comparaison
  octet par octet à chaque trame. La comparaison actuelle part du hand-off.
- ~~Supprimer `neogeo_bios_boot.h`~~ : le fichier n'est plus inclus ni lu ; le
  retirer de la livraison quand la parité de campagne sera complète.

### P3 — Validation

- 2000 trames bit-identiques par variante et par cartouche de la campagne.
- Vérifier les 16 variantes (ou justifier celles qui n'ont pas de blob).
- Refaire le comptage « 20 cartouches démarrent à 320 trames » avec un
  critère de PC/état, pas seulement le nombre de trames : mslug est un
  contre-exemple actuel (PC `0x4` à la 6e trame).
- Comparer les images et la WRAM, pas seulement le PC.

### P4 — Nettoyage / doc

- Mettre à jour `docs/NEOGEO.fr.md` et `deepeel/docs/NEOGEO-SYNC.fr.md`.
- Incrémenter la version dans `CMakeLists.txt` (m0boy) à chaque changement
  visible.
- Retirer ou garder les sondes `NG_FREEZE_ENTRY`, `NG_DUMP_RESET`,
  `NG_PROBE_WRAM`, `NG_HLE_TRACE`, `NG_HLE_OPS` : elles sont utiles, mais
  doivent rester derrière une variable d'environnement et documentées.

## 7. Commandes utiles

Build hôte (m0boy) :

```sh
cd /home/m/dev/m0boy
cmake --build build-nolto --target neogeo_host -j8
```

Freeze réel (Metal Slug, euro) :

```sh
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/mslug.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-key euro --bios-freeze /tmp/mslug-euro.ngb
```

Contrôle différentiel (5 trames = passe, 6 = divergence) :

```sh
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/mslug.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-hle=euro --bios-key euro --bios-check 6
```

Top Hunter :

```sh
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/tophuntr.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-hle=euro --bios-key euro --bios-check 5
```

Vérifier une entrée de la table que les jeux n'appellent pas d'eux-mêmes
(ici `CONTROLLER_SETUP`) : les deux machines reçoivent le même appel injecté à
la trame 300, et `NG_CHECK_CALL_STEP` l'exécute instruction par instruction
pour comparer le coût exact et les registres.

```sh
NG_CHECK_CALL=c004d4 NG_CHECK_CALL_FRAME=300 NG_CHECK_CALL_STEP=1 \
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/mslug.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-key euro --bios-hle=euro --check-armed --bios-check 305
# NG_CALL_STEP R c004d4: 14 steps, 158 cycles, d0=00000004 a2=380001 …
# NG_CALL_STEP H c004d4:  1 step,  158 cycles, d0=00000004 a2=380001 …
```

Sonde des écritures WRAM + trace des fetches BIOS :

```sh
NG_PROBE_WRAM=/tmp/probe.txt NG_HLE_TRACE=1 \
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/mslug.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-hle=euro --bios-key euro --bios-check 6
```

Dump de l'état au premier EXEC cartouche et au reset :

```sh
NG_FREEZE_ENTRY=/tmp/entry.bin NG_DUMP_RESET=/tmp/reset.bin \
./build-nolto/bin/neogeo_host \
  /home/m/Téléchargements/mslug.zip \
  /home/m/Téléchargements/neogeo.zip \
  --bios-key euro --bios-freeze /tmp/freeze.ngb
```

Capture DSY du boot complet (deepeel) :

```sh
cd /home/m/dev/memscan
./build/deepeel neogeo explore \
  /home/m/Téléchargements/mslug.zip \
  --bios /home/m/Téléchargements/neogeo.zip \
  --bios-key euro-s1 --bios-entry sp-s2.sp1 \
  --dsy-boot 282 /tmp/real282.dsy --dsy-events --dsy-no-image
```

Ce que le BIOS accomplit avant de donner la main au jeu :

```sh
./build/deepeel desync events /tmp/real282.dsy --summary
# → hand-off f280 $0008F6 cycle 56 752 214 ; page contrat, palette, IRQ, banques
```

Capture équivalente en HLE (pour comparer la sortie de boot) :

```sh
./build/deepeel neogeo explore \
  /home/m/Téléchargements/mslug.zip \
  --bios /home/m/Téléchargements/neogeo.zip \
  --bios-hle euro --dsy-boot 6 /tmp/hle6.dsy --dsy-events --dsy-no-image
```

`DEEPEEL_DSY_MAX_STEPS=0` lève le plafond de pas par trame (0 = illimité).

## 8. Artefacts

- Freeze frais : `/tmp/fresh-euro.ngb`, `/tmp/fresh-euro-s1.ngb`,
  `/tmp/fresh-top.ngb`.
- États dumpés : `/tmp/mslug.entry`, `/tmp/mslug.reset`, `/tmp/top.entry`.
- Sondes : `/tmp/probe-hle.txt`, `/tmp/probe-top.txt`,
  `/tmp/top-trace.txt`, `/tmp/realboot.txt`.
- Capture réelle complète : `/tmp/real282.dsy` (mslug/sp-s2, f1 → f282,
  ~98,5 M événements bus) ; trace du hand-off extraite : `/tmp/ho2.txt`
  (trames 284–292).
- BIOS désassemblé : `/tmp/ngbios/sp-s2.swap`, `/tmp/ngbios/mslug-p.bin`.
- Blobs : `targets/neogeo/runtime/neogeo_bios_boot.h`.
- Générateur : `tools/neogeo_bios_freeze.py`.

## 9. Questions ouvertes

- Le hand-off `$C112D2` suffit-il à lui seul à rendre mslug/tophuntr
  bit-identiques après 6 trames, ou les services `MESS_OUT`/`SYSTEM_IO` et les
  chemins approximés divergent-ils ensuite ?
- Quelle est la vraie trame d'entrée jeu pour le mapping d'un film TAS :
  `$C112CE` (trame 279) ou le freeze (trame 280) ? Le cycle exact est connu ;
  le chemin TAS actuel utilise le profil NGB2 à la trame 569, donc ce point
  concerne surtout le boot autonome.
- Les 16 variantes ont-elles toutes un intérêt de livraison, ou peut-on
  réduire la matrice ?
- Le boot HLE pur doit-il modéliser les tests RAM/VRAM du BIOS au cycle près,
  ou seulement leurs effets observables ? La réponse dépend de la tolérance
  de `--bios-check-boot` (octet par octet = il faut les effets exacts).

## 10. Journal

### 2026-12-07

- Vérifié que les blobs `euro` et `euro-s1` (mslug) sont identiques aux
  freezes frais ; l'hypothèse « blobs périmés » est retirée.
- Mesuré la séquence réelle : premier EXEC cartouche `$8F6` trame 279,
  hand-off `$C112CE` trame 279, freeze trame 280 dans le clear RAM du jeu.
- Identifié `H_RETURN`/`$C112D2` comme cause du crash mslug (PC `0x4` à la
  6e trame) et de la boucle tophuntr (397 × `$C00444` contre 1 côté réel).
- Mesuré la dérive de cycles (±4 puis +3 080) et la divergence de pile.
- Constaté le boot DSY arrêté à 202/282 ; la cause était le budget global
  d'exploration (5 M pas), pas un plafond de 20 M pas/trame. Corrigé côté
  deepeel (`018b1469`) : capture complète de 282 trames obtenue.
- Ajouté les sondes `NG_FREEZE_ENTRY`, `NG_DUMP_RESET`, `NG_HLE_TRACE` et
  `NG_HLE_OPS` (derrière variables d'environnement) pour rendre ces mesures
  reproductibles.
- **P0 livré** : `$C112D2` + `$C1870C` réimplémentés en 68000 invité aux
  adresses BIOS réelles ; `H_RETURN` y saute.
- **Comparateur corrigé** : l'ancien `d >= 0` masquait tout écart négatif ; les
  « 400 trames bit-identiques » étaient un faux positif. Corrigé et re-mesuré.
- **Deux bugs HLE corrigés** : `~P2` pour le second enregistrement de porte et
  les adresses SRAM réelles `$D00038/$D0005D` (au lieu de `$D00014/$D0007D`).
  WRAM/SRAM/palette/VRAM concordent désormais à la trame de hand-off.
- Reste : dispatch BIOS exact (registres CPU, cycles, YM) pour la parité
  snapshot ; re-mesurer Top Hunter avec le comparateur corrigé.
- **Outillage deepeel poussé (`018b1469`)** : `--bios-hle`, `--bios-key`,
  boot capture sans budget d'exploration, `desync events --summary /
  --landmarks / --exec`. Capture réelle complète `/tmp/real282.dsy` ; hand-off
  mesuré `f280 $0008F6` cycle 56 752 214.

- **Référence BIOS confirmée** : `--bios-key euro` = CRC `9036d879` =
  `sp-s2.sp1`. L'attente VBlank est donc `$C1870C` (variante sp-s2), pas
  `$C18780` (sp-s). Le saut `$C112FC → $C1870C` est correct.
- **Latch compteur corrigé** : le BIOS lit `$D00034`/`$D00035` via
  `a4=$D08000` (`-$7FCC(a4)`/`-$7FCB(a4)`), et non `$D0001C`. C'était la
  dernière différence de la trame 0 (`$380041 = b4` au lieu de `ff`).
- **Lecture pièce/RTC** : `$320001` doit être échantillonné au cycle virtuel
  de l'instruction ; `hle_peek16_at()` décale l'horloge du service le temps
  de la lecture. Sans cela, la phase de l'oscillation RTC divergeait dès la
  trame suivante.
- **`rts` partagé `$C12910`** : il s'exécute dans les deux branches du test
  « pièce insérée » ; la branche non prise ne le facturait pas.
- **État mesuré après ces correctifs** : trames 0 à 4 identiques, divergence
  à la trame 5 avec dérive de cycles. Après ajout du `rts` partagé, la trame
  0 dérive de -2. Causes restantes identifiées : `bios_coin_door` surfacture
  +42 cycles (1792 contre 1750) et `bne.w` non prise de `$C127D2` facturée 8
  au lieu de 12 (-4). `service_int1` f280 = 3670 cycles / 321 instructions
  contre 3654 / 320 réels.
- **`bios_coin_door` aligné cycle par cycle** : il manquait le `lea
  $A9A(a5),a0` (`$C1858A`) après les trois `swap` (-8), le `jsr $C185DE`
  était facturé aussi au second passage alors que le code réel y tombe en
  séquence (+18), et deux `lea` + un `rts` étaient émis après le second
  `rts` (+32). Net : +42 supprimés. La porte dure maintenant 1750 cycles,
  comme le BIOS.
- **`Bcc.w` non prise** : le `bne.w` de `$C127D2` coûte 12, pas 8 (-4).
- **Épilogue INT1** : quand `$10FD80` bit 7 est clair, le `tst.b` + `bpl.s`
  pris (22 cycles, 2 instructions) n'étaient pas facturés ; le test est
  maintenant émis dans les deux cas.
- **État mesuré** : `--bios-check 6` → **6 trames bit-identiques, dérive 0**
  (real = HLE à chaque trame). Tous les jalons de `service_int1` f280
  concordent au cycle : MESS_OUT +416, input +470, porte +1554, épilogue
  `$C1168C` +3322.
- **Prochaine divergence (trame 6)** : le tail de `$C112D2` fait encore
  `jmp $122` à `$C1134A`, alors que le vrai BIOS exécute
  `jsr $C18462` (purge des 4 fiches), `jsr $C13A3C`, `jsr $C1839A`, puis
  `pea $C11142` + table `$C1137A` → `$C11396` … `$C11142`, et attend un
  nouveau VBlank à `$C1870C` vers +198 000 cycles. Le HLE saute donc à la
  cartouche environ une demi-trame trop tôt (PC final `$0400C0` contre
  `$C1871A`).

## Journal du 2026-12-07 (suite) — tail SYSTEM_RETURN : purge et clears

- **Porté et vérifié** : après le clear palette, `$C112D2` exécute maintenant
  `jsr $C18462` (purge des quatre fiches, libération `$380001`), remet
  `a5=$10F300`, `clr.b $10FDC2`, `move.l #$10FF00,$10FDBE`, puis
  `jsr $C13A3C` (0x500 mots `$20` vers `$3C0002` par auto-incrément) et
  `jsr $C1839A` (remplissages `$FFF`, `0`, `$BE00`, `$FF`). Ces trois
  routines sont du code 68000 canonique placé aux adresses BIOS réelles de
  l'image synthétique, comme le hand-off.
- **Preuve cycle par cycle (Metal Slug/euro, `NG_HLE_TRACE`)** : le BIOS réel
  et le HLE exécutent les mêmes jalons aux mêmes cycles et compteurs
  d'instructions : `$C1134A` 57 991 252/6 880 114, `$C18462` 57 991 270,
  `$C13A3C` 57 991 486, `$C1839A` 58 035 160, `$C11368` 58 063 660/6 887 139.
  `--bios-check 6` reste **6 trames bit-identiques, dérive 0**.
- **Correction de l'analyse précédente** : après la deuxième attente
  `$C1870C` (`$C17E26`), le vrai BIOS **ne revient pas à la cartouche** : il
  entre dans sa boucle système/menu (`$C17E4C` → table `$C17EC8`), et la
  cartouche n'exécute plus que son trampoline d'IRQ `$0008F6` (qui saute à
  `$C00438`) à chaque VBlank. Les relevés `CARTLOG ->cart $8F6` étaient ce
  trampoline, pas un retour au jeu. Le HLE, lui, lance le jeu par `jmp $122`
  après `$C11368` : c'est la divergence assumée de livraison (pas de menu).
- **Reste à porter pour la parité** : dispatch `$C1137A`/`$C11168`
  (`$C11396`, `$C122D8`, `$C12322`, `$C11174`/`$C121D6`, `$C11F94`), puis
  `$C17E26` et la boucle système. Le dispatch est la prochaine étape ; il
  conditionne l'état contrat (`$D00109`, `$10FD81`, `$3A000D`, `$10FD80`)
  avant l'entrée dans la boucle.

## Journal du 2026-12-07 (suite) — dispatch de lancement porté, 7 trames

- **Dispatch `$C1137A`/`$C11168` exécuté** : après les clears, `$C11368`
  (`pea $C11142` + table `$C1137A`), `$C11396` (compteur `$D00109`,
  `$C122D8`/`$C12322`, `$C11F94`), `$C11174` (`$C121D6`), `$C11142` puis
  `$C111A0` → `$C17E26`. Les routines `$C122D8`, `$C12322`, `$C121D6`,
  `$C11F94` et le délai `$C184EC` sont réimplémentées en 68000 canonique aux
  adresses BIOS réelles ; `$C17E26` fait les deux attentes VBlank puis lance
  la cartouche à `$122` (au lieu de la boucle menu réelle).
- **INT1 corrigé** : `bios_input_read` appelait `$C12A18` sans le facturer ni
  l'exécuter, et le `beq.s $C12760` (bit 7 du changement P2) inversait
  pris/non-pris. Corrigé : le cas déterministe `$380000 & $30 != 0` et le
  `move.b $300001`/`andi #$80` qui suit sont maintenant comptés.
- **Résultat mesuré** : `--bios-check 7` → **7 trames bit-identiques, dérive 0**
  (contre 6 avant). Trame 6 : real et HLE au même cycle (58 189 826) et même
  PC `$C1871A` (attente VBlank).
- **Trame 7** : divergence attendue et localisée — le vrai BIOS entre dans sa
  boucle système/menu (`PC $C17F36`), le HLE lance le jeu (`PC $00089C`) ;
  premières différences `$106EAA` (pointeurs de callback), `$106ECC`, puis
  `$10F2F9+`. C'est le contrat de livraison (pas de menu), pas un défaut de
  timing : la parité BIOS complète au-delà exigerait de porter la boucle
  attract/input du menu (`$C17EC8` et le chemin INT1 associé).

## Frontière du HLE : hand-off jeu, pas l'écran attract du BIOS

La parité snapshot complète avec le BIOS réel s'arrête à la trame 7 pour une
raison de **contrat**, pas de timing : après `$C17E26` le vrai BIOS entre dans
sa boucle attract/menu, dont le premier état (`$C17F0E`) écrit des données
graphiques du BIOS (crosshatch : `$C1F27E`, `$C1F2C6`, `$C1F30E`) en palette
et VRAM. Rejouer cet écran à l'octet exigerait d'embarquer ces données SNK,
ce que le HLE s'interdit. Le HLE lance donc la cartouche à `$122` ; c'est la
frontière de livraison (jeu sans menu), et `--bios-check` au-delà de la trame
6 mesure cette divergence volontaire, pas un défaut du tail.

La surface contractuelle que le jeu utilise (page `$10FD80`, entrées de la
table `$C004xx`, IRQ1, `SYSTEM_RETURN`, purge contrôleurs/VRAM, dispatch)
reste, elle, le domaine de la sync : les trames 0 à 6 sont bit-identiques et
le jeu démarre ensuite sans faute (`--frames 600`, 0 fault). La validation
« HLE complet » doit donc se poursuivre sur un **état de référence jeu**
(profil post-menu), pas sur l'écran attract du BIOS. La synchronisation du
film TAS se fait dans deepeel (`docs/NEOGEO-SYNC.fr.md`), où le profil de
hand-off est déjà chargé.

## Journal du 2026-12-07 (suite) — mesure depuis un profil post-menu

- **Nouveau mode de mesure** : `neogeo_host … --bios-hle=V --bios-key K
  --check-profile PROFIL.bin --bios-check N`. Les deux machines (BIOS réel et
  HLE) chargent le **même** profil NGB2 post-menu (`profile-mslug-569.bin`,
  PC `$05A868`) ; seule l'implémentation des services diffère. C'est la
  mesure « état jeu de référence » demandée, au lieu de l'écran attract BIOS.
- **Résidus de pile BIOS** : l'INT1 réel laisse sous `a7` les adresses de
  retour de ses `jsr` (`$C11668`, `$C1168C`, `$C185D6`, `$C18662`). Les
  services C ne poussaient rien ; `service_int1` écrit maintenant ces quatre
  résidus aux mêmes adresses. Première divergence du profil (WRAM
  `$10F2A3-$10F2B1`) supprimée.
- **Interpréteur de file LSPC (`$C1871E`)** : les blocs de commandes
  (adresse/module VRAM, remplissages mot, push/pop de blocs, compteurs) sont
  maintenant exécutés au lieu d'être ignorés ; les commandes non encore
  portées restent signalées par `TRACE_UNPORTED` et ne sont pas silencieuses.
- **Mesures** : `--bios-check 7` (reset) reste **7 trames bit-identiques,
  dérive 0** ; `--check-profile …569 --bios-check 4` → **4 trames
  bit-identiques, dérive 0** depuis l'état post-menu. Trame 5 : dérive +10
  cycles ; premières différences `$106EE0`, résidu de pile `$10F2F5`, VRAM
  `$32800` (mots `$20`). L'INT1 de la trame 573 réel = 327 instructions ;
  le port en facture 325 → prochaine cible : la branche `$C12706`/minuteur
  `$D00038` du lecteur d'entrées.

### Localisation de la trame 5 (profil 569)

Mesures cumulées depuis le début de l'INT1 de la trame 573 (réel vs HLE) :

| jalon | réel | HLE |
|---|---:|---:|
| `$C126B4` entrée input | 488 | 488 |
| `$C126EA` | 536 | 536 |
| `$C12732` (après la branche `$D00038`) | 642 | 642 |
| `$C127B8` | 1042 | 1042 |
| `$C127BC` | 1102 | 1102 |
| `$C127CE` | 1172 | 1172 |
| retour input `$C11688` | 1572 / 123 i | 1572 / 123 i |
| retour porte `$C1168C` | 3400 / 311 i | 3380 / 309 i |

Le lecteur d'entrées est donc **exact** à cette trame ; l'écart
(-20 cycles, -2 instructions) est entièrement dans `bios_coin_door`
(`$C1850E`), sur le chemin des enregistrements de fiches
(`$C18568`/`$C1856E`/`$C18576`). C'est la prochaine cible : aligner cette
branche sur la trace réelle f573, puis re-mesurer le profil sur 2000 trames.

## Journal du 2026-12-07 (suite) — porte et FIX_CLEAR, 5 trames depuis le profil

- **`door_record_update`** : le vrai `$C1866C` exécute toujours le `bra.s
  $C18694` avant les stores communs ; le port l'omettait dans les deux
  branches (10 cycles / 1 instruction par appel). Avec les deux appels de
  `bios_coin_door`, c'était exactement l'écart -20/-2 de la trame 573.
  L'INT1 f573 est maintenant **3734 cycles / 327 instructions**, comme le
  réel.
- **`FIX_CLEAR` / `LSP_1ST`** : les hooks faisaient un `memset` (0) et un
  `|= 0x40` approximatifs. Ils redirigent désormais vers le code 68000
  canonique `$C1835E` / `$C1839A` (déjà présent pour le tail), donc les
  écritures VRAM passent par l'auto-incrément et les `jsr` laissent leurs
  résidus de pile. La différence VRAM `$7000` (mots `$20`) et le résidu
  `$10F2F4` de la trame 4 disparaissent.
- **Mesures** : reset `--bios-check 7` → toujours **7 trames
  bit-identiques**. Profil post-menu `--check-profile 569` → **5 trames
  bit-identiques, dérive 0** (trames 0-4 ; contre 4 avant). Trame 5 :
  dérive -4 cycles, premiers écarts `$10F2AC-$10F2B3` (résidus de pile) —
  prochaine cible : le jeu d'adresses de retour laissé par l'INT1 selon la
  branche `$C12A18`/`$C12706` de la trame.

### Trame 5 : WRAM/VRAM alignées, reste le timing des appels API directs

La trame 574 exécute, dans le jeu, des appels directs à la table BIOS :
`$C004CE` (MESS_OUT, file vide), `$C0044A` (SYSTEM_IO complet) puis
`$C004C2` (FIX_CLEAR). Le `SYSTEM_IO` réel laisse aussi ses adresses de
retour sous `a7` ; `H_SYSIO` écrit maintenant `$C1168C`, `$C185D6`,
`$C18662` aux mêmes emplacements. Conséquence : à la trame 5 les premières
différences ne sont plus en WRAM/VRAM mais uniquement `board.cycle` (-4) et
l'état CPU (`pc 002d56/002cec`, quelques registres). La partie mémoire est
donc alignée ; il reste à faire rendre aux services C (`H_SYSIO`,
`H_MESS_OUT`) les mêmes registres de travail que les routines réelles (le
jeu peut lire `d0`/les registres après l'appel), puis à retrouver les
4 cycles manquants du chemin direct.

## Journal du 2026-12-07 (suite) — 9 trames depuis le profil post-menu

- **Double `rts`** : `H_MESS_OUT` et `H_SYSIO` facturaient un `rts` de plus
  que `bios_mess_out`/`bios_system_io` (qui le facturent déjà). +16 cycles
  par appel direct : la trame 574 était décalée, puis le jeu prenait un
  autre chemin. Supprimé → trames 0-8 bit-identiques, dérive 0.
- **`$C116C8`** (compte à rebours de crédit démo) et **`$C1183C`** (second
  test crédit/attract) portés exactement pour le chemin déterministe sans
  entrée : boucle `addx` 4 bits, `sbcd` du compteur, branchements
  `$D00034/$D00043/$D00060/$D00042/$10FEC5/$10FEE0/$10FEDD`. Coûts calés
  sur la trace : 316 cycles/33 i pour `$C116C8`, 306/26 pour `$C1183C`.
- **`$C129D4`** (timeout démo) : corrige `$10FE8D` (et non `$10FEBC`),
  `subq.b $10FEE2`, et le `jsr $134.w` (callback jeu enregistré).
- **Mesures** : reset `--bios-check 7` → 7 trames ; profil
  `--check-profile 569 --bios-check 9` → **9 trames bit-identiques,
  dérive 0** (contre 5).
- **Trame 9** : premières différences `wram+00007A` (vecteur bas),
  `$106EE1`, résidu de pile `$10F2B5`. Le vrai BIOS exécute le **callback
  cartouche** `jsr $134.w` ; le HLE ne facture que son coût (48/4) sans
  l'exécuter. Prochaine cible : transférer réellement le contrôle au
  vecteur `$134` puis revenir en `$C12A0A`.

### Callback `$134` : pile correcte mais registres de travail manquants

Tentative mesurée (non conservée) : transférer le PC à `$134` avec la pile
réelle imbriquée (`$C11688`/`$C127CE`/`$C12A0A`) et reprendre en `$C127CE`.
Le callback s'exécute bien et les jalons `$C12A0A`/`$C127CE` sont
bit-identiques au réel (mêmes cycles, mêmes instructions). Mais son effet
sur `$106EE1` reste faux (`$91` contre `$8E`) : les services C ne rendent
pas les **registres de travail** que le BIOS a posés avant l'appel
(`a4=$D08000`, `a5=$10F300`, `a6=$D00024`, `d4/d5/d6` = entrées brutes,
etc.). Le callback lit ces registres. Prochain pas : ajouter un setter de
registres et modéliser l'état final de `bios_input_read`/`bios_coin_door`
avant de transférer le contrôle ; la pile seule ne suffit pas.

## Journal du 2026-12-07 (suite) — 842 trames depuis le profil

- **Callback `$134`** : le vecteur mène au stub cartouche `jmp $22BE` /
  `move.b #1,$10007A` / `rts`. Exécuté en ligne (2 instructions + jmp,
  coût exact) : `$7A` cesse de diverger. Le setter de registres complet
  n'était pas nécessaire pour ce callback.
- **`$C00450` (CREDIT_CHECK)** porté depuis `$C117CE` : `clr.w $10FDB2`,
  test du DIP `$300001 & $40`, `sbcd`/`abcd` des compteurs BCD, double
  passage `jsr $C11808` + fall-through. Les doubles `bcc` (coût O + BR)
  sont corrigés.
- **`bios_input_read`** : le port de `$C12A18` comparait `$10FDAA` au lieu
  de `$10FDAF`, et le `bne.s $C12A34` n'était pas facturé 8. Corrigé : le
  chemin `$380000`/`andi #$30`/rts est maintenant exact.
- **Résidu `SYSTEM_IO` attract** : le dernier `jsr $C1183C` de `$C116AE`
  laisse `$C116B2` au slot `a7-4` (au lieu de `$C1168C` de la porte) ;
  `bios_sysio_tail` signale le chemin, `H_SYSIO` écrit le bon résidu.
- **Mesures** : reset `--bios-check 7` → 7 trames ; profil
  `--check-profile 569 --bios-check 300` → **300 trames bit-identiques** ;
  `--bios-check 2000` s'arrête à la **trame 842** (842 trames identiques,
  dérive 0). Première différence : `sram+000021/22` (octets pièce/RTC
  `$D00021/22`), pas la pile ni les registres → échantillonnage RTC à un
  front. Prochaine cible : caler l'offset de `hle_peek16_at($320001)` sur
  le cycle réel de l'instruction de lecture.

## Journal du 2026-12-07 (suite) — 1808 trames, échantillonnage RTC calé

- **Pièce/RTC `$320001`** : le service lisait le port avec l'horloge déjà
  avancée de l'instruction complète ; le bus réel échantillonne 8 cycles
  plus tôt. `hle_peek16_at($320001, cycles - 8)` : la divergence
  `sram+000021/22` de la trame 842 disparaît.
- **Mesures** : `--check-profile 569 --bios-check 900` → 900 trames ;
  `--bios-check 2000` s'arrête à la **trame 1808** (1808 trames
  identiques, dérive 0 avant). Trame 1808 : dérive -10, écarts
  `$106EE1` et résidus de pile `$10F2A4+` (chemin de service différent),
  puis PC `002002` contre `001FE8`. Reset : 7 trames inchangé.

### Trame 1808 : chaîne de crédit `$C1177A` et callback cartouche `$128`

La trame 1808 prend, dans `$C116C8`, le chemin crédit (`$C11714` remet
`$10FDDB=3B`, `sbcd` du compteur, `$C11728`/`$C1173A`) puis **`jsr
$C1177A`**. `$C1177A` (avec `$10FD82 != 0`) déroule `$C11782..$C117C0`
et appelle `jsr $128.w` : vecteur cartouche `jmp $84A` → `$24E76`, une
vraie routine jeu (~600 cycles) qui lit/écrit `$10FDB4`, `$10FDB6/7`,
`$10FDAF`, `$1081BF/C0` et appelle `$24F86`. Le HLE ne facture que
`$C1177A` en approximation : il manque ~1800 cycles et les effets
contrat (`$10FDAF`, etc.), d'où `$106EE1` et les résidus `$10F2A4+`.
Prochain pas : exécuter ce callback sur le CPU (comme `$134`) avec un
hook de reprise en `$C11752`, puis porter le reste de `$C1177A`/`$C11836`.

### Plan d'implémentation du callback `$128` (trame 1808)

Désassemblage confirmé de la chaîne à porter :

- `$C1173E: jsr $C1177A` — sélection crédit : `tst $10FD82`, `andi.w #3,d0`,
  `btst #1`, `cmpi #1,$10FDAF`, `move.b $300001 / andi #$40`, tables
  `$C117C2` et `$C117C6`, puis `move.b d0,$10FDB4` (`$C117BC`) et `rts`.
- retour `$C11742`: `tst.b $10FDB4` ; si nul → `rts $C11778`. Sinon
  `$C1174A movem.l a5,-(a7)` ; `$C1174E jsr $128.w` (callback cartouche
  `$84A -> $24E76`, ~600 cycles, écrit `$10FDB4/$10FDB6-7/$10FDAF`) ;
  retour `$C11752`: `movem.l (a7)+,a5`, `move.b $10FDB4,d0`,
  `andi.b #$F`, `$C11760..$C1176E` (be1=1, ada=0, be0=0, a81=3),
  `$C11774 jsr $C11836` → `$C12912`, puis `rts $C11778`.
- `$C12912` est portable en C : `move.b d0,$3A001D`, `lea $D08000,a4`,
  `lea $10FDBA,a1`, `move.b $10FDB4,d0`, deux appels à `$C12934`
  (`ror.b #1,d0` ; si bit sorti : `sbcd` de `$D00034` puis `addq.l #1` des
  compteurs pointés par `$D0010A/$D0010E/$D001A4/$D00112+$240/$D00116+$C0/
  $D001A8[$D0005A]`), puis `jsr $C121C6` ; `$C129C6` = `addq.l #1,4(a2);
  tst.b d2; beq; addq.l #1,8(a2)`.
- Handoff CPU pour un `SYSTEM_IO` direct : à `$C1174E`, `a7 = A-8` où
  `A` est le `a7` d'entrée du service (`[A]=retour jeu`), avec
  `[A-8]=a5 ($10F300)` et `[A-12]=$C11752` ; mettre `a7=A-12`, `PC=$128`.
  Hook de reprise en `$C11752` : `movem` pop a5, `$C11756..$C11778`,
  `$C11836→$C12912`, puis `$C1183C` et `$C116B2..$C116C4`.

L'essai partiel (sélection `$C1177A` + apply, callback seulement facturé)
laisse la trame 1808 à -12 cycles : les **effets** du callback manquent.
Le prochain commit doit porter le handoff ci-dessus.

### Essai du handoff `$128` (non conservé)

Le handoff CPU fonctionne : à `$C1174E` la pile imbriquée est posée
(`[A-4]=$C116AE`, `[A-8]=$10F300`, `[A-12]=$C11752`) et le callback
cartouche `$128/$24E76` s'exécute (jalons de cycles identiques au réel).
La reprise est faite en code 68000 canonique placé aux adresses réelles
(`$C11752..$C11778`, `$C11836`, `$C1183C..$C118C8`, `$C12912`, `$C129C6`,
`$C121C6`, `$C116AE..$C116C4`). Mais le `$C1183C` invité prend la branche
« crédit appliqué » (`jsr $12E` + `jmp $C112D2`) au lieu du `rts` réel :
l'état lu (`$10FDAF`/`$10FDB4`, bits crédit) diffère encore. L'essai
(cycle +3958, redémarrage SYSTEM_RETURN) a été retiré ; l'état vérifié
reste 1808 trames. Prochain pas : comparer `$10FDB4`/`$10FDAF` au point
`$C11742` entre réel et HLE et corriger la sélection `$C1177A` (ou les
entrées du callback) avant de replacer la chaîne invitée.

### Sonde `$C11742` (trame 1808) : sélection crédit correcte

Sonde mémoire au point `$C11742` (réel vs HLE) :

```
REALWB4 fdb4=01 fdaf=01 fdb6=00 fdb7=00 d34=02 d5a=00 d60=0000 d42=00 fec5=01 fedd=00
HLEWB4  fdb4=01 fdaf=01 fdb6=00 fdb7=00 d34=02 d5a=00 d60=0000 d42=00 fec5=01 fedd=00
```

La sélection `$C1177A` (tables `$C117C2/$C117C6`, DIP `$300001`, SRAM
`$D00034`) est donc **exacte** et la porte `$C11742` aussi. Le port de la
sélection (avec ses coûts) est conservé. La divergence restante vient
uniquement des **effets du callback `$128/$24E76`** (non exécuté dans
l'état courant) : c'est l'exécution CPU de ce callback qui reste à faire
fonctionner (le handoff précédent exécutait bien le code mais le
`$C1183C` invité prenait la branche crédit/redémarrage — à re-tracer avec
la sonde ci-dessus comme référence).

### Parité profil 2000 trames (post-menu mslug)

La chaîne crédit est désormais exacte de bout en bout :

- `$C1174E` : handoff du callback cartouche `$128` sur le CPU, pile
  `[A-4]=$C116AE`, `[A-8]=$10F300`, `[A-12]=$C11752` ; le callback
  `$128/$24E76` s'exécute réellement, puis la reprise `$C11752` est du code
  68000 canonique placé aux adresses réelles (`$C11752..$C11778`,
  `$C11836`, `$C1183C..$C118C8`, `$C12912`, `$C129C6`, `$C121C6`,
  `$C116AE..$C116C4`).
- Coût manquant du `movem.l a5,-(a7)` (`MOVEM` +8) avant `jsr $128` : sans
  lui le bloc SYSTEM_IO était 16 cycles trop court.
- Coût exact du `jsr $C12BE6` et de son corps (228 cycles) puis effets
  portés : `$D0004C` décrémenté (BCD, remise à `$3B` et `addq.l #1,$D00048`
  sur emprunt), copie `$10FDB6 → $10FDBA`, `$3A001D`/`$3A000D`.
- Résidus de pile du chemin crédit : `$C116C4` en `sp-4`, `$C12C22` en
  `sp-8` (au lieu des résidus du chemin porte), `$C18662` en `sp-12`.
- `H_CARD` (`$C00468 → $C1334C`) porté pour le chemin sans carte :
  `pea $C133BA`, `move.l a7,$10FD00`, `$10FCF4=$FF`, statut `$380000`,
  `$10FDC6=$80`, résidus `$C133BA`/`$C133BE`, `$3A0007`/`$3A0015`.

Preuves (mêmes commandes que ci-dessus) :

```
bios-check euro (reset)                      -> 7 frames bit-identical
--check-profile .../profile-mslug-569.bin --bios-check 2000
                                             -> 2000 frames bit-identical
```

La parité snapshot couvre donc les trames 569 à 2568 de mslug sans aucune
dérive d'horloge ni octet divergent.

## Journal du 2026-12-07 (suite) — parité profil Top Hunter 2000 trames

La parité depuis un état de jeu est maintenant démontrée sur **Top Hunter**
(CRC cartouche `0x336859a4`), pas seulement sur Metal Slug :

```
--bios-hle=euro --bios-key euro --check-profile /tmp/t0prof-569.bin --bios-check 2000
  -> 2000 frames bit-identical
```

Trois causes distinctes ont été corrigées, toutes prouvées par la sonde
`--bios-check` :

- **Callback de démo `$134` décodé dans la cartouche.** Le HLE supposait le
  stub de Metal Slug (`jmp $22BE` / `move.b #1,$10007A`). Top Hunter expose
  au vecteur `$000134` un autre stub (`jmp $0E0E` /
  `addq.w #1,$100076`). Le HLE lit désormais le vecteur et la cible longs
  dans la ROM de la cartouche et applique l'effet réel (les deux formes
  rencontrées sont décodées ; toute autre forme est signalée par
  `TRACE_UNPORTED`), au lieu d'écrire un octet d'un autre jeu.
- **CREDIT_CHECK (`$C00450`)** : deux écarts de la même routine.
  - `jsr $C11808` laisse `$C11806` sous la pile (`a7-4`) ; le port C
    facturait l'appel sans écrire ce résidu. Il est maintenant posé.
  - les deux entrées de `$C11808`/`$C1180A` ont été séparées : la branche
    `beq $C11816` (rayon nul) arrive en `$C1180A` et ne doit pas refaire le
    `move.b (a0),d1` déjà exécuté. Le port le facturait deux fois (+8
    cycles). Les deux appels de la trame 2537 tombent maintenant sur les
    cycles réels (284 et 244).
- **Table d'arctangente `$C02000`** : le jeu lit la table 64×64 du BIOS
  (`round(64·atan2(ligne,colonne)/(π/2))`, `(0,0)=$40`) pour viser. Le BIOS
  synthétique du HLE la laissait à zéro, donc `$103D36` valait `0` au lieu
  de `$11` à la trame 1968. Elle est générée à l'exécution par CORDIC
  entière (24 itérations) : elle reproduit **les 4096 octets** des copies
  `sp-s2`, `sp-e`, `sp1-u2`, `sp-45` et `sp-j2`, sans embarquer d'image SNK.

Fenêtre depuis le reset : les trames 0–1 sont bit-identiques, puis la
trame 2 mesure la frontière déclarée (le vrai BIOS entre dans sa boucle
menu `$C17F2A`, le HLE lance la cartouche à `$122`). Cette frontière tombe
plus tôt que sur Metal Slug (7 trames) parce que le chemin BIOS dépend des
callbacks de la cartouche ; ce n'est pas une divergence de service. La
mesure de parité utile est le profil post-menu, désormais 2000/2000.

Régression Metal Slug : reset 7/7 et profil 2000/2000 toujours
bit-identiques.

## Journal du 2026-12-07 (suite) — différentiel services armé, 170 cartouches

La mesure `--check-armed` compare deux machines qui exécutent le **même BIOS
réel depuis le reset** ; seule la machine HLE a les hooks armés. Toute
divergence est donc un bug de port des services, indépendant de l'état gelé.

### 1. Frontières de trame traversées par un service atomique

Un service HLE est facturé en un bloc (parfois plusieurs milliers de cycles :
`SYSTEM_IO` ≈ 3 064). Quand ce bloc chevauche la frontière vidéo, la machine
HLE s'arrête quelques centaines de cycles après la frontière alors que le vrai
BIOS est encore au milieu du même service : comparer cette trame compare deux
points différents du même travail. L'hôte **saute désormais ces trames**
(`NG_CHECK_SKIP`, compteur « service-straddle frames skipped ») tant que
l'écart de cycles reste borné (< 8 192) ; les deux machines se réalignent à la
frontière suivante. Un écart qui ne se résorbe pas reste une erreur. Résultat
mesuré : Top Hunter 2 000/2 000 (4 trames sautées), Metal Slug 2 000/2 000
(50 trames sautées). Les profils post-menu restent 2 000/2 000.

### 2. Contrat de registres des entrées BIOS directes

Le vrai BIOS laisse des registres modifiés après un appel direct de la table
`$C00402` ; le jeu peut les observer et les sauvegarder (même s'il les
restaure ensuite). Deux contrats ont été ajoutés :

- `SYSTEM_IO` (`$C1167A`) et les autres entrées qui commencent par
  `lea $10F300.l,a5` (`CREDIT_CHECK`, `CREDIT_DOWN`, `SETUP_CALENDAR`,
  `CARD`, `CARD_ERROR`, `CONTROLLER_SETUP`) laissent **`a5 = $10F300`**.
  L'oublier faisait diverger Metal Slug trame 766 (a5 sauvegardé = `$108080`).
- Les services non encore réimplémentés (`READ_CALENDAR`, `SETUP_CALENDAR`,
  `CREDIT_DOWN`, `CARD_ERROR`, `HOW_TO_PLAY`) ne sont plus des `rts` muets
  quand l'image BIOS réelle est présente : le HLE laisse le **code BIOS réel
  s'exécuter**. C'est le contrat honnête (« le BIOS réel reste la référence »)
  et cela a resynchronisé douze cartouches qui lisaient le calendrier RTC à
  l'écran attract (gpilots, irrmaze, quizkof, aof, aof2, sonicwi3, shocktro,
  shocktr2, maglord, bjourney, kof2001, …).

- `CONTROLLER_SETUP` (`$C004D4 -> $C18462`) est désormais **porté en C**, sans
  délégation. Le service initialise les quatre fiches de manette
  (`$10FD94/$10FD9A/$10FDA0/$10FDA6`), lit le mot de DIP système par le port
  hôte (`$300001`, bit 2 = type de manette) et relâche le verrou système
  (`$380001 = 0`). Les manettes elles-mêmes restent servies par les ports
  mémoire de l'hôte (`$300000`, `$340000`, `$380000`) : le HLE ne simule ni
  scan ni latence, il lit l'état fourni par l'hôte au cycle de l'instruction.
  Le résidu de registres est reproduit (`a5=$10F300`, `a4=$C18402`,
  `a2=$380001`, `d0=$300001 & 4`) et le coût exact (158 cycles) a été mesuré
  par `NG_CHECK_CALL=c004d4 NG_CHECK_CALL_STEP=1` : 158 cycles des deux côtés,
  mêmes registres, puis trames bit-identiques.

### 3. Campagne de mesure (170 cartouches FBNeo, `euro` = `sp-s2.sp1`)

`tools/neogeo/neogeo_hle_sweep.sh --frames 400` :

| résultat | nombre |
|---|---|
| bit-identique (services armés) | **153 / 170** |
| divergence (registres résiduels ou dérive persistante) | 7 |
| non bootable par le chargeur actuel | 10 |

Sur les 10 rejets : 7 sont des P ROM **chiffrées** (`garou`, `kof99`, `kof2000`,
`kof2003`, `mslug3`, `mslug5`, `svc`) que la garde de signature refuse — elle
préfère ne pas démarrer plutôt que d'exécuter du charabia ; `powerins` n'est
pas un jeu Neo Geo (c'est *Power Instinct*, NMK16/Atlus, égaré dans le
répertoire) ; `puzzldpr` est un prototype **split** qui ne contient que P et S
(les C/M/V sont dans le parent) ; `neogeo.zip` est le BIOS lui-même. Aucune de
ces archives n'est corrompue. Détail et statut dans `§2.6`.

Les 7 divergences restantes : flipshot 290, ganryu 286, mslug4 341, nitd 291,
preisle2 285, rotd 324, et **jockeygp** (jeu à carte mémoire) dont la dérive
apparaît à la trame 294 après un appel direct de `SYSTEM_IO` et ne se résorbe
plus. Les six premières ne touchent **que des registres de travail sauvegardés
puis restaurés** (aucun écart de WRAM utile, de VRAM, de PC ni de SP au point
de divergence). Cause : `SYSTEM_IO` direct laisse `d0..d7/a0..a6` à des valeurs
que le HLE ne reproduit pas (`d4=$00FF00FF`, `d5=$00FF00FF`,
`d6=$FFFF0000`, `d7=$0000003F`, `a2=$00380001`, `a3=$00D0003C`,
`a4=$00D08000`, `a6=$00D0002C` sur ganryu). Ce sont des registres
« caller-saved » que le jeu recopie dans sa pile avant de les restaurer : la
divergence est de la résidu de pile, pas du contrôle. Le port complet de ces
sorties de registres (y compris les chemins type-3 `$C186DA`) reste le travail
suivant ; il demande de reproduire l'arithmétique exacte de `$C1850E` jusqu'au
`rts`, pas des constantes par jeu.

jockeygp révèle un second cas : la machine HLE sort de `SYSTEM_IO` alors que le
vrai BIOS est encore dans la boucle de crédit (`$C116D8`) ; l'écart de cycles
(~530) ne se résorbe pas. Le contrôle de fin de campagne (`cycle drift
persists`) le compte désormais comme divergence ; l'ancien saut de trames sans
plafond le comptait à tort comme identique (108 trames sautées).

### 2.6 Formats de ROM et cartouches rejetées

**Conteneurs acceptés.** Le chargeur (`neogeo_rom.c`) passe par libarchive :
`zip` (MAME/FBNeo), `7z`, `rar`/`rar5`, plus le conteneur TerraOnion `.neo`
(fichier nu, ou `.neo` rangé dans une archive). Un `.neo` contient P/S/M/V/C
déjà assemblés et **déchiffrés** ; c'est la voie des cartouches protégées.
Ne sont **pas** acceptés : CHD/ISO (il n'y a pas de lecteur CD Neo Geo dans le
runtime), les dossiers de ROM décompressés, les sets *split* dont les puces
manquantes sont dans un parent, et les P ROM chiffrées (protection CMC/SMA/
PCM2/PVC non émulée).

**Pourquoi `pbobblen` ne bootait pas.** Son P ROM s'appelle `d96-07.ep1` :
`ep1` n'était pas reconnu comme rôle P (le parseur n'acceptait que `p1`/`sp1`).
La puce est un P ordinaire (signature `NEO-GEO` à `$100`), donc `ep<N>` est
maintenant accepté ; la cartouche est bit-identique sur 400 trames.

**Les 7 P ROM chiffrées** (`garou`, `kof99`, `kof2000`, `kof2003`, `mslug3`,
`mslug5`, `svc`) ne sont pas corrompues : les sets MAME/FBNeo stockent la
puce encore chiffrée et l'émulateur la déchiffre à l'octet près selon la puce
de protection du PCB (CMC 42G, SMA, PCM2, PVC…). Le runtime n'implémente pas
ces déchiffreurs ; il faudra soit les porter, soit charger un `.neo` déchiffré.
`neogeo.zip` n'est pas une cartouche (c'est l'archive BIOS) et `powerins` est
un jeu NMK16 (Atlas *Power Instinct*) présent par erreur dans le répertoire ;
ni l'un ni l'autre ne peut démarrer comme cartouche Neo Geo. `puzzldpr`
(prototype de *Puzzle de Pon R*) n'a que `235-p1` et `235-s1` dans ce set
split : il faut le set parent pour les C/M/V.


## Journal du 2026-12-08 — contrôleur, formats, RTC

- **`CONTROLLER_SETUP` porté en C.** Le service ne délègue plus au vrai BIOS :
  il lit le mot DIP par le port hôte (`$300001`), initialise les quatre fiches
  (`$10FD94/$10FD9A/$10FDA0/$10FDA6`), relâche `$380001` et laisse le même
  résidu (`a5=$10F300`, `a4=$C18402`, `a2=$380001`, `d0=$300001&4`). Coût
  mesuré identique des deux côtés (158 cycles, 14 instructions réelles contre
  le service atomique), validé par le nouveau mode de sonde.

- **Sonde d'entrée de table.** `NG_CHECK_CALL=c004d4
  NG_CHECK_CALL_FRAME=300 NG_CHECK_CALL_STEP=1` injecte le même appel sur les
  deux machines, l'exécute instruction par instruction et compare cycles +
  registres (`NG_CALL_STEP match`). Cela valide les entrées que les jeux
  n'appellent pas d'eux-mêmes.

- **Formats de ROM.** Le chargeur accepte désormais `zip`, `7z` et `rar/rar5`
  (libarchive) en plus du conteneur `.neo` nu ou zippé. Une puce P nommée
  `ep<N>` (Puzzle Bobble `d96-07.ep1`) est reconnue comme P : `pbobblen` boote
  et est bit-identique sur 400 trames. Une `ep` chiffrée (Metal Slug X
  `250-p2.ep1`, sans signature `NEO-GEO`) reste ignorée : le HLE ne peut pas
  déchiffrer la protection CMC/SMA/PCM2/PVC.

- **Saut de trames de boot et dérive finale.** Pendant le boot BIOS, les deux
  machines peuvent rester déphasées des dizaines de trames (jockeygp 108,
  s1945p 9) sans que l'état du jeu diffère ; ces trames sont sautées sans
  plafond. Après le hand-off le plafond de 8 trames revient, et une dérive
  encore présente à la dernière trame est désormais une **divergence**
  (jockeygp, chemin `SYSTEM_IO`/crédit, trame 294). L'ancien saut sans fin la
  comptait à tort comme identique.

- **RTC paramétrable.** L'époque uPD4990A reste 2010-01-01 UTC par défaut.
  `--rtc` / `NG_RTC` (`YYYY-MM-DD[THH:MM:SS]`, époque Unix ou `system`) et, côté
  deepeel, l'`InitialTime` du film TAS sont appliqués après le boot (§2.7).

Résultat de campagne avec ces correctifs : **153/170 bit-identiques**, 7
divergences (les 6 résidus de registres + jockeygp), 10 non bootables expliqués
(7 P chiffrées, `powerins` non Neo Geo, `puzzldpr` split, `neogeo.zip` BIOS).

## Journal du 2026-12-08 (suite) — boot reconstruit en C, sans image BIOS

Objectif : lancer **toutes** les cartouches sans aucun BIOS, en remplaçant
l'instantané de boot gelé par un état **calculé en C** à partir des constantes
du BIOS et de l'en-tête cartouche.

### Ce qui a été fait

- `ng_bios_hle_boot()` appelle `boot_from_cart()` : plus de CRC de P ROM, plus
  de recherche de blob, plus d'include de `neogeo_bios_boot.h`. Le calcul
  couvre registres CPU, SRAM vierge par page, titre/NGM en SRAM, motif VRAM,
  page de travail WRAM, registres LSPC/board et phase série RTC, puis place la
  machine à la trame 279 / cycle 56 756 140 et exécute une trame pour arriver à
  la trame 280 / cycle 56 770 562 (offset de film 280).
- Les valeurs de soft-DIP `$FD88..$FD90` sont décodées du **titre record**
  (16 octets après le titre), plus de constantes par jeu. `a0` vaut
  `tp + 0x22` (pointeur brut), `tp` venant du long à `$11E`.
- `ng_cart_load(..., bios = NULL, ...)` fabrique une fenêtre BIOS nulle de
  128 Kio et des `sfix`/`lo` factices : `neogeo_host CART --bios-hle=euro` boote
  sans BIOS. `--check-blob` est retiré, `--bios-freeze` reste un outil de
  mesure.
- Nouveaux diagnostics hôte : `NG_FREEZE_PC`, `NG_SRAMLOG`, `NG_BOOT_NOFRAME`,
  `NG_PC_RING`, `NG_WATCH_PC`, et `NG_CHECK_IGNORE` accepte des plages
  multiples séparées par des virgules.

### Validation contre le vrai BIOS

Capture réelle au hand-off (`jmp $122`, BIOS `$C112CE`, cycle ~56 756 140) sur
mslug, tophuntr, pbobblen, s1945p, ganryu, flipshot, jockeygp, neodrift. Le
comparateur `bootdiff3` compare l'état C à ces captures. Metal Slug : les
registres CPU du hand-off concordent (dont `a0`), la WRAM vivante ne diffère
plus ; les écarts restants sont la pile morte, la ZRAM, la région VRAM
touchée par l'IRQ précoce et des registres YM/RTC non fonctionnels.

Contrôle différentiel `--bios-check` : la trame 0 ne divergait plus que sur des
octets non fonctionnels, la trame 1 sur l'état de dispatch du menu
(`$FD80`, `$FD81`, `$FDAE`, `$FDAF`, `$FEE1`, SRAM `$108..$10C`). Constat
documenté : le vrai BIOS entre dans son menu/attract (`$C17F36`) alors que le
HLE relance le jeu immédiatement — contrat « pas de menu ».

### Campagne sans BIOS (200 trames, 170 zips FBNeo)

**121/170 sans faute**, 49 en échec. Les 7 jeux à P chiffrée restent
non bootables par conception (protection CMC/SMA/PCM2/PVC non déchiffrée).
Classes d'échec restantes :

1. faute à la première trame (`breakers`, `breakrev`, `2020bb`, `3countb`,
   `legendos`, `karnovr`, …) ;
2. faute pendant le boot (`ctomaday`, `stakwin2`, `sengoku3`, `ssideki4`,
   `pgoal`) — `ng_frame()` dans la construction échoue ;
3. `s1945p` : faute à `$0400EC` (cycle 57 360 566, trame 282) dans
   l'attente/hand-off malgré les correctifs `a0` et `$FD81=0` — ouvert.

Écarts de hand-off encore visibles : SRAM `$58` (s1945p, ganryu), `$FD8E`
(neodrift), `$FD90` (ganryu). Les règles soft-DIP restent partiellement
empiriques et doivent être dérivées complètement du titre record.

### Suites

- Reproduire en C les transitions de lancement/menu (requêtes 0–6), en
  particulier l'état laissé par le vrai BIOS avant de revenir à `$122`.
- Extraire SRAM `$58`, `$FD8E`, `$FD90` du titre record.
- Relancer la campagne, puis comparer 300+ trames au vrai BIOS avec les plages
  `NG_CHECK_IGNORE` ; viser la parité hors menu.
- Brancher deepeel `neogeo explore` sur ce boot C et la cartouche sans BIOS.

### Trois correctifs de boot (2026-12-08, suite)

Trois causes générales expliquaient la majorité des échecs restants ; la
campagne sans BIOS passe de **121/170** à **140/170** (200 trames).

1. **Stub de hand-off `$C11286` manquant.** Le chemin de lancement réel passe
   par `$C11286`: il attend le VBlank, publie les octets de travail, sélectionne
   les vecteurs cartouche (`$3A0013`) puis `jmp $122`. L'image synthétique ne
   transcrivait que `$C112D2`, si bien que le dispatch retombait dans les zéros
   jusqu'à `$C112D2` (routine de retour/menu), qui effaçait le bit vecteurs et
   laissait le VBlank suivant vectoriser dans le BIOS. Le stub est maintenant
   présent à son adresse réelle. C'est le correctif de `s1945p`
   (`$0400EC` trame 282).

2. **Signature cartouche sur 7 octets.** `p_halves_swapped()` exigeait les
   8 octets `NEO-GEO\0`; or `$107` est l'identifiant du support, pas du texte
   (Galaxy Fight, Twin Spri, Ragnagard y mettent `0x01`). Les dump 2 Mio de ces
   jeux n'étaient donc pas réordonnés : vecteurs et en-tête restaient dans la
   banque haute, l'entrée sautait dans les données. La détection utilise
   désormais les 7 octets `NEO-GEO` comme `p_has_signature()`.

3. **Vecteurs synthétiques en little-endian.** `synth_rom()` copiait `sp`, `pc`,
   `rts`, `rte` et la valeur de vecteur avec `memcpy` d'entiers hôte : le 68000
   lisait `$000400C0` au lieu de `$C0000400`, donc toute exception sautait dans
   la ROM P. Les constantes sont maintenant écrites en octets big-endian, le
   stub `rte` partagé est placé hors de la table d'appels (`$C0000600`), et les
   vecteurs d'interruption du BIOS pointent sur leurs vraies cibles
   (`$C00432`, `$C00438`, `$C0043E`, `$C00426`).

État : 140/170 sans faute sur 200 trames. Échecs restants hors 7 P chiffrées
et 3 entrées non jouables : `superspy`, `wh1`, `wh2`, `whp`, `wjammers`,
`mslug2`, `neocup98`, `fightfev`, `gururin`, `irrmaze`, `quizdais`, `pulstar`,
`quizkof`, `rotd`, `androdun`, `crswd2bl`, `jockeygp`, `shocktr2`, `ninjamas`,
`overtop`. Plusieurs fautent à `$C0006E` (retour d'exception vers une adresse
de la table de vecteurs) : le contrat d'exception/RTE reste à aligner.

### Campagne sans BIOS complète (2026-12-08, troisième passe)

Après analyse de chaque échec restant, trois causes générales supplémentaires
sont corrigées. **Les 160 cartouches jouables du corpus démarrent maintenant
300 trames sans faute sans aucune image BIOS** (les 7 P chiffrées et les 3
entrées sans programme restent hors sujet, voir plus bas).

1. **Soft-DIP : la boucle exacte du BIOS.** Le BIOS copie le titre record avec
   une boucle littérale en `$C11616`: 4 octets bruts, 2 octets bruts, puis
   12 octets décalés de 4 bits vers `$FD8A..$FD95`. Autrement dit
   `$FD8A..$FD95 = rec[6..17] >> 4`. `$FD94/$FD95` ne sont donc pas une
   constante de manette mais les poids forts des deux octets qui *suivent* le
   record de 16 octets. Le poll manette du VBlank réécrit `$FD95` (nul sans
   entrée), et `$FEE8/$FEE9` recopie `$FD94/$FD95` (`$C185E6`). Les heuristiques
   précédentes sur `$FD8E/$FD90` sont supprimées. Correctif de `pulstar`
   (désormais 8 trames bit-identiques au vrai BIOS) et de plusieurs chemins de
   boot.

2. **Vecteurs 68000 sur 32 bits.** Le BIOS est à `$00C00000`: un vecteur
   s'écrit `00 C0 xx xx`. La passe précédente écrivait `C0 00 xx xx`, soit
   `$C0000438`, dont les 24 bits bas valent `$000438` : le CPU quittait le BIOS
   et exécutait les données de la cartouche (les PC `$000438`, `$00043C`…
   observés). Écrire `00 C0 04 38` fait atterrir l'IRQ sur le hook
   `SYSTEM_INT1` (`$C00438`) au lieu de glisser dans les données. Correctifs de
   `wh1`, `wh2`, `whp`, `superspy`, `crswd2bl`, `ninjamas`, `overtop`,
   `shocktr2`, `irrmaze`, `quizkof` — et `s1945p` n'est plus une exception.

3. **Handler d'état de menu `$C111EA`.** La troisième entrée de la table de
   sous-dispatch (`$C11168`) pointe sur `$C111EA` : construction du message de
   retour, sélection des vecteurs BIOS, puis relance par `$C11286` avec
   l'index de jeu. Cette routine n'était pas transcrite ; `jockeygp` glissait
   dans les zéros jusqu'au stub de hand-off et se relançait avec `d0=8`, hors
   de la table d'initialisation (`$1002`), d'où la faute. Transcrite telle
   quelle, elle laisse le jeu relancer proprement (`d0=2/3`).

État mesuré : **160/160 cartouches jouables** sans faute sur 300 trames,
sans image BIOS. Les 7 P chiffrées (MAME/FBNeo à clés) ne sont pas bootables
par conception et les 3 entrées `neogeo`, `powerins`, `puzzldpr` n'ont pas de
programme. La parité stricte avec le vrai BIOS reste en retrait sur le timing
menu/relance (`superspy`, `neocup98`, `jockeygp`) et sur le record de carte
mémoire `$FDD2` (`irrmaze`, `quizkof`) ; ces écarts ne provoquent plus de faute
mais restent suivis.

### Écran noir des replays sans BIOS (2026-12-08, quatrième passe)

Les cartouches démarraient sans faute mais la fenêtre restait noire. Deux
causes distinctes, toutes deux dans la restitution de l'état BIOS :

1. **Table de zoom `$000-lo.lo` absente.** `sprite_row` sort tôt quand
   `rom.lo.size == 0` : aucune sprite n'est dessinée. Or le sprite layer porte
   aussi les décors Neo Geo, et le fix layer seul reste vide en jeu. La table
   n'est plus stockée : elle est **régénérée en C** (`neogeo_rom.c`) à partir
   de la séquence d'insertion `n -> (bitrev4(n&15)^8)*16 + (bitrev4(n>>4)^8)` ;
   la ligne de zoom `z` est le tri croissant des `z+1` premiers éléments,
   complété par `$FF`, et le bloc de 64 Kio est répété. Vérifié octet pour
   octet contre le `000-lo.lo` de référence (aucune donnée SNK au dépôt).

2. **Relance `SYSTEM_RETURN` par la requête 0.** La requête 0 (`$FD81=0`)
   relance la cartouche avec `d0=0`, c'est-à-dire `$10FDAE=0` : le stub
   d'entrée du jeu exécute son auto-test puis rappelle `SYSTEM_RETURN`, encore
   et encore (boucle d'initialisation, aucune écriture palette/VRAM). La
   requête 2 est le chemin que le vrai BIOS exécute quand le jeu est choisi au
   menu ; avec `$D00060` nul elle saute en `$C11260` et fixe `d0=2/3`, l'entrée
   réelle du jeu. Le HLE saute le menu mais prend cette sélection
   (`$FD81=2`) : la cartouche démarre pour de vrai.

Mesure : `mslug` sans BIOS à 900 trames passe de 0 à 157 605 pixels non nuls
(55 couleurs), et le rejeu TAS `mamuuuut-metalslug.bk2` dessine 162 couleurs
au lieu du noir. La campagne « sans faute » ne suffisait donc pas : elle
mesurait l'absence de faute CPU, pas la progression du jeu. Restent noirs les
sets dont la banque P protégée manque (`mslugx` avec `250-p2.ep1`, `kof98`) :
leur test de banque `$2FFFFF` attend l'octet du P2 déchiffré (NEO-PCM2), hors
du périmètre du boot BIOS. À suivre avec la déchiffrage P.

### Synchronisation TAS : menu, pièces et état de lancement (2026-12-08, cinquième passe)

Le rejeu TAS `mamuuuut-metalslug.bk2` restait sur l'attract écran-titre alors
que le vrai BIOS joue. La mesure trames par trames (rejeu réel avec
`DP_NG_ENTRYLOG=1`, PJM/PPM de 280 à 800) a montré que le décalage ne vient pas
du hand-off mais du **menu**, que le HLE sautait entièrement :

- le vrai BIOS entre au hand-off à la trame 279-280, puis tient l'écran titre
  « PUSH P1 OR P2 START » jusqu'aux pièces (trames 564 et 567) et au start
  2 joueurs (578) ; le jeu ne démarre qu'en 580 ;
- le HLE relançait la cartouche dès le boot, consommait les entrées du menu
  comme de l'attract vide et restait sur « INSERT COIN ».

Le HLE garde donc désormais le menu : `SYSTEM_RETURN` gare la machine sur une
boucle `bra.s *` synthétique (`$C1FF00`) tant qu'aucun film ne l'a choisie
(`ng_bios_hle_wait_start`, activé par `--tas`), compte les pièces au rythme du
BIOS (`$D00024/$D00025` contre `$D0003A/$D0003C`, crédits `$D0003B/$D0003D`,
compteurs `$D00034/$D00035`) et ne relance qu'à l'appui start, deux trames
après, par l'état de lancement réel mesuré en trame 580 :

| octet | valeur | sens |
|---|---|---|
| `$10FD80` | `$82` | mode jeu + 2 crédits |
| `$10FD81` | `$03` | sélection 2 joueurs |
| `$10FDAE` | `$03` | mode joueurs |
| `$10FDAF` | `$02` | drapeau de lancement du menu |
| `$10FDB0..$10FDB7` | `01 01 00 00 03 00 01 01` | record de crédits |
| `$10FDDA/$10FDDB` | `00/00` | compte à rebours démo consommé |

Deux autres écarts corrigés au passage : les pièces du HLE étaient lues sur
`$D00038/$D00039` (compteur de son) au lieu de `$D0003A/$D0003B`, et le BIOS
échantillonne les manettes **au VBlank** ; le HLE mémorise cet échantillon
(`input_vblank`) pour qu'un appui d'une seule trame d'un film ne soit pas perdu
quand le service `SYSTEM_IO` est appelé un peu après la frontière de trame.

Mesure après ces correctifs (pur HLE, `--bios-hle=euro --tas`) : `mslug`
affiche **HOW TO PLAY** en trame 600 comme la référence (137 couleurs), la
trame 720 est identique à la référence, et l'état
`$FD80=82 $FD81=03 $FDAE=03 $FDAF=02` est atteint. **Limite restante :** le vrai
BIOS quitte le HOW TO PLAY vers le jeu en trames 733-736 (écran noir + « 60 »,
HUD 2 joueurs) ; le HLE reste sur les pages. L'analyse du BIOS réel situe la
transition dans la séquence du menu de la cartouche elle-même : le chemin de
crédit `$C11728` calcule `$10FDB4`, appelle le handler `$128` de la cartouche,
puis, au retour en `$C11752`, pose `$10FD81=3` et `$C11836` ; la cartouche
poursuit alors en `$1AF8`/`$2002`. Le HLE exécute bien le hand-off et les
drapeaux mais pas encore cette reprise asynchrone du handler `$128` (le
`jsr $128.w` est aujourd'hui facturé, pas exécuté dans ce chemin).

Outils de diagnostic ajoutés : `NG_MENU_TRACE` (parking, relance),
`NG_HLE_NO_WAIT` (désactive l'attente du menu pour comparer l'ancien
comportement) et `DP_NG_ENTRYLOG` côté deepeel (PC cartouche + drapeaux FD par
trame). La suite de tests reste verte (225/225, `ctest --test-dir build`).

### Reprise asynchrone du handler de crédit `$128` (2026-12-08, sixième passe)

Suite de l'écart menu→jeu : le chemin de crédit du BIOS réel (`$C11728` →
`$C1174E jsr $128.w` → retour `$C11752`) est maintenant câblé dans le HLE.

- `SYSTEM_IO` peut désormais rendre la main au CPU sur `jsr $128.w` depuis le
  chemin direct du jeu (`credit_pending`), avec un garde (`credit_guarded`)
  pour que les `SYSTEM_IO` imbriqués du handler ne ré-entrent pas dans la
  reprise ;
- au retour, `ng_bios_hle_step` intercepte `$C11752` : il applique le code ROM
  `$C11756..$C11778` (`$10FD81=3`, `$FEE1=1`, `$FDDA=$00`, `$FEE0=$00`) puis
  restaure la pile du `SYSTEM_IO` appelant (`credit_a7`) et rend la main à la
  cartouche — le PC ne part plus sur `$000004` ;
- correction du test de crédit `$C116D8` : le vrai code fait `add.b d1,d1`
  deux fois puis `addx.b d0,d0`, donc il collecte les bits **6,4,2,0** de
  `$10FDAD` ; la transcription lisait à tort les bits 5,3,1,7. C'est ce test
  qui décide du saut `$C1173A` (crédit) au lieu du compte à rebours démo.

Limite mesurée : la référence écrit `$10FD81=3` depuis le **menu BIOS**
(`pc=$C11774`), pas depuis la branche `SYSTEM_IO` transcrite. Dans le HLE, la
branche crédit directe reste court-circuitée par le compte à rebours
`$10FDDA` et, quand on force la main au menu sur la pièce, le BIOS prend la
branche « crédit appliqué » (`$C118B8`, `$10FD81=6`) au lieu du chemin réel.
La relance directe au start (état `$FD80=$82 $FD81=$03 $FDAE=$03 $FDAF=$02`)
reste donc le comportement livré : `mslug` affiche toujours HOW TO PLAY en
trames 600/720 comme la référence, et la transition vers le jeu (trame ~736)
reste l'écart ouvert. La machinerie `$128`/`$C11752` est en place et testée
comme code de service ; il reste à localiser l'appel `$C1174E` du menu BIOS
réel pour l'alimenter.

### `$C1173A` et latence du menu cartouche (2026-12-08, septième passe)

Le traceur d'instructions du vrai BIOS (`NG_HLE_TRACE_REAL`, trames 578-580)
a permis de suivre le chemin de crédit instruction par instruction :

```
$C116D8 add.b d1,d1 x2 / addx.b d0,d0   (4 passes)
$C116E4 bne $C1173A                      <- pris, d0 = bits {6,4,2,0} de $10FDAD
$C1173A move.b d0,$10FDB4
$C1173E jsr  $C1177A
$C11742 tst.b $10FDB4                    <- non nul
$C1174E jsr  $128.w                      <- handler cartouche
$C11752 .. $C1176E                       <- $10FD81=3
```

Correctif livré : `$C1173A` doit écrire dans `$10FDB4` la valeur **rotée de
`$10FDAD`** (variable `d0reg`), pas le mode de crédit calculé en `$C11728`.
Sans cela `$C11742` voyait toujours `FDB4=0` et sautait la reprise.

Deux mesures complémentaires, non livrées car l'écart visible reste :

- les deux pièces du film se créditent bien (`$D00034=0200`) dès qu'on les
  compte par bordure de trame (hook `ng_bios_hle_frame`) et non dans la seule
  boucle garée ;
- mais la séquence propre du menu cartouche (`$5A86A` → `$5DC28`) prend ~19
  trames dans le HLE contre ~6 dans la référence, et le hand-off synthétique
  `$C11286` (attente VBlank `$C1870C`) démarre la cartouche ~13 trames trop
  tard. Résultat : `$10FD80=82` n'est atteint qu'en trame ~584 au lieu de
  ~572, donc l'appui start de 578 passe avant la fenêtre du chemin de crédit.

Prochain axe : la fidélité des coûts de service (`SYSTEM_IO`/`$C1870C`) et de
l'attente VBlank du hand-off, responsables de ces ~13 trames. En attendant, la
relance directe au start reste le comportement livré (HOW TO PLAY synchronisé
en 600/720, bascule vers le jeu toujours ouverte). Suite 225/225.

### Démarrage cartouche à la trame de la référence (2026-12-08, huitième passe)

La latence n'était pas dans `$C1870C` (mesuré ~0,93 trame, comme la référence)
mais dans **le moment du hand-off** : le HLE ne rendait la main qu'à l'appui
start (trame 579), alors que le vrai BIOS la rend à la **première pièce**
(trame 566). Trois correctifs :

1. un hook de trame (`ng_bios_hle_frame`) crédite les pièces à chaque frontière
   de trame, indépendamment de la cadence des appels `SYSTEM_IO` ;
2. un drapeau collant `credit_fresh` porte ce crédit jusqu'à la boucle garée
   (point sûr), qui rend la main sur la première pièce ;
3. le hand-off entre directement au dispatch cartouche `$122` (les drapeaux
   `$FD80=82`, `$FD81=02`, `$FDAE=03`, `$FDAF=01` sont publiés) au lieu
   d'attendre le hand-shake VBlank, et le type de record manette repasse de 4
   à 0 (`$FD94/$FD9A`) comme après la passe « door » réelle.

Mesures (mslug, pur HLE vs vrai BIOS, comparaison pixel à pixel) :

| trame | HLE | référence |
|---|---|---|
| 566 | cartouche à `$5A86A` | 567 `$137B0` |
| 571 | `$FD80=82` | 572 `$FD80=82` |
| 579 | `pc=$128` (handler crédit) | 579 `jsr $128` |
| 580 | `FD80=82 FD81=03 FDAE=03 FDAF=02 D00034=0000` | identique |
| 600 | **0 octet de différence** | — |
| 720 | **0 octet de différence** | — |
| 733 | **0 octet de différence** | — |
| 736 | encore HOW TO PLAY | écran noir + « 60 », HUD 2 joueurs |

Écart restant : la sortie du HOW TO PLAY se joue entre 733 et 736. Le dump RAM
montre que la zone de travail BIOS `$10FC00..$10FCFF` est peuplée en référence
et nulle dans le HLE (plus `$F275/$F2F7`) ; le déclencheur exact (fin de page /
appui P2 B) reste à identifier. Le reste du film est désormais synchrone.
Suite 225/225.

### Piste `$10FC00` écartée (2026-12-08)

Le watch d'écritures `$10FC00..$10FCFF` sur le vrai BIOS (`DP_NG_WATCH_FC`)
montre que cette zone est de la comptabilité interne BIOS (son/RTC) réécrite
en permanence (`$C17EBA`, `$C181B8`, `$C18356`, `$C181D6`…), pas un bloc
d'état statique du hand-off : en trame 733 une seule écriture y a lieu
(`$C13360 → $10FCF4=$FF`). Ce n'est donc pas le déclencheur direct de la
bascule 733→736. Le prochain axe reste l'état caché qui diffère en 734 (le
reste du film, trames 566→733, est identique à la référence).

### État exact à la sortie BIOS (2026-12-08, mesure)

Un hook `DP_NG_BIOS_EXIT=STEM` (côté deepeel) capture chaque entrée à `$122`
avec le cycle 12 MHz, les registres et un NGB3 complet. Sur `mslug`/TAS :

- sortie automatique trame 279, cycle 56756140 : réel et HLE donnent le même
  état, à 39 octets de pile BIOS près (SR réel `$2704`, HLE `$2700`) ;
- relance après pièce : réel **trame 566**, cycle 114945870, D0=3,
  D1=$0000FF82, SR `$2704` (masque d'interruption 7), A0=$00C111EA,
  A1=$00D0011A, A2=$0010007E ; HLE **trame 565**, cycle 114554888, D0=3,
  D1=$00000002, SR `$2004` (masque 0), A0=$0010E48C, A1=$0010007A,
  A2=$00D00124. 187 octets de WRAM (pile) et 127 octets de SRAM changent au
  relancement : `hle_menu_handoff` ne reproduit pas encore ces résidus.

Référence BizHawk/MAME (DSY `main_pc`, trames 560-582) : première instruction
cartouche **trame 569**, `pc=$05A868` ; le BIOS réel deepeel (566) avance donc
déjà de trois trames, le HLE de quatre. Le BIOS de référence est **euro**
(`sp-s2.sp1`, CRC32 `9036d879`) : le film ne pin pas de BIOS dans son
`SyncSettings.json`, MAME prend son défaut Europe MVS Ver. 2. La mention
« US MVS v2 » plus haut dans ce journal est une erreur de nommage ; le code
(`dpmovie.c`, `ng_cart_load`) retombe bien sur `euro`.

### Frontière de trame au VBlank (2026-12-08)

Le runtime avançait `s->frame`, émettait `NG_FRAME` et fixait
`picture_ready` au début du balayage visible (`phase == frame_phase`, phase 0),
alors que le BIOS échantillonne les manettes au VBlank et que la capture de
référence BizHawk/MAME prend sa « fin de trame N » au VBlank. L'entrée du film
était donc appliquée une fraction de trame trop tôt, ce qui faisait perdre un
`Down` pendant l'initialisation du menu test : deepeel ouvrait HARD DIP au lieu
de SOFT DIP et le jeu restait sur HOW TO PLAY.

Le tick de trame (compteur, `NG_FRAME`, `picture_ready`, tick HLE) est
désormais exécuté dans la branche `VBLANK_IRQ`, au même instant que
l'échantillonnage des pads. La numérotation deepeel coincide avec celle de
BizHawk. Mesuré sur `mamuuuut-metalslug.bk2` : `$D00226` passe de `0103` à
`0107` à la trame 314, les images 285-335 et 590-620 sont identiques à la
référence, à quelques lignes du HUD près sur les trames 591/597/602/607/612/617
(décalage de balayage en cours de trame, pas le compteur d'animation).

Le tick du compteur d'animation LSPC se faisait à la ligne 256, après l'image.
MAME programme son timer à VSSTART : le compteur est déjà avancé quand la trame
suivante est dessinée. Conséquence mesurée : `lspc[8]`/`[9]` avaient un cran de
retard sur `bz_spritegen[0]`/`[2]` aux trames d'incrément, et les trames
622/627/632 différaient de 960 à 2 880 pixels, puis des milliers de pixels sur
les sprites animés à partir de 2030. Le tick se fait désormais au début du
balayage visible (ligne 16), avant `video_boundary` : compteur identique à
MAME, trames 618-650 identiques, et l'écart des trames 2080-2120 tombe de
1 619-1 899 pixels à 64 pixels.

Résidu : les 64 px restants (trames 2080-2120), les bandes d'une ligne des
trames 591/597/… et l'objet clignotant créé en plus à la trame 4557 viennent du
compteur BIOS `$106F28` (phase des clignotements), en avance d'un cran sur MAME
— incrémenté aux mêmes trames mais une fois de trop à la transition d'écran du
démarrage. Variables de jeu et entrées identiques : ce n'est pas un défaut du
rendu.

### Fidélité matérielle : multiplicateur du 68000 (2026-12-09)

Le runtime Neo Geo utilisait `MD_FIXED_MULTIPLY_TIMING` (54 cycles fixes pour
MULU/MULS, le tableau 68000 de MAME) pour toutes ses exécutions. Le MC68000
consomme `38+2n` cycles (manuel Motorola, section 8 ; `n` = bits à 1 de la
source pour MULU, transitions 01/10 de la source<<1 pour MULS), soit 38 à 70.
Le champ `NgMain.mul_fixed` garde les 54 clocks pour rejouer un film enregistré
sur un cœur dérivé de MAME, et `NG_MAME_ALU_TIMING=1` l'active ; sans lui, le
multiplicateur suit le matériel. Les opérations de bit sur registre de données
(6/8/10/8, +4 en immédiat) et les temps d'adressage effective concordent déjà
avec le manuel ; DIVU/DIVS gardent le modèle microcode variable.

### Horloge RTC et phase du compteur BIOS (2026-12-09)

Deux écarts d'émulateur ont été isolés dans le profil de compatibilité MAME,
sans changer le défaut matériel du runtime :

- DIVU/DIVS : la table 68000 de MAME les fixe à 140/158 clocks ; le MC68000
  exécute son microcode variable. `NgMain.mul_fixed` (déjà utilisé pour
  MULU/MULS) sélectionne aussi ces valeurs fixes.
- uPD4990A TP : après la commande 7 (4096 Hz), le BIOS rejoué par MAME observe
  encore une impulsion à 1 Hz sans front à l'écriture. Sans cela, notre BIOS
  quitte sa boucle de palette une demi-seconde trop tôt : le cartouche démarre
  deux trames avant la référence et `$106F28` reste en avance d'un cran, ce qui
  crée un objet clignotant de plus à la trame 4557. `NG_MAME_RTC_TP=1` reproduit
  l'observation ; par défaut la puce bascule immédiatement à 4096 Hz.

Avec les deux réglages : menu 285-335 identique 51/51, première instruction
cartouche trame 569 (`$05A868`), `$106F28` identique, fenêtre 4400-4700
pixel-identique sauf 48 px transitoires à la trame 4468.
