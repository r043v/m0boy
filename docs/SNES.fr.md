# SNES (`--system snes`)

Le système `--system snes` produit un projet `--target desktop` (le harness
headless) ou `--target pc` (la fenêtre SDL2). Le cœur : le 65C816 interprété
ou recompilé en C devant le bus LoROM/HiROM, le PPU rendu ligne par ligne,
le S-SMP (SPC700) et le S-DSP interprétés. Ce n'est pas un firmware pour les
consoles : la matrice de capacités tient le SNES hors du META et du Pokitto
(le runtime demande ~436 Kio de RAM). Le timing
CPU, DMA et vidéo est approximatif et n'a pas été comparé à une SNES ; les
per-diagnostiques ci-dessous ne sont ni un émulateur de référence ni une
preuve de compatibilité.

La fenêtre garde la sauvegarde cartouche (la SRAM de l'en-tête, au format
`.srm`) à côté du programme, `--save f` choisit le fichier ; avec `--frames`
ou `--input`, rien n'est lu ni écrit sans `--save`. La BW-RAM du SA-1 et la
RAM du GSU à pile sont sauvegardées aussi.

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
  table native $FFE4-$FFEE ou celle d'émulation $FFF4-$FFFE). Les JMP
  indirects (abs) ($6C) et [abs] ($DC) lisent leur pointeur dans le banc 0
  (avec le repli de page $xxFF pour (abs)), tandis que (abs,X) ($7C) le lit
  dans le banc programme K ; aucun ne passe par DBR. Ce point est couvert
  par `cpu_indirect_bank_test` (Star Ocean utilise `JMP ($001E)` pour
  aiguiller vers une table en WRAM).
- Les lectures, écritures et opérations ALU à adressage direct (sans index)
  prennent trois cycles S-CPU de base. Les modes indexés, les accès à
  16 bits et une page directe désalignée gardent leurs cycles supplémentaires.
- **Unité de multiplication/division** ($4202-$4217) : WRMPYA (8×8 non signé →
  produit $4216/7, le multiplicateur restant dans $4214) et WRDIV (16/8 non
  signé → quotient $4214/5, reste dans $4216/7 ; division par zéro = $FFFF et
  le dividende). Le résultat arrive après le délai de calcul de la puce,
  compté approximativement (en unités maître/6).
  La SRAM de la cartouche (jusqu’à 128 Kio selon l’exposant de l’en-tête : en HiROM $6000-$7FFF des
  banques $20-$3F/$A0-$BF, en LoROM les banques $70-$7D/$F0-$FF) et le port
  WRAM sont mappés. Les modes de cartouche : LoROM, HiROM et ExHiROM (l'en-tête
  à $40FFC0, checksum apparié et nibble de map 5 ; banques $C0-$FF au début
  du fichier, $00-$3F/$80-$BF à $400000) — l'ExHiROM n'a pas tourné sur une
  ROM réelle, la détection et les fenêtres sont celles de la référence.
  En LoROM, les banques $40-$7D renvoient la ROM aussi (miroirs de
  $00-$3D) — Yoshi's Island y lit ses données ; l'oubli laissait la
  cartouche en bus ouvert.
- **PPU** : VRAM/CGRAM/OAM et leurs ports (lecture VRAM avec son
  préchargement, adresse OAM rechargée à l'entrée en VBlank), le DMA général
  (modes 0-7) et le HDMA (tables directes et indirectes, une unité par ligne
  affichée pendant le HBlank), les timers d'IRQ H/V ($4207-$420B, le niveau de
  TIMEUP), les compteurs H/V verrouillés par $2137 ou $4201 (le point H est
  déduit des cycles de la ligne) et le produit du mode 7 ($2134-$2136).
- **Rendu**, une ligne à la fois (la ligne d'écran y est la ligne PPU y+1) :
  les modes 0 à 7 — offset-per-tile (2, 4, 6), direct color, hires 5/6, mode 7
  avec EXBG, scroll et centre sur 13 bits —, le pseudo-hires, la mosaïque, les
  objets (32 sprites et 34 tuiles par ligne, rotation de priorité, retournement
  par moitiés des sprites rectangulaires, entrelacement), les deux fenêtres et
  leur logique (TMW/TSW masquent la couche dans la zone), le sous-écran et la
  math de couleur ($2130-$2132), l'overscan (VBlank à la ligne 240, lignes
  8-231 affichées). La sortie reste 256 × 224 : une paire hires est moyennée,
  l'entrelacement n'affiche qu'une trame. Les lignes gardent les registres tels
  que le code les a laissés : une écriture dans une ligne atteint la suivante.
- **APU** : le SPC700 interprété (les 256 opcodes avec leurs cycles, +2 par
  branche prise ; les timers à 8/64 kHz, un compteur 8 bits comparé à la
  cible, 0 valant 256, remis à zéro quand le bit de marche monte ; sorties
  $FD-$FF sur quatre bits, effacées à la lecture), le registre TEST ($F0, écrit
  avec P à 0 : arrêt des timers, écriture de la RAM A, marche des timers ; ni son bit 2 ni
  ses états d'attente), la RAM A de 64 Kio et l'amorce IPL
  simulée en C avec la durée de chaque instruction SPC700 de l'amorce.
  Le DSP rend l'écho (le tampon dans la RAM A, le FIR à huit prises, le
  feedback, le EDL et les EVOL, les écritures coupées par ECEN), le bruit
  ($4E, le LFSR de $6C), la modulation de pitch (PMON) et l'interpolation
  gaussienne — les algorithmes du noyau bsnes ; l'échantillon stéréo sort
  tous les 32 cycles SPC (1024000/32000), le rythme du ring est celui
  d'une SNS et le WAV du harnais est à 32000 Hz.
  À la remise à zéro, le S-SMP efface la plage `$01–$EF`, puis publie
  `$AA/$BB` sur les ports 0 et 1. Le S-CPU place la destination dans
  `$2142/3`, le type de commande sur le port 1, puis `$CC` sur le port 0.
  Le type de commande sélectionne un transfert ou un saut à la destination.
  Pour chaque octet, le S-SMP lit la donnée, renvoie le compteur du port 0,
  puis écrit l'octet en ARAM. Les accès aux ports `$2140–$217F` et les
  tranches de trame synchronisent les deux processeurs. La simulation
  avance à la granularité de l'instruction SPC700. Le runtime accepte une
  fréquence SPC700 de substitution pour les replays de référence.
  Le S-DSP rend huit voix BRR
  (filtres, bouclage, drapeaux de fin) avec ADSR ou GAIN, le pitch compteur
  et les volumes, dans un anneau que le harness et la fenêtre drainent à
  32000 Hz.
- **Pad** : un contrôleur en lecture série ($4016) et automatique ($4218,
  temps approximé à trois lignes).
- **DSP-1** : la cartouche qui déclare le coprocesseur (octet chipset
  $FFD6, $03-$06) voit sa
  fenêtre de registres répondre au protocole : LoROM banques
  $30-$3F/$B0-$BF dès $8000, HiROM banques $00-$1F/$80-$9F à $6000-$7FFF ;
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
  $00-$3F/$80-$BF, comme bsnes ; $6000-$7FFF est la RAM du GSU, 32 ou 64 Kio
  selon l'en-tête étendu ($FFBD = 6 avec $FFDA = $33 ; 32 Kio sinon),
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
  Yoshi's Island (la ROM SuperFX de la collection locale, Europe) atteint son
  premier niveau (voir « Ce qui a été vérifié »). Le film TASVideos 2751M
  enregistré sur la ROM USA V1.0 n'est pas rapprochable de cette ROM Europe
  et reste non synchronisé.
- **SA-1** : le type d'en-tête $33/$34 attache une seconde puce 65816 —
  le même interpréteur, seconde instance (pas de régions recompilées,
  trois coups d'horloge par cycle du S-CPU, ses propres vecteurs CRV/CNV/
  CIV par le champ vec_custom du cœur) avec son bus : I-RAM 2 Kio
  ($3000-$37FF du S-CPU aussi, protections SIWP/CIWP par page), BW-RAM
  256 Kio (fenêtre 8 Kio du S-CPU à $6000-$7FFF projetée par $2224,
  banques linéaires $40-$4F), la ROM par les banques Super MMC
  ($2220-$2223). Sur le SA-1, $223F sélectionne les pixels de 4 ou 2 bits
  de la fenêtre bitmap $60-$6F. $2225 permet aussi de projeter cette
  mémoire dans la fenêtre $6000-$7FFF. Le dialogue
  passe par $2200-$23FF : CCNT/SCNT (les nibbles de message smeg/cmeg, les
  demandes d'IRQ et de NMI, la sortie de remise à zéro), SIE/SIC/CIE/CIC,
  le bit ivsw qui fait répondre SNV/SIV aux vecteurs IRQ du S-CPU
  ($00:FFEE-F), et l'unité arithmétique ($2250-$2254, résultat 40 bits à
  $2306-$230B : multiplication signée, division non signée, sigma) — les
  opérandes se verrouillent à l'écriture de MBH. Le minuteur H/V
  ($2210-$2215, compteurs lus en $2302-$2305, IRQ par $220A bit 6) est
  modélisé, linéaire compris. La demande d'IRQ de la
  puce monte sur la ligne du S-CPU avec celle du GSU. Testé par
  `sa1_test` (les trois commandes arithmétiques, un programme en I-RAM qui
  rend le message + 1 avec son IRQ, les fenêtres BW-RAM croisées, la main
  de vecteur).
  Le DMA normal ($2230-$2239) relie la ROM aux deux RAM de la puce et
  permet de copier entre elles. Il signale la fin au SA-1. La conversion
  de caractères produit des tuiles planaires de 2, 4 ou 8 bits par pixel
  en I-RAM. Le type 1 se déclenche à la lecture du premier octet de la
  tuile par le S-CPU et signale l'activation du mode au S-CPU. Le type 2
  reçoit les pixels ligne par ligne via $2240-$224F. Le DMA normal est
  exécuté à l'écriture du registre de déclenchement, sans modéliser le
  temps du transfert ni la contention du bus. Les tests utilisent des
  données synthétiques et vérifient aussi le transfert d'une tuile
  convertie vers la VRAM par le DMA général.
  Les observateurs `snes_sa1_sinks` sont disponibles avec `SNES_TRACE`.
  Ils transmettent les instructions du SA-1 avec leur contexte, les accès
  aux registres et aux octets physiques de ROM, I-RAM et BW-RAM, ainsi que
  les transferts normaux et les deux types de conversion. Les accès via
  les fenêtres et les miroirs de RAM désignent les mêmes octets physiques.
  Dans le harness, `--sa1-trace-out FICHIER` enregistre ces événements
  dans l'ordre, une ligne par instruction, accès ou transfert.
  Avec `--explore`, les nouveaux couples PC et contexte, les premiers accès
  physiques par type et les types de transfert comptent dans le score de
  recherche. Le profil de recompilation reste celui du S-CPU.
- **Autres puces de cartouche** : SPC7110 (`snes_spc7110.c`), horloges Epson
  RTC-4513 et Sharp S-RTC (`snes_rtc.c`), OBC-1 (`snes_obc1.c`), Cx4
  (`snes_cx4.c`), et les puces NEC DSP-2, DSP-3, DSP-4, ST010 et ST011
  (`snes_upd.c`) sont détectées par `snes_init` depuis l'en-tête (et le titre
  pour les DSP-n et le Cx4). Elles sont écrites d'après la documentation
  matérielle « fullsnes ». Le Cx4 et les puces NEC sont de vrais processeurs
  émulés, sans réécriture de leurs commandes : le Cx4 exécute le programme de
  la cartouche, les puces NEC celui de leur **firmware, que l'utilisateur
  fournit** (`--firmware FICHIER`, `$SNES_FIRMWARE`, `dsp2.rom`, `dsp3.rom`,
  `dsp4.rom`, `st010.rom` ou `st011.rom` à côté de l'image, ou collé à la fin
  du dump). Sans lui la puce ne répond pas, et l'hôte le dit. Le ST018 est
  détecté sans être émulé.
  Tests : `extra_mappers_test`, `spc7110_stream_test` (les trois exemples de
  flux de fullsnes), `cx4_test` et `upd_test` (petits programmes), sur données
  synthétiques. **Aucun jeu utilisant ces puces n'a été exécuté**, faute de
  ROM et de firmware locaux ; leurs durées réelles sont inconnues.
- **S-DD1** : le type d'en-tête $4x attache le décompresseur de Star Ocean et
  de Street Fighter Alpha 2 (`snes_sdd1.c`). Ses registres $4800-$4807
  (banques $00-$3F/$80-$BF) activent les canaux DMA et choisissent les quatre
  banques de 1 Mio des fenêtres $C0-$FF (les banques LoROM gardent leur
  miroir, avec le bit 7 de $4805/$4807 qui redirige $20-$3F/$A0-$BF) ; les
  lectures du DMA à source fixe en $C0-$FF reçoivent le flux décompressé à la
  volée (algorithme Golomb/PEM, état dans `machine.sdd1`, donc dans les
  instantanés). Les lectures ROM ordinaires passent par le MMC, et le
  recompilateur ne replie plus les constantes ROM d'une cartouche S-DD1.
  Vérifié sur Star Ocean : la VRAM à la trame 1800 diffère de la référence
  bsnes de 53 octets sur 65 536, et l'écran n'est plus noir.
  Réécriture du 23 décembre 2026 comparée à la version précédente : sur les
  12 000 premières trames du film Star Ocean 493M, WRAM, VRAM, A-RAM, OAM,
  CGRAM et registres S-CPU, S-SMP et S-DSP sont identiques à chaque trame.
- **Timing du bus** : le DMA général et le HDMA volent leur temps de bus au
  CPU, compté en cycles maîtres (DMA : 18 de démarrage, 8 par canal, 8 par
  octet ; HDMA : 18 par ligne, 8 par canal, 8 par octet, 16 par pointeur
  indirect) et payé en cycles CPU de six, le reste reporté. La tranche
  d'atterrissage d'un DMA lancé en plein milieu est approximative (le total
  sur la trame est exact). Le budget du CPU compte des cycles de six cycles
  maîtres ; chaque accès plus lent ajoute son supplément (lecture des octets
  de l'instruction comprise) : 8 pour la WRAM, la zone cartouche basse et la
  ROM lente, 12 pour $4000-$41FF (les ports manette série), 6 pour les
  registres et, quand MEMSEL ($420D) bit 0 est levé, pour la ROM des banques
  $80-$FF. Le rafraîchissement de la WRAM retient le CPU 40 cycles maîtres par
  ligne ; le reste sous six cycles est reporté. Les cycles internes restent à
  6. Le SA-1, sur ses propres bus, n'est pas concerné. Testé par `speed_test`.
  Le S-SMP et le S-DSP gardent le temps complet de leur ligne. Le H-IRQ en
  dessous du dot 256 coupe la partie visible à son dot ; au-delà, il reste sur
  la frontière après le HDMA. Éteindre les deux timers ($4200) retire
  TIMEUP.

### Région et manettes

Le code de destination de l'en-tête choisit la région : une cartouche PAL
tourne sur 312 lignes par trame (70 928 cycles CPU, horloge CPU 3 546 895 Hz
face au S-SMP) au lieu de 262 (59 562 cycles, 3 579 545 Hz), et $213F bit 4 le
signale. La seconde manette est absente par défaut (données à 0) ; l'option
`--input2 fichier` de l'hôte la branche, avec le même format de script que
`--input` : lecture série par $4017 et lecture automatique dans $421A/B. Ni
multitap ni souris.

### Ce qui n'est pas modélisé

Le délai de cinq échantillons du KON, les entrées EXTL/EXTR, les tables ADSR
prises une à une (les formes et les périodes documentées sont celles du code) ;
les changements de registres PPU au milieu d'une ligne, la trame impaire de
l'entrelacement, la largeur 512 en sortie ; la tranche où atterrit un DMA lancé
en plein milieu d'une tranche (le total sur la trame est exact) ; le HTIME
au-delà du dot 256 (la comparaison tombe sur la frontière après le HDMA) ; la
table de cycles du SPC700 et son DIV en dépassement n'ont pas été comparés à
une machine ; le temps de lecture automatique exact ; la ligne courte et la ligne longue des
trames impaires (NTSC et PAL entrelacé). Les jeux dont les régions recompilées s'étendent
au-delà d'une frontière de ligne s'arrêtent à l'instruction suivante du mode
rapide : le contrat native == interpréteur est celui du mode précis.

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

`--snes-sweep` a été retiré : le code à compiler vient de la couverture (voir
`docs/MULTI_SYSTEM.fr.md`). Avec un budget (`--meta-code-budget`), les instances
atteintes en dernier sont retirées d'abord.

Le code recompilé ne s'exécute que dans la fenêtre qui précède le prochain
évènement que l'interpréteur traite à chaque cycle de bus : rafraîchissement
DRAM, déclenchement du HDMA, fin de la dernière ligne, fin de tranche (marge
de 128 horloges maîtres). Les interruptions, le sommeil, le HDMA en attente et
les accès suivant ces évènements sont interprétés ; les accès à la fenêtre
d'entrées-sorties depuis une région passent par les accès chronométrés de
l'interpréteur. Sans cela, le code recompilé perdait le rafraîchissement et le
HDMA (divergence dès la première trame, constatée sur un vrai jeu) ;
`snes_native_end_to_end` le vérifie par une boucle comptée sous HDMA.

La couverture est celle du S-CPU (le SA-1, SPC700 et le GSU, jamais
recompilés, n'y entrent pas) et chaque contexte est lu dans les registres au
moment de l'instruction. Les profils produits avant cette lecture portaient le
contexte du début de la tranche : à régénérer. La lecture des profils distingue
désormais toutes les paires `(PC, contexte)` (le PC est décalé au-dessus du
contexte) : plusieurs contextes d'une même adresse ne s'écrasent plus.

La recompilation totale du 65C816 est couverte par
`tests/test_snes_recomp.py` (`snes_recompilation_total`) : les 256 opcodes
sont compilés sous 8 contextes (K, DBR, page directe, M/X/E) et exécutés une
instruction à la fois en natif et en interpréteur ; états, drapeaux, cycles,
mémoire et MDR de bus ouvert concordent sur 2 048 cas. Le test a verrouillé
l'ajout des formes longues `SBC` $EF/$FF, la lecture de l'octet réservé de
`WDM` et le MDR de `JSR abs` après ses écritures de pile.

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
octets). La BW-RAM est observée sur les deux bus et lors des transferts
internes.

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

### Pourquoi le 65C816 reste hors du traducteur 6502 commun

Le 65C816 du SNES n'est pas une troisième plateforme de
`recompiler/src/cpu/m6502/translator.{h,cpp}` : la largeur de
l'accumulateur et des index (drapeaux M/X) change la longueur des opérandes
immédiats et les cycles par contexte, l'adressage est 24 bits (K:PC, DBR,
page directe) avec un contexte qui porte aussi M/X/E, et ses instructions
propres (PEA/PEI/PER, les blocs MVN/MVP, WAI/STP, XBA/XCE, les transferts
16 bits, le MDR et les temps d'accès mémoire/MMIO) n'ont pas d'équivalent
6502/HuC6280. Ne partager que la charpente des régions obligerait chaque
opcode à interroger le contexte et les largeurs dans des rappels de
plateforme, sans rien mettre en commun de la table, du décodage ni des
cycles : l'émetteur SNES (`recompiler/src/system/snes/emitter.cpp`) reste
donc autonome, documenté ici, tandis que la famille 6502 (NES 2A03 et PC
Engine HuC6280) partage le traducteur commun.

### Coût à l'exécution

Dans les régions, la WRAM (banques `$7E`/`$7F` et le miroir bas) est lue et
écrite en ligne (`snes_gen.h`), aux mêmes coûts, bus ouvert et traces ; tout le
reste passe par le bus. Le DSP déroule une fonction par horloge (32) et saute
l'interpolation et le mixage des voix d'enveloppe ou de sortie nulle, à état
identique. Sur les programmes d'essai de l'audit (600 trames, instructions
x86) : calcul 4528 → 3255 M, soit environ 89 → 50 par instruction 65C816 ;
attente 3827 → 2855 M ; empreintes inchangées. Ces totaux d'hôte complet sur
600 trames ne sont pas le banc synthétique CPU-only actuel : celui-ci donne
80,16 instructions hôte par instruction invitée pour le code traduit et
1006,04 pour l'interpréteur du même projet (2 000 000 cycles, boucle de
10 instructions avec RAM et JSR/RTS, hash identique ; voir
`memscan/docs/CONVENTIONS-PLATEFORMES.fr.md`).

## Ce qui a été vérifié

- Les tests C (`ctest -R snes_runtime`) : le bus et ses miroirs, la SRAM,
  les interruptions (les deux voies, l'émulation et le natif), les appels
  longs, WAI/STP, le DMA et le HDMA (table qui peint la CGRAM), les timers
  d'IRQ (H chaque ligne, V une ligne, le niveau sans lecture de $4211), le
  DMA vidéo, les ports OAM/CGRAM, les limites d'objets, les modes 2/3/5/7,
  l'amorce APU complète (un programme uploadé par le protocole IPL réel arme
  une voix, l'échantillon attendu arrive dans le ring ; la signature $AA/$BB
  de la remise à zéro vérifiée), l'écho du DSP (les écritures dans le
  tampon, stoppées par ECEN) et le bruit (le LFSR sème et alterne les
  signes), la multiplication et la division ($4202-
  $4217, division par zéro comprise), les fenêtres (les deux fenêtres, leurs
  inversions, la logique par couche, TMW/TSW), la math de couleur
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
  Start pour lancer). Sans input, à 900 images : `run_hash=d53fed3b
  image_hash=aed1066f audio_hash=82f41d3f` (cycles 52300858). Le jeu sert son
  programme APU par le protocole IPL et se sert de l'unité de
  multiplication/division.
- **Bucket** (homebrew, 256 Kio LoROM) démarre : après 120 images l'écran
  montre son fond pointillé animé et le seau — les sprites du bas — suit la
  croix ; `run_hash=331736b3 image_hash=fb247078 audio_hash=80e25805`. Bucket
  ne boote pas le S-SMP (A-RAM vide, pas de poignée de main) : son silence est
  le silence du jeu, pas un manque du cœur. Après la simulation cadencée de
  l’IPL, le condensat d’état à 120 trames est `3dc9f92e`. Une mesure avant
  et après ce changement donne les mêmes condensats d’image (`fb247078`)
  et d’audio (`88eeaef5`).
- Les cartouches de diagnostic locales (`output/snes/`, hors dépôt), à 120
  images : CPUADC `run_hash=61edca5d image_hash=193109ab`, CPUMOV
  `run_hash=c1a11f96 image_hash=1fdcbf5f`, CPUMSC `run_hash=fda384b0
  image_hash=b8365ff3`.
- **Yoshi's Island (Europe)** (SuperFX, hors dépôt) affiche « Nintendo
  Presents », la sélection de langue et l'écran titre avec son île en 3D ;
  avec des appuis sur Start il enchaîne sur l'introduction racontée (suivie
  jusqu'à 6 000 images). À 300 images : `run_hash=3793bb48 image_hash=b622aac1
  audio_hash=fe83d0ef`. Avec des appuis scriptés sur Start, A et B, le jeu
  passe le prologue et ouvre son premier niveau : Yoshi y marche, les panneaux
  d'aide s'affichent, bébé Mario se fait éjecter et le compte à rebours
  tourne (comparé à l'œil à snes9x jusqu'à 9 500 images ; ensuite les deux
  parties divergent, la même suite d'appuis ne produisant plus le même jeu).
  Le niveau n'a pas été terminé. Trois
  défauts bloquaient le jeu : HTIME/VTIME composés comme une paire à verrou
  (les IRQ de découpage d'écran manquaient), le DMA facturé 8 cycles CPU par
  octet au lieu de 8 cycles maîtres (la routine de VBlank débordait), et
  l'amorce APU qui prenait l'octet de commande d'une fin de bloc pour le
  premier octet du bloc suivant (programme son décalé, S-SMP planté). La
  multiplication $4202/$4203, signée par erreur, découpait le bas du logo.
- **Illusion of Gaia (USA)** (HiROM, 2 Mio, hors dépôt) affiche « Nintendo
  PRESENTS », le logo Enix, la Terre, l'écran titre « PUSH START BUTTON »
  (`run_hash=d2f69205 image_hash=ffee92d9 audio_hash=34fbfc8f` à 1 800 images)
  puis, sans entrée, sa démonstration (les bateaux en mode 7, les statues et
  leur texte, suivie jusqu'à 7 200 images). Avec des appuis scriptés sur Start
  puis A, il ouvre une partie et arrive dans la salle de classe, avec son
  bandeau d'état (comparée à l'œil à snes9x jusqu'à 12 000 images ; la suite du
  jeu n'est pas vérifiée). Deux blocages précédents : `TAX`/`TAY` suivaient la largeur de A
  au lieu de celle des index (`STP` à `$83:E087`), et le S-SMP démarrait une
  instruction avant d'en avoir les cycles (écran noir à `$82:8BAC`).

Pour chacune de ces ROMs, le projet `--meta-precise` imprime le résultat de son
`--interp`.

**Images comparées à snes9x** (cœur libretro), à la précision des cinq bits
par canal : sans entrée, Illusion of Gaia (image 1 800) et Bucket (image 120,
égale à l'image 116 de snes9x) coïncident au pixel près avec une image de
snes9x ; Dr. Mario (900) en diffère de 30 pixels au plus près. La démonstration d'Illusion of Gaia et
l'introduction de Yoshi's Island ont été comparées à l'œil : mêmes scènes, des
écarts de phase d'animation, et un fond plus blanc sur l'introduction de
Yoshi's Island. Ce sont des comparaisons à un émulateur, pas à une console.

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

Le multitap et
la souris, le timing et la contention du DMA du SA-1,
les autres puces de cartouche, et — si un jour les budgets de RAM le
permettent — le streaming des ROMs pour les consoles.
