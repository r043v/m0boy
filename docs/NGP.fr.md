# Neo Geo Pocket / Neo Geo Pocket Color (`--system ngp`)

`--system ngp` (extensions `.ngp`, `.ngc`, `.ngd`) génère deux formes de
projets : le harness hôte (`--target desktop`, images PPM et WAV hors
écran) et la **fenêtre PC** (`--target pc`) — le shell SDL2 commun
(`targets/ngp/platform/ngp_pc.c`) : clavier (flèches, X = A, Z = B,
Entrée = Option, Échap quitte), manette SDL2, son T6W28 en file SDL,
`--frames`/`--ppm` pour une passe hors écran, `--input`/`--record-input`
pour les sessions (le dialecte du harness). La cartouche est embarquée
dans l'exécutable, ou chargée au démarrage avec `--rom-external` (le
projet ne porte alors aucun octet de cartouche ; `--rom FILE` ou le
fichier à côté de l'exécutable, reconnu par taille et CRC-32).

Les deux formes impriment le même `run_hash` (la recette du fingerprint
est la même). Le e2e (`tests/test_ngp_e2e.py`) tient deux cartouches
synthétiques (mono et couleur, `tests/ngp_fixture.py`) : déterminisme du
hash, compteur V-INT, image évolutive, palettes couleur, aller-retour
d'état, hash identiques entre l'interpréteur du dépôt, le harness généré
et la fenêtre PC. Il y ajoute des programmes aléatoires à graine fixe
(`tests/ngp_stress.py`) couvrant les instructions spécialisées, avec et
sans le timer H-INT, le timer son et le Z80 qui interrompent : hash
identiques entre le code traduit, `--interp` et le harness du dépôt.

```bash
build/bin/m0recomp --system ngp "game.ngc" --target pc -o out/game_pc
cmake -G Ninja -S out/game_pc -B out/game_pc/build && ninja -C out/game_pc/build
out/game_pc/build/game_pc --frames 300 --ppm shot.ppm
# frames=300 pc=200039 run_hash=…   (le harness donne le même)
```

## La machine

- **TLCS-900H** (`targets/ngp/runtime/ngp_cpu.c`) : l'interpréteur est la
  référence et reste dans chaque projet ; l'émetteur TLCS-900H → C
  (section plus bas) traduit ce que la couverture deepeel contient, tout
  le reste reste interprété. L'espace d'adressage est plat sur 24
  bits, avec les banques de registres XWA/XBC/XDE/XHL et les index
  XIX/XIY/XIZ/XSP ; les 16 conditions portent sur les drapeaux S/Z/V/C et
  DJNZ apporte sa propre condition. Le décodeur statique de deepeel
  (`src/cpu/tlcs900/` côté deepeel) a été réconcilié instruction par
  instruction avec cet interpréteur : les octets d'opérande `(mem)`
  précèdent l'octet d'opération, les décades ALU suivent `SRC_ALU`,
  l'ordre des registres 8 bits est celui du runtime (`reg_b`).
- **K2GE** (`ngp_gfx.c`) : le mode suit l'octet 0x23 de l'en-tête
  (0x00 mono, 0x10 couleur — la cartouche sait sur quelle console elle
  tourne, et une cartouche couleur-aware mono comme Samurai Shodown!
  lit le tampon BIOS 0x6F92). Palette, sprites, VRAM et copy tunnel
  tracés ; `ngp_trace_dma` (build `NGP_TRACE`) expose les copies pour le
  pont deepeel.
- **T6W28 + Z80 son** (`ngp_psg.c`, `ngp_z80.c`) : le PSG du pocket et
  le Z80 partagé avec le SG-1000. Le Z80 son est traduit par la plateforme
  RAM du traducteur Z80 commun (`recompiler/src/cpu/z80/ram_code.cpp`) quand
  la couverture contient ses instructions (`z80 ADRESSE OCTETS`) ; sinon il
  reste interprété.
- **BIOS synthétisé** (`ngp_bios.c`) : l'amorce n'exécute pas le code
  d'allumage réel ; le runtime écrit lui-même l'espace de travail que le
  BIOS aurait rempli — l'entrée de l'en-tête (0x1C, 24 bits), le
  catalogue, le nom, le mode, la table des 18 vecteurs en RAM $6FB8
  (repli RETI), le tampon de la manette $6F82, le tampon « machine
  couleur » 0x6F91/0x6F92, le type de flash sondé 0x6C58.
- **Manette** : 9 sondes de valeur dans le pont deepeel (`--pad-full`
  pour les 256 masques, hors défaut).

## L'en-tête et les variants d'image

L'en-tête fait 0x30 octets : licence (28 octets), entrée 24 bits (0x1C),
catalogue (0x20), sous-catalogue (0x22), mode couleur (0x23), nom (12
octets à 0x24, ASCII ou UTF-16 côté japonais). Certains dumps portent un
préfixe de copieur : l'en-tête est alors à 0x20100 et le préfixe est
retiré (même règle côté deepeel), l'image se mappe ensuite à plat depuis
$200000. `m0recomp --info` imprime `system=ngp`, le titre, la taille et
`colour=yes|no`.

## Les sauvegardes

La cartouche sauvegarde dans sa propre flash ; le runtime interprète les
commandes de la puce (déverrouillage `AA`/`55`, remise à zéro `F0`, effacement
d'un secteur de 8 Kio par `80` puis `30`, programme `A0`) au lieu de prendre
chaque octet de commande pour une donnée. Il écrit les fenêtres flash dans sa
copie et le harness/la fenêtre persiste le tout :
fichier `<cartouche>.ngpflash` à côté de l'image passée en argument, sinon
`<programme>.ngpflash` dans le répertoire courant ; `--ram-out`/`--ram-in`
forcent le chemin. Le fichier porte le nombre d'octets attendus en tête,
un fichier d'une autre cartouche est ignoré au chargement.

## Le pont deepeel

`m0boy ROM.ngc` lance deepeel (intégré au build ou `DEEPEEL=` sur le
chemin) quand aucune couverture ne se trouve à côté de la ROM
(`<nom>.deepeel/`), et garde les sorties (`.cov`, carte PNG, `.rtcode`)
à côté de la cartouche. Cette couverture est la seule source de la
traduction : aucune analyse statique n'ajoute de code.

## L'émetteur TLCS-900H → C

`m0recomp --system ngp ROM --coverage jeu.cov` produit `src/ngp_gen.c`.
Seules les têtes d'instruction de la couverture sont traduites (les
marques spéculatives et les données sont écartées) ; sans couverture, le
projet est purement interprété. Le modèle est la « machine fidèle » de
`docs/RECOMPILATION-MODELE-SATURN.fr.md` :

- **Régions** : une fonction C par suite de code couvert (96 instructions
  au plus). On y entre aux cibles de branchement, après un saut ou une
  instruction interprétée, et au moins toutes les huit instructions.
- **Registres** : la banque courante et XIX/XIY/XIZ/XSP vivent dans des
  variables C ; ils ne sont rendus à la machine que lorsqu'elle les lit.
- **Drapeaux** : les opérandes du dernier calcul sont gardés, et les
  drapeaux calculés seulement à la lecture (branchement, sortie,
  interprétation). Un saut après `CP` compare directement les opérandes.
- **Temps** : un décompte jusqu'au prochain évènement (fin de ligne, pas
  de timer, Z80 son à servir, interruption acceptable). Chaque
  instruction le décrémente ; à zéro, son `ngp_tick` est joué réellement.
  Les évènements tombent donc sur la même instruction qu'en
  interprétation. Quand seul le Z80 est à servir, les horloges que lui ne
  voit pas sont comptées plus tard.
- **Mémoire** : RAM de travail, fenêtre cartouche 1 en lecture, palette,
  sprites, cartes et tuiles du K2GE, et en lecture d'octet la manette
  `$6F82` et la ligne `$8009` sont accédées directement. Tout autre accès
  passe par l'interpréteur.
- **Attentes** : un saut arrière fermant une boucle d'attente rend la main
  à `ngp_run_frame`, qui la saute comme en interprétation.
- **Repli** : une instruction non spécialisée est exécutée par
  l'interpréteur (`ngp_step`), puis la région reprend. Restent ainsi
  interprétés : MUL/DIV, les opérations de bloc (LDIR, CPIR), les
  décalages en mémoire, LDC, les banques de registres nommées
  explicitement, les E/S et les registres K2GE à effet.
- **Garde** : une région dont un bloc de flash de 8 Kio a été réécrit, ou
  une lecture d'état flash en cours, repasse à l'interpréteur.

**Oracle** : `--interp` à la génération donne un projet sans code traduit ;
`--interp` au lancement du harness désactive les régions TLCS et le Z80 son
traduit dans le même binaire. `--meta-code-budget N` plafonne le nombre
d'instructions traduites.

### Le Z80 son traduit

Le Z80 son vit dans les 4 Kio de RAM partagée (adresses Z80 0000-0FFF). Le
harness l'enregistre avec `--coverage FILE` (une ligne `z80 ADRESSE OCTETS`
par instruction exécutée) et le générateur produit `src/ngp_z80_gen.c` par
`z80tr::emit_ram_code`, déjà partagé avec le son de la Mega Drive. Chaque
région est gardée par une comparaison de ses octets, avec un cache par époque
invalidé par les écritures de la RAM partagée du TLCS, du micro-DMA, du Z80 et
des chargements d'état ; une écriture dans une instruction traduite rend la
main au répartiteur, puis à l'interpréteur si les octets ne correspondent
plus. L'arrêt à chaque instruction reste exact (`sync_each_instruction`) mais
la vivacité des drapeaux reste paresseuse ; le compteur `R` n'est suivi que si
la couverture contient `LD A,R`. Le TLCS et le Z80 son gardent leurs
interpréteurs comme repli et comme oracle (`--interp`).

### Mesures

Instructions de l'hôte (x86-64, `perf stat -e instructions:u`, GCC -O3)
sur 600 trames des programmes générés de `tests/ngp_stress.py`, avec la
couverture de leur propre trace. Le coût « net » retranche celui du même
programme arrêté sur `HALT` (vidéo, lignes, Z80) et se divise par le
nombre d'instructions exécutées par l'invité. « Avant » est l'ancien
émetteur (une fonction par instruction). Les hash sont identiques.

| Programme | Interpréteur | Avant | Régions |
| --- | ---: | ---: | ---: |
| boucles (copie, calcul, appels) | 269,8 | 247,1 | **25,7** |
| boucles, Z80 son actif | 260,4 | 235,9 | **59,0** |
| instructions aléatoires | 278,9 | 242,0 | **46,3** |
| instructions aléatoires, Z80 et ses interruptions | 269,1 | 232,4 | **75,2** |

Avec le Z80 actif, il est servi environ toutes les deux instructions de
l'hôte principal pour garder l'entrelacement exact : c'est l'essentiel du
surcoût.

Sur un jeu réel (Metal Slug 2nd Mission, couverture deepeel partielle,
19 279 instructions traduites), ce sont des observations de l'outil, en
milliards d'instructions hôte au total, vidéo et Z80 compris :

| Passe | Interpréteur | Avant | Régions |
| --- | ---: | ---: | ---: |
| 1800 trames sans entrée | 5,74 | 5,68 | **5,63** |
| 3600 trames, manette aléatoire (graine 7) | 21,73 | 20,39 | **15,56** |
| 6000 trames, manette aléatoire (graine 12345) | 19,63 | 19,15 | **17,26** |

Le gain y est bien moindre que sur les programmes générés : la vidéo, le
Z80 et les attentes sautées dominent, et une partie du code (copié en
WRAM, ou absent de la couverture) reste interprétée.

#### Z80 son

Programme synthétique : le TLCS téléverse dans la RAM partagée `LD HL,0x0F00;
INC A; ADD A,C; XOR B; LD (HL),A; ADC A,D; JP 0x0003`, active le Z80 puis
s'arrête en `HALT` ; 60 trames, 554 001 instructions Z80 exécutées. Le coût
fixe est retranché en mesurant la même cartouche qui écrit `AA` à `0xB9`
(Z80 désactivé). Relevés `perf stat -e instructions:u`, médiane de 7 mesures,
x86-64, GCC -O3, couverture `z80` seule (le TLCS reste interprété dans les
deux cas) :

| Z80 son | Calcul | Attente | Net | Par instruction invitée |
| --- | ---: | ---: | ---: | ---: |
| avant : interpréteur (`--interp`) | 83 631 197 | 41 670 419 | 41 960 778 | 75,7 |
| après : traducteur commun | 48 563 471 | 41 670 010 | 6 893 461 | **12,4** (−83,6 %) |

Quand le TLCS avance d'un pas à la fois (boucle `JR $` au lieu de `HALT`), le
même calcul donne 61,0 → 60,0 instructions hôte par instruction invitée : le
gain reste faible tant que chaque instruction Z80 paie une entrée de région.
Les `run_hash` et les états sauvegardés sont identiques à l'interpréteur.

## État et limites

- Interpréteur + code traduit sur desktop et pc (**vérifié** : hash
  identiques sur les cartouches synthétiques et les programmes
  aléatoires, et sur les passes du jeu réel ci-dessus).
- Le code exécuté hors cartouche (copié en WRAM) est interprété : la
  couverture indexée par la ROM ne le désigne pas encore.
- La fenêtre 2 (`$800000`) est traduite comme code, mais ses données sont
  lues par l'interpréteur. La fenêtre PC n'a pas d'option `--interp` au
  lancement.
- Les surfaces matérielles suivent le même inventaire que la couverture
  deepeel (voir `docs/COUVERTURE.fr.md` §3.7 côté deepeel) : le port de
  communication (SIO) n'est pas modélisé, la RTC est lue statique.
- Cibles : `desktop` et `pc` (pas de console : la traduction n'a été
  mesurée que sur x86-64).
