# SNES (`--system snes`)

Le système `--system snes` produit un projet `--target desktop` (le harness
headless) ou `--target pc` (la fenêtre SDL2). Le cœur : le 65C816 interprété
ou recompilé en C devant le bus LoROM/HiROM, le PPU rendu ligne par ligne,
le S-SMP (SPC700) et le S-DSP interprétés. Ce n'est pas un firmware pour les
consoles : la matrice de capacités tient le SNES hors du META et du Pokitto
(le runtime demande ~436 Kio de RAM). Les modes 5/6 et l'EXBG du mode 7 ne sont
pas implémentés (fenêtres, mosaïque, math de couleur et écho du DSP le
sont). Le timing
CPU, DMA et vidéo est approximatif et n'a pas été comparé à une SNES ; les
per-diagnostiques ci-dessous ne sont ni un émulateur de référence ni une
preuve de compatibilité.

```sh
cmake -G Ninja -B build . -DBUILD_TESTS=ON && ninja -C build
build/bin/snes_host chemin/vers/cartouche.sfc --frames 120 --capture logs/snes.ppm --wav logs/snes.wav
```

La capture est une image PPM 256 × 224, le son un WAV 32000 Hz stéréo. Les
ROMs restent hors du dépôt. `--input fichier.txt` accepte des lignes
`frame boutons` (`0 start`, `5 right+b`) ; les noms sont `b`, `y`, `select`,
`start`, `up`, `down`, `left`, `right`, `a`, `x`, `l` et `r`. `--interp` force
le chemin interprété d'un projet natif, `--coverage` écrit le profil du
recompilateur.

## La machine

- **65C816** : les 256 opcodes interprétés (la matrice WDC : pénalités de
  page, de largeur et de page directe ; le mode décimal dans les deux
  largeurs, la même formule BCD des deux chemins ; l'émulation) et
  recompilés — l'émetteur pose le MDR du fetch à chaque instruction, si bien
  que les lectures en bus ouvert donnent la même valeur des deux chemins.
  Les vecteurs suivent le mode du processeur (BRK/COP/NMI/IRQ prennent la
  table native $FFE4-$FFEE ou celle d'émulation $FFF4-$FFFE), et les JMP
  indirects (abs), (abs,X) et [abs] lisent leur pointeur dans le banc
  programme K, jamais DBR.
- **Unité de multiplication/division** ($4202-$4217) : WRMPYA (8×8 signé →
  produit $4216/7) et WRDIV (16/8 non signé → quotient $4214/5, reste dans
  $4216 ; division par zéro = $FFFF/$FF), les opérandes verrouillées à
  l'écriture comme sur la puce.
  La SRAM de la cartouche (taille de l'en-tête : en HiROM $6000-$7FFF des
  banques $20-$3F/$A0-$BF, en LoROM les banques $70-$7D/$F0-$FF) et le port
  WRAM sont mappés. Les modes de cartouche : LoROM, HiROM et ExHiROM (l'en-tête
  à $40FFC0, checksum apparié et nibble de map 5 ; banques $C0-$FF au début
  du fichier, $00-$3F/$80-$BF à $400000) — l'ExHiROM n'a pas tourné sur une
  ROM réelle, la détection et les fenêtres sont celles de la référence.
  En LoROM, les banques $40-$7D renvoient la ROM aussi (miroirs de
  $00-$3D) — Yoshi's Island y lit ses données ; l'oubli laissait la
  cartouche en bus ouvert.
- **PPU** : VRAM/CGRAM/OAM et leurs ports, le DMA général (modes 0-7) et le
  HDMA (tables directes et indirectes, une unité par ligne pendant le
  HBlank), les timers d'IRQ H/V ($4207-$420B, le niveau de TIMEUP), les
  limites d'objets (32 sprites, 34 tuiles par ligne, les drapeaux de $213F)
  et le rendu par ligne des modes 0-4 (offset-per-tile, direct color) et du
  mode 7 (matrice affine, hors EXBG). Les fenêtres ($2123-$212F : deux
  fenêtres par couche, inversions, ET/OU/XOR/XNOR, TMW/TSW), la math de
  couleur ($2130-$2132 : clip noir et prévention par la fenêtre de couleur,
  addend fixe ou sous-écran, addition/soustraction, half) et la mosaïque
  ($2106) entrent dans le compositing : chaque ligne compose un écran
  principal et un sous-écran. Les lignes gardent les registres tels
  que le code les a laissés : une écriture pendant le HBlank d'une ligne
  atteint la suivante.
- **APU** : le SPC700 interprété (les 256 opcodes avec leurs cycles, +2 par
  branche prise ; les timers à 8/64 kHz, un compteur 8 bits comparé à la
  cible, 0 valant 256, remis à zéro quand le bit de marche monte ; sorties
  $FD-$FF sur quatre bits, effacées à la lecture), la RAM A de 64 Kio et l'amorce IPL
  simulée en C suivant le protocole réel de la ROM IPL (pas de ROM exécutée).
  Le DSP rend l'écho (le tampon dans la RAM A, le FIR à huit prises, le
  feedback, le EDL et les EVOL, les écritures coupées par ECEN), le bruit
  ($4E, le LFSR de $6C), la modulation de pitch (PMON) et l'interpolation
  gaussienne — les algorithmes du noyau bsnes ; l'échantillon stéréo sort
  tous les 32 cycles SPC (1024000/32000), le rythme du ring est celui
  d'une SNS et le WAV du harnais est à 32000 Hz.
  à la remise à zéro le S-SMP répond $AA/$BB sur les ports 0/1 ; $CC sur le
  port 0 avec le mot de destination dans $2142/3 ouvre un transfert (octet
  haut non nul = blocs, nul = saut) ; chaque octet porte son compteur sur
  $2140, que le S-SMP renvoie en guise d'accusé ; un compteur signé en avance
  termine le transfert (port 1 nul = sauter à l'adresse, sinon bloc suivant,
  compteur reparti à zéro). Le SMP n'exécute la RAM A qu'une fois ce
  transfert terminé par le saut. Un pilote qui saute de nouveau dans la
  fenêtre IPL ($FFC0, lue comme ROM tant que le bit 7 de $F1 est levé) y
  retrouve le protocole : page zéro effacée, ports $AA/$BB, nouveau
  transfert. Le S-CPU et le S-SMP se synchronisent à chaque accès aux ports
  $2140-$217F, et à chaque tranche de trame.
  Le S-DSP rend huit voix BRR
  (filtres, bouclage, drapeaux de fin) avec ADSR ou GAIN, le pitch compteur
  et les volumes, dans un anneau que le harness et la fenêtre drainent à
  32000 Hz.
- **Pad** : un contrôleur en lecture série ($4016) et automatique ($4218,
  temps approximé à trois lignes).
- **DSP-1** : la cartouche qui déclare le coprocesseur (octet chipset
  $FFD6, $03-$06) voit sa
  fenêtre de registres répondre au protocole : LoROM banques
  $30-$3F/$B0-$BF dès $8000, HiROM banques $00-$0F/$80-$8F à $6000-$7FFF ;
  octet pair = DR (données), octet impair = SR (état). La machine
  d'états du protocole (DRC/DRS/RQM, les commandes figées $1A/$2A/$3A, le
  mode continu du raster $0A) et les commandes mathématiques calculées
  directement suivent la rétro-ingénierie publiée de la puce (Overload,
  The Dumper, Neviksti, Andreas Naive) : multiplications, triangle,
  rayon/distance/range, rotate/polar, les matrices d'attitude A/B/C et
  objective/subjective/scalar, gyrate, et la projection complète
  (parameter $02, raster, target, project $06) avec les tables de la ROM
  de données de la puce — constantes publiées, du code et non des
  données de cartouche. Testé par `dsp1_test` (multiplication, triangle,
  rayon, détection de puce $0F, l'invariant target(0,0) == (Cx,Cy), la
  projection du centre écran en (0,0)) ; **aucune ROM DSP-1 dans la
  collection locale : le protocole n'a pas tourné dans un jeu réel**.
- **SuperFX (GSU)** : la cartouche qui déclare le coprocesseur (l'octet
  de type $15, ou le map byte $13/$14) attache le cœur interprété de
  `snes_fx.c` : les seize registres 16 bits (R15 compteur programme, R14
  l'adresse du tampon ROM), les drapeaux SFR (go, alt1/alt2, le report de
  l'IRQ), le pipeline de deux octets, le cache d'instructions de 512
  octets indexé par CBR, les tampons ROM/RAM avec leurs latences, le
  cache de pixels du tracé (COLOR, PLOT, RPIX, les modes de la trame de
  SCBR/SCMR, le dithering et la transparence de POR) et la RAM du GSU
  (64 Kio, la fenêtre du CPU aux banques $70-$7F). Les sémantiques
  suivent celles publiées du GSU (le cœur bsnes comme référence de
  lecture, implémentation C maison). Horloge : le CPU crédite six coups
  d'horloge GSU par cycle aux mêmes tranches que l'APU et à chaque accès
  de registre ; la fenêtre de registres ($3000-$34FF, banques
  $00-$3F/$80-$BF, comme bsnes ; $6000-$7FFF est la RAM du GSU, 32 Kio,
  qui démarre à 0xff) répond comme la puce (R0-R15, SFR avec l'acquittement
  de l'IRQ par $3031, PBR, ROMBR, CBR, SCBR/SCMR/CLSR, le registre de
  version $04) et l'octet haut de R15 met le drapeau go. Pendant que le
  GSU tient le bus (go et RON/RAN), les lectures ROM du CPU voient le
  motif de collision de la puce et sa RAM reste muette. L'IRQ du STOP
  monte sur la ligne du CPU jusqu'à la lecture de $3031. Le framebuffer
  du GSU atteint la VRAM par le DMA du jeu (la fenêtre RAM $70-$7F),
  sans chemin spécial dans la PPU. Testé par `fx_test` (IWT, FROM, MULT,
  COLOR, PLOT à travers la fenêtre, le cache de pixels, STOP et son
  IRQ). Le mode précis sort des régions sur tout accès $3000-$34FF.
  **Yoshi's Island (la ROM SuperFX de la collection locale) : pas
  d'écran titre. Dernière trace comparée, antérieure à la réécriture du
  SPC700 : Le CPU et le GSU suivent bsnes instruction par instruction ; la
  divergence est au handshake APU ($2140-$2143) : la taille de bloc lue
  est 0x7e74 au lieu de 0x45. À tracer côté S-SMP/IPL**.
- **SA-1** : le type d'en-tête $33/$34 attache une seconde puce 65816 —
  le même interpréteur, seconde instance (pas de régions recompilées,
  trois coups d'horloge par cycle du S-CPU, ses propres vecteurs CRV/CNV/
  CIV par le champ vec_custom du cœur) avec son bus : I-RAM 2 Kio
  ($3000-$37FF du S-CPU aussi, protections SIWP/CIWP par page), BW-RAM
  256 Kio (fenêtre 8 Kio du S-CPU à $6000-$7FFF projetée par $2224,
  banques linéaires $40-$4F ; le mode bitmap et le DMA ne sont pas
  modélisés), la ROM par les banques Super MMC ($2220-$2223). Le dialogue
  passe par $2200-$23FF : CCNT/SCNT (les nibbles de message smeg/cmeg, les
  demandes d'IRQ et de NMI, la sortie de remise à zéro), SIE/SIC/CIE/CIC,
  le bit ivsw qui fait répondre SNV/SIV aux vecteurs IRQ du S-CPU
  ($00:FFEE-F), et l'unité arithmétique ($2250-$2254, résultat 40 bits à
  $2306-$230B : multiplication signée, division non signée, sigma) — les
  opérandes se verrouillent à l'écriture de MBH. La demande d'IRQ de la
  puce monte sur la ligne du S-CPU avec celle du GSU. Testé par
  `sa1_test` (les trois commandes arithmétiques, un programme en I-RAM qui
  rend le message + 1 avec son IRQ, les fenêtres BW-RAM croisées, la main
  de vecteur). **Aucune ROM SA-1 dans la collection locale : le protocole
  n'a pas tourné dans un jeu réel**.
- **Timing du bus** : le DMA général et le HDMA volent leur temps de bus au
  CPU (modèle : 16 cycles de démarrage par canal, 8 par octet ; la tranche
  d'atterrissage d'un DMA lancé en plein milieu est approximative, le total
  sur la trame est exact) ; le S-SMP et le S-DSP gardent le temps complet de
  leur ligne (ils tournent en parallèle sur la machine). Le H-IRQ en
  dessous du dot 256 coupe la partie visible à son dot ; au-delà, il reste
  sur la frontière après le HDMA.

### Ce qui n'est pas modélisé

Le délai de cinq échantillons du KON, les entrées EXTL/EXTR, le half du
fixed color, les tables ADSR prises une à une (les formes et les périodes
documentées sont celles du code) ; les modes PPU 5 et 6, l'EXBG du mode 7 ;
le half sur l'addend fixe (le modèle halve toujours le second opérande, la
quirk matérielle du fixed color n'est pas tranchée) ; la tranche où atterrit
un DMA lancé en plein milieu d'une tranche (le total sur la trame est
exact) ; le HTIME au-delà du dot 256 (la comparaison tombe sur la frontière
après le HDMA) ; la table de cycles du SPC700 et son DIV en dépassement
n'ont pas été comparés à une machine ; le temps de lecture automatique
exact. Les jeux dont les régions recompilées s'étendent au-delà d'une
frontière de ligne s'arrêtent à l'instruction suivante du mode rapide : le
contrat native == interpréteur est celui du mode précis.

## Le recompilateur 65C816 → C

Comme le HuC6280 de la PCE : une instance d'instruction est une adresse
24 bits sous un contexte (K, DBR, page directe, drapeaux M/X/E), la marche
statique part du vecteur de reset et suit ce qu'elle prouve — chaque
instruction porte le contexte *résultant* de ce qui la suit (un SEP, un
XCE ou un TCD le change) et les régions n'enchaînent que l'instance qui
porte ce contexte-là —, et le
dispatcher n'entre dans une région que si le contexte de la machine
correspond encore. Les régions se construisent contexte puis adresse (le
tri (pc, contexte) du map entrelace les instances d'un même span sous ses
plusieurs contextes et les éclate, comme sur la PCE — même correction,
même jour). Le mode précis vérifie le budget après chaque
instruction et sort avant toute accès possible à l'I/O ; le mode rapide ne
vérifie qu'aux étiquettes — c'est lui qui exécute les formes longues et
les lectures en bus ouvert à l'intérieur d'une région.

```sh
build/bin/m0recomp --system snes cart.sfc --target desktop -o projet --meta-precise
host/build/cart_host --interp --coverage cov.txt   # le profil, 120 images de jeu
build/bin/m0recomp --system snes cart.sfc --target desktop -o projet --meta-precise --coverage cov.txt
```

`--snes-sweep` ajoute au parcours les cibles des JSR, JMP, JSL et JML
trouvés dans toute la cartouche (`m0boy/sweep.h`) : chacune sous les deux
contextes les plus fréquents du parcours dans la même tranche de 32 Kio
(64 Kio en HiROM) du fichier, aucune dans une tranche où rien n'a été
atteint. Ces instances spéculatives ne s'exécutent que si la machine arrive
à cette adresse sous ce contexte ; elles prennent ce que `--meta-code-budget`
laisse, 16 384 sans budget, et grossissent le projet (Dr. Mario avec son
profil exploré : 13 466 à 27 012 instructions, construction deux fois plus
longue, empreintes natives et interpréteur égales à 120, 900 et 3 000
trames). Le budget retire désormais les instances au-delà de la limite, les
dernières atteintes d'abord ; avant, il était sans effet sur SNES.

La couverture est celle du S-CPU (le SA-1, jamais recompilé, n'y entre
pas) et chaque contexte est lu dans les registres au moment de
l'instruction. Les profils produits avant cette lecture portaient le
contexte du début de la tranche : à régénérer.

Sans joueur ni script, `--explore TRAMES --random GRAINE` (avec
`--coverage`) fait jouer la cartouche à l'explorateur commun
(`targets/common/host/m0_explore.h`) : des segments de 8 à 40 s repartant du
début ou d'une copie de la machine prise là où du code inédit a été atteint ;
les deux boutons de l'explorateur changent de paire à chaque segment (B/Y,
A/X, B/A, L/R, Select/Y). L'exploration tourne sur l'interpréteur, sans son
conservé. Observations à 30 000 trames, graine 1, contre 3 000 trames sans
entrée (adresses couvertes) : Dr. Mario 4 787 contre 1 354, Yoshi's Island
5 108 contre 1 880, Bucket 4 240 contre 3 892, Illusion of Gaia 3 572 contre
3 556 (le jeu reste bloqué).

`--rom-trace-out TRACE` (suffixe `.gz` : compressée) consigne dans l'ordre
les accès à la ROM et à la RAM de cartouche d'une exécution, au format commun
de `targets/common/host/m0_rom_trace.h`, lu par `build/bin/m0romsim ROM
TRACE`. L'exécution passe par l'interpréteur, avec les mêmes empreintes. Les
octets d'instruction du S-CPU sont des « fetches » ; ses données, les
vecteurs, le DMA, le HDMA, le SuperFX et le SA-1 des lectures de données.
Les coûts simulés par `m0romsim` sont ceux du firmware Game Gear : ils ne
disent rien d'un portage SNES.

Un hôte compilé avec `SNES_TRACE` peut aussi poser les observateurs de
`snes_sinks` (`snes.h`) : chaque octet de ROM lu avec son usage (donnée,
fetch, DMA, GSU, SA-1), la RAM de cartouche (SRAM, RAM du SuperFX, BW-RAM vue
du S-CPU), les registres de la page d'E/S et des coprocesseurs, et chaque
transfert DMA ou unité HDMA (canal, adresse du bus A, registre du bus B,
octets). Les accès du SA-1 à ses propres registres, à l'I-RAM et à la BW-RAM,
et ceux du GSU à sa RAM, ne sont pas observés.

La recherche de profil commune enchaîne ces parties et fusionne leurs
couvertures (adresses, contextes, compteurs) :

```sh
python3 tools/profile/m0search.py run --system snes --harness build/bin/snes_host \
    --rom cart.sfc -o output/snes-search --frames 1500 --sessions 4 --seed 7
build/bin/m0recomp --system snes cart.sfc --target desktop -o projet --meta-precise \
    --coverage output/snes-search/coverage.merged
```

La session `explore` est celle de `--explore` (trames × sessions), suivie de
la session sans touches et des rejeux `--input` ; `--no-explore` les remplace
par des scripts tirés au hasard. `compile.sh` et `play.sh`, liés aux
firmwares de console, ne s'appliquent pas au SNES.

Le balayage de la collection (`tools/snes_sweep.py`) enchaîne les deux pour
chaque `.sfc`/`.smc` d'un répertoire : le harnais interpréteur joue les
trames (le profil), le convertisseur repasse avec, et l'hôte du projet
construit doit imprimer le run_hash et les cycles de son `--interp` —
`python3 tools/snes_sweep.py roms/snes --frames 300`, le bilan va dans
`logs/snes_sweep.txt`. Un répertoire sans ROM se déclare et sort à zéro.

## Ce qui a été vérifié

- Les tests C (`ctest -R snes_runtime`) : le bus et ses miroirs, la SRAM,
  les interruptions (les deux voies, l'émulation et le natif), les appels
  longs, WAI/STP, le DMA et le HDMA (table qui peint la CGRAM), les timers
  d'IRQ (H chaque ligne, V une ligne, le niveau sans lecture de $4211), le
  DMA vidéo, les ports OAM/CGRAM, les limites d'objets, les modes 2/3/7,
  l'amorce APU complète (un programme uploadé par le protocole IPL réel arme
  une voix, l'échantillon attendu arrive dans le ring ; la signature $AA/$BB
  de la remise à zéro vérifiée), l'écho du DSP (les écritures dans le
  tampon, stoppées par ECEN) et le bruit (le LFSR sème et alterne les
  signes), la multiplication et la division ($4202-
  $4217, division par zéro comprise), les fenêtres (les deux fenêtres, leurs
  inversions, ET/OU/XOR/XNOR par couche, TMW/TSW), la math de couleur
  ($2130-$2132 : le clip noir, la prévention, l'addend fixe ou sous-écran,
  l'addition et la soustraction, le half), la mosaïque et les périodes des
  timers SPC700.
- Le e2e (`snes_native_end_to_end`) : un ROM synthétique dont la queue
  charge par LDA long,X, stocke en STA long et lit un bus ouvert — le
  projet `--meta-precise` imprime le run_hash de son `--interp` (marche
  statique puis profil), la capture est le fond rouge attendu, et la même
  égalité tient en mode rapide, seul mode où ces instructions restent dans
  une région.
- **Dr. Mario (Japan)** (LoROM rapide, 512 Kio, hors dépôt) démarre : écran
  titre, menu d'options puis partie avec un input scripté (Start au titre,
  Start pour lancer). Sans input, à 900 images l'interpréteur imprime
  `run_hash=51c67581 image_hash=29f93ffe audio_hash=8bd06c1d`
  (cycles 46302568). Le jeu sert son programme APU par le protocole IPL et
  se sert de l'unité de multiplication/division.
- **Bucket** (homebrew, 256 Kio LoROM) démarre : après 120 images l'écran
  montre son fond pointillé animé (l'empreinte d'image change d'une image à
  l'autre) et le seau — les sprites du bas — suit la croix ;
  `run_hash=5bed5e46 image_hash=410285dd audio_hash=59427325` à 120 images.
  Bucket ne boote pas le S-SMP (A-RAM vide, pas de poignée de main) : son
  silence est le silence du jeu, pas un manque du cœur.
- Les cartouches de diagnostic locales (`output/snes/`, hors dépôt), à
  120 images : CPUADC `run_hash=1139a06a image_hash=a713d1ab`, CPUMOV
  `run_hash=fe885778 image_hash=53b0775f`, CPUMSC `run_hash=38a3d350
  image_hash=4eaf47f3`.
- **Yoshi's Island** à 300 images : `run_hash=15598cbb image_hash=06b24861
  audio_hash=bd194555`. La SuperFX mappe `$40-$5F` en banques linéaires de
  64 Kio ; le jeu dépasse l'attente NMI, sans écran titre.
- **Illusion of Gaia (USA)** (HiROM, 2 Mio, hors dépôt) affiche « Nintendo
  PRESENTS », le logo Enix (lettres en partie manquantes, comparé à snes9x),
  la Terre puis l'écran titre « PUSH START BUTTON » à 1 800 images. Le projet
  `--meta-precise` (profil de 1 800 images) imprime le résultat de son
  `--interp` à 900, 1 800 et 3 600 images (`run_hash=c11dbda1
  image_hash=ef595738 audio_hash=f9f5a5fd` à 1 800). La suite du jeu (après
  Start) n'est pas vérifiée. Deux blocages précédents : `TAX`/`TAY` suivaient
  la largeur de A au lieu de celle des index (`STP` à `$83:E087`), et le
  S-SMP démarrait une instruction avant d'en avoir les cycles (le pilote son
  lisait l'octet suivant pendant l'envoi d'un morceau, puis n'acquittait
  jamais l'arrêt : écran noir à `$82:8BAC`).

Ces empreintes remplacent les précédentes après trois changements : la NMI
prend la main quelques cycles après l'entrée en VBlank (un jeu qui lit
$4210 juste avant n'est plus interrompu au milieu), le cœur SPC700 a été
réécrit, et les deux processeurs se synchronisent à chaque accès aux ports.
Le S-SMP n'exécute une instruction qu'une fois tous ses cycles accordés : ses
accès aux ports, faits sur les derniers cycles, ne sont plus vus en avance
(cela a changé le `run_hash` ou l'`audio_hash` de certaines cartouches à
l'interpréteur, par exemple Dr. Mario).
Les images des six ROMs ci-dessus (hors Illusion of Gaia) sont inchangées.
Hors la comparaison snes9x ci-dessus, ces observations ne sont comparées à
rien.

En mode natif, l'horloge du CPU est tenue à jour avant chaque accès à l'I/O
d'une région recompilée, et `BRK`/`COP` prennent le vecteur du mode courant
(le recompilateur les inversait : Illusion of Gaia, qui appelle son système
par `COP`, divergeait de l'interpréteur).

## La cible PC

`--target pc` écrit le projet SDL2 : la fenêtre joue à la résolution native
256 × 224, le son est le ring du DSP à 32000 Hz, la cartouche est embarquée.
Clavier : flèches, Z = B, X = A, A = Y, S = X, Q/E = L/R, Entrée = Start,
Maj = Select, Échap quitte ; la manette mappe A/B/X/Y et ses épaules.
L'empreinte vient de `snes_hash.h`, partagé avec le harness : une session
jouée dans la fenêtre imprime le `run_hash` et l'`audio_hash` du harness —
`tests/test_pc_target.py` le vérifie avec un script rejoué des deux côtés,
et la fenêtre tourne tête-bêche sur la CI (SDL2 requis).

## Chantiers suivants

Les modes PPU 5/6 et l'EXBG du mode 7, SA-1 (le DSP-1 et le SuperFX sont
faits), le dispatch du noyau GSU de Yoshi's Island (la commande
n'arrive pas où le noyau la lit), le DMA et le mode bitmap du SA-1, une
comparaison contre un émulateur de référence (le
bilan mednafen de la PCE), et — si un jour les budgets de RAM le
permettent — le streaming des ROMs pour les consoles.
