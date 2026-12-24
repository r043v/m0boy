# Livrer un jeu Saturn natif

Un projet écrit par `m0recomp --system saturn --target pc` sait se livrer sous trois formes :

```sh
cmake -G Ninja -S projet -B projet/build -DSATURN_DELIVERY=single
ninja -C projet/build delivery        # résultat dans projet/build/delivery/
```

| `SATURN_DELIVERY` | Contenu du dossier |
|---|---|
| `single` (défaut) | un seul exécutable, qui contient le disque compressé |
| `pack` | l'exécutable et `NOM.satpack`, le disque compressé |
| `disc` | l'exécutable et le disque d'origine (`NOM.cue` et ses fichiers, ou `NOM.chd`) |

`-DSATURN_DELIVERY_AUDIO=pcm` garde les pistes audio sans perte. Le disque est celui donné à `m0recomp`
(`SATURN_DISC` pour en changer) ; son chemin est écrit dans `saturn_disc.cmake`, qui ne part pas dans l'archive source.

Lancé sans argument, l'exécutable cherche son disque dans lui-même, puis `NOM.satpack`, `NOM.cue` et `NOM.chd` à côté de
lui. La sauvegarde (`.nvram`) et les découvertes (`.found.code`) prennent aussi son nom.

**Une livraison contient le jeu** : ni elle ni un `.satpack` ne vont dans un dépôt.

## L'outil `saturn_pack`

```sh
saturn_pack DISQUE SORTIE.satpack [--audio opus|pcm] [--bitrate 128] [--level 1-22]
saturn_pack DISQUE JEU --exe LECTEUR          # exécutable unique ; remplace un disque déjà présent
saturn_pack JEU.satpack JEU --exe LECTEUR     # le même, avec un disque déjà compressé
saturn_pack JEU JEU.satpack                   # ressort le disque d'un exécutable unique
saturn_pack --unpack PACK DOSSIER             # disc.cue et une BIN par piste
```

`DISQUE` : CUE, CHD ou autre image lue par le moteur. Un CUE peut aussi décrire un disque amateur : piste 1 en
`MODE1/2048` (une ISO) et pistes audio en `WAVE` (PCM 16 bits stéréo à 44,1 kHz ; tout autre format est refusé). Le fichier écrit est relu et comparé avant la fin de la commande.
L'outil demande la bibliothèque zstd du système ; il se construit par CMake, pas par `m0boy.build`.

## Ce qui est gardé

- **Pistes de données** : sans perte. Chaque secteur est réduit à ce que son mode ne permet pas de recalculer
  (synchronisation, en-tête et correction d'erreur retirés s'ils se recalculent à l'identique), puis compressé par blocs
  de 64 secteurs. Un bloc n'est décompressé qu'à la première lecture.
- **Pistes audio en Opus** (128 kbit/s par défaut) : avec perte. Les échantillons à 44,1 kHz sont donnés à Opus comme
  s'ils étaient à 48 kHz : pas de rééchantillonnage, chaque échantillon garde sa place, mais la bande passante
  s'arrête vers 18,4 kHz.
- **Pistes audio en `pcm`** : sans perte ; `--unpack` redonne alors le disque à l'octet près.

NiGHTS (observations de l'outil) : ≈ 540 Mo à l'origine, 169 Mo avec Opus, 396 Mo sans perte au niveau 9.

## Options du lecteur

Variables d'environnement, combinables ; sans elles, le jeu est celui d'origine.

| Variable | Effet |
|---|---|
| `SATURN_QUALITY=max` | tout ce qui améliore l'image, réglé d'après la charge du GPU (`VIDEO.fr.md`) |
| `SATURN_SCALE=2` à `8`, `window` ou `auto` | image redessinée à cette taille |
| `SATURN_FILTER=1` | textures du VDP1 mélangées entre texels voisins |
| `SATURN_UPSCALE=1` | agrandissement final le long des contours |
| `SATURN_WIDE=16:9` ou `window` | image plus large, si la recompilation a reçu les retouches du jeu (`games/*.edits`) |
| `SATURN_SMOOTH=1` | 60 images par seconde à l'écran, une trame de latence |
| `SATURN_CD_SPEED=2` à `64` | lecteur CD plus rapide : secteurs de données, déplacements et fins de lecture |

`SATURN_CD_SPEED` laisse la musique à sa vitesse. Il ne joue que tant que moins de 50 des 200 secteurs du tampon attendent :
au-delà, le jeu lit une vidéo et le débit d'origine revient. Sans cette limite, NiGHTS restait bloqué au début de sa vidéo
d'introduction à partir de 8 fois. Observation, écran titre jusqu'au premier niveau : 483 trames à l'origine, 437 à ×4,
427 à ×16 ; le reste de l'attente ne vient pas du lecteur. Un film enregistré ne tient qu'avec la vitesse d'origine.

## Sans relevé d'une session

`saturn_emit_port` et `m0recomp` lisent le système de fichiers du disque et suivent le code depuis le programme de
démarrage. L'adresse d'un fichier que personne n'a vu tourner se déduit de ses propres pointeurs : une seule adresse les
fait presque tous tomber sur un début de fonction. Test : `saturn_static` (programme synthétique).

Le suivi reconnaît aussi :

- le code qu'un programme réécrit lui-même par une constante (un `BT` changé en `BF`, par exemple) : les deux formes sont
  traduites ;
- une fonction qui se termine dans une autre, et celle qui commence juste après la fin de la précédente sans que rien la nomme ;
- les tables de pointeurs qui se décodent par hasard en instructions : elles restent des données.

NiGHTS, observation de l'outil : 99,7 % du code exécuté pendant le film complet est trouvé ainsi (123 193 instructions sur
123 617). Le binaire obtenu joue les 69 110 trames ; il lui reste 30 millions d'instructions interprétées, contre 125 834
avec les relevés. Son état s'écarte de la référence dès les premières trames (l'allure n'est pas la même) : c'est une mesure de
couverture, pas une preuve d'identité. Les `.found.code` restent donc utiles, mais ne sont plus nécessaires pour un premier
binaire. Ce qui manque : de petites fonctions placées après un bloc de données, que rien ne nomme.

`SATURN_FILE_USES=FICHIER[:TRAMES]`, avec `--pads`, note dans quelles mémoires (travail, son, VDP1, VDP2, couleurs) les
fichiers du disque se retrouvent pendant le film ; deepeel s'en sert pour typer les formats propres au jeu (`--disc-uses`).

Pour un essai, donner un relevé à part (`SATURN_PORT_MISS=FICHIER`) : le relevé par défaut est cumulé d'une session à l'autre.

## Vérifier que c'est une traduction

`tools/saturn_port_audit.py DOSSIER_GÉNÉRÉ [EXÉCUTABLE]` lit le C des régions puis leur code machine, et échoue si une région
appelle autre chose que des accès mémoire, du calcul ou une autre région, ou si l'interpréteur est atteint depuis son code
machine. Test : `saturn_port_audit`. NiGHTS : 7 066 régions, 222 591 instructions SH‑2 (celles de plusieurs programmes
chargés tour à tour comprises), 2 097 654 instructions x86, soit 9,4 pour une, chemins rares compris ; aucun interpréteur.

## Avec le vrai BIOS

Sans BIOS, ses services sont écrits en C (HLE) : c'est le mode normal, et rien de Sega n'est livré. Un joueur qui a le sien
peut le passer au lecteur (`--bios FICHIER`). Son code peut aussi être compilé, celui qui s'exécute dans la ROM compris :

- `saturn_emit_port DOSSIER --disc JEU.cue --bios BIOS.bin PROFIL...`, ou `SATURN_BIOS=BIOS.bin` pour `m0recomp` ;
- le suivi statique part du reset et trouve environ 5 200 instructions ; les autres viennent des `.found.code` d'une session
  jouée avec `--bios`. Il faut garder tous ces fichiers : le lecteur en retire ce que le binaire contient déjà ;
- essayé avec `m0recomp` sur Jackycar, 3 000 trames, BIOS US : un second tour avec les relevés du premier fait passer les
  instructions interprétées de 163 millions à 24 391, et le total hôte de 125,6 à 41,0 G ; image identique ;
- les régions compilées comparent leurs octets à l'image fournie. Avec un autre BIOS, ou sans, elles ne servent pas ;
- compiler deux BIOS dans un binaire marche, mais leurs relevés se gênent un peu : préférer un BIOS par binaire.

NiGHTS, 3 000 premières trames, instructions hôte, même image finale : 47,6 → 33,6 G avec le BIOS US 1.00a,
111,4 → 34,1 G avec le BIOS japonais 1.00. Le C généré contient alors du code de Sega : **ne pas le distribuer**.

### Le HLE comparé au vrai BIOS

3 600 trames avec le même relevé de manette, en HLE puis avec le BIOS US 1.00a, sur 12 disques : Clockwork Knight, Sega Rally,
Iron Chaos, 240p Suite, les deux versions de `bestentry`, Jackycar, `pico8`, la démo Sonic Boss, `telocation`, Utenyaa et
Sweeper Squad. Aucun ne lit une adresse du BIOS que le HLE ne connaît pas. S'y ajoutent NiGHTS (film complet), R-Type Leo et
l'introduction de Saturn Bomberman. Le HLE a de l'avance, faute d'écran de démarrage : les images ne se comparent pas trame à
trame. Écart non expliqué : Jackycar fait tourner le second SH-2 en HLE et pas avec le BIOS, sans effet visible.

Sweeper Squad se figeait. La cause était la machine, pas le HLE : l'interruption de fin d'un DMA du SCU arrivait une
instruction trop tôt, avant que le jeu n'arme son drapeau « transfert en cours ». Les deux `bestentry`, qui prenaient peu
d'interruptions même avec le vrai BIOS, avancent depuis dans les deux modes. Test : `saturn_dma_end`.

## Limites

- Sous Linux, l'exécutable a encore besoin de SDL2, de Vulkan et de libopus, liées dynamiquement.
  Sous Windows, il ne demande que les DLL du système.
- `strip` retire le disque d'un exécutable unique : l'appliquer avant `--exe`.
- Sans libopus à la construction, un pack Opus s'ouvre mais ses pistes audio restent muettes : choisir `pcm`.

## Windows

Le lecteur se compile avec mingw-w64 (gcc, même version majeure que le gcc natif pour que le
profil PGO de Linux soit relu). SDL2, Opus et winpthread sont liés statiquement.

- `Opus_DIR` : un Opus installé pour mingw (`find_package(Opus CONFIG)` en compilation croisée).
- `Vulkan_LIBRARY` : une bibliothèque d'import **à chargement différé** de `vulkan-1.dll`
  (`dlltool -d vulkan-1.def -y libvulkan-1.a`, le `.def` listant les `vk*` utilisés). Sans
  `vulkan-1.dll` sur la machine, `saturn_vulkan_create_window` renvoie NULL et le rendu
  logiciel prend le relais.
- `-DCMAKE_EXE_LINKER_FLAGS=-mwindows` : pas de console.
- `SATURN_TICK_PADS` (réglage du film, qui utilise `fork`) n'existe pas sous Windows.

Vérifié sous Wine seulement : film NiGHTS entier identique au binaire Linux trame par trame,
satpack et `.cue` lus, fenêtre ouverte avec un Vulkan logiciel. Film NiGHTS complet (69 110 trames)
identique à celui du binaire Linux. Restent à vérifier : un vrai
Windows, le repli sans Vulkan, l'ouverture d'un `.chd`.

## Pour le code

Le format est décrit dans `runtime/saturn_pack.h`. Tout code qui lit `SaturnImage.disc` ou `SaturnToc.mode2_bin` annonce
d'abord sa lecture par `saturn_disc_need`, sinon il lit des zéros dans un pack. Test : `tests/saturn_pack_test.c`.

## Autres jeux que NiGHTS

La chaîne (`m0recomp --system saturn --target pc`, puis CMake) ne demande aucun profil. Mesure du 24 décembre 2026 :
1 500 trames sans pad, sans affichage GPU, lecteur générique contre binaire natif (environ 21 s de compilation en `-j3`,
LTO comprise).

| Disque | Générique | Natif | Image finale |
|---|---|---|---|
| 240p Suite | 13,5 s | 1,4 s | identique |
| Sonic Boss (démo technique) | 26,0 s | 2,6 s | même scène, animation décalée |
| Sweeper | 22,0 s | 3,6 s | identique |
| Telocation | 24,3 s | 3,3 s | identique |
| Utenyaa | 19,6 s | 2,9 s | identique |
| Clockwork Knight (démo) | 8,7 s | 1,6 s | même scène, animation décalée |

**Réveil de l'esclave.** Les jeux SGL restaient noirs : SGL rembobine la file de l'esclave, le signale (MINIT), puis la
remplit et le signale de nouveau, parfois 130 cycles plus tard. Le maître prenait d'abord toute son avance
(`PORT_DUAL`, 256 cycles) et l'esclave ne voyait que le second état, qu'il croyait vide. Un esclave en attente tourne
maintenant `PORT_WAKE` cycles dès le signal (`saturn_port_core.h`). Le film NiGHTS reste synchrone sur 69 110 trames ;
3 trames isolées ont une empreinte différente des deux dernières pages de RAM, identique dès la trame suivante.
