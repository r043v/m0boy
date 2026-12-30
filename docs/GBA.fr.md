# Game Boy Advance

Le système `gba` est écrit pour ce dépôt, sans code d'émulateur tiers. Son
processeur est le cœur ARMv4T commun (`targets/common/runtime/armv4t_*.h`),
en profil ARM7TDMI ; la GP32 utilise le même en profil ARM920T. La sémantique
des instructions n'existe donc qu'une fois, pour l'exécution comme pour le
code recompilé.

## Utilisation

```sh
m0boy jeu.gba pc                  # deepeel explore la ROM, puis le projet est construit
m0boy jeu.gba pc --no-deepeel     # carte jeu.code à côté de la ROM si elle existe
./m0_gba jeu.gba --play           # fenêtre, son, états F5/F7
```

Aucun BIOS n'est nécessaire : ses services sont réécrits dans `gba_bios.c`.
`--bios FICHIER` utilise celui de la console. La sauvegarde est le fichier
`.sav` placé à côté de la ROM. Un rejeu (`--input` avec `--play`) part d'une
sauvegarde vierge et écrit dans `.replay.sav`, sauf `--save` explicite.

Quand la carte a été relevée avec `--bios`, le BIOS est recompilé lui aussi. Ses
instructions restent comparées à celles du fichier donné au lancement ; le même
programme fonctionne donc sans BIOS ou avec un autre. Le projet généré contient
alors du code dérivé de ce BIOS : comme pour la ROM, il ne se diffuse pas.

Une image multiboot (256 Kio au plus) est reconnue et copiée en EWRAM, comme par
le câble ; le BIOS en C est alors toujours utilisé.

Sans carte de code, le projet fonctionne entièrement par le cœur ARMv4T.
La carte vient de deepeel (0.614.2 ou plus, qui note aussi le code exécuté en RAM : `deepeel gba explore jeu.gba --code
jeu.code`, images multiboot comprises), d'une exécution, ou des deux :

```sh
./m0_gba jeu.gba --frames 6000 --input touches --code jeu.code
m0recomp jeu.gba --system gba --target pc -o projet --coverage jeu.code
```

`--input` lit un masque de touches par trame. Avec `--play`, la fenêtre
joue ces touches puis rend la main au clavier. Plusieurs `--coverage` se
fusionnent. Le code présent dans la carte est traduit en C ; le reste passe
par le cœur. Le code exécuté en RAM est comparé à celui de la carte à chaque
passage. La carte conserve chaque mot distinct par adresse et mode. Le
programme sélectionne la version compilée présente en mémoire. Pour un
mot inédit, utiliser `--code manques.code` en natif puis ajouter ce fichier
avec un autre `--coverage` à la construction suivante. Le réveil après
Halt reprend dans le code recompilé quand la carte le permet.

## Ce qui est vérifié

- `tests/test_gba_native.py` construit une cartouche ARM/Thumb synthétique
  (ROM, RAM, interruptions, `Halt`, code réécrit) et exige le même nombre de
  pas, le même état, les mêmes images et le même son en interprété et en natif,
  y compris avec une carte trouée.
- `targets/gba` contient les tests des composants, du bus, de l'affichage et
  des séquences.
- Une cartouche commerciale a été rejouée sur 6 000 trames d'introduction et de
  menus, avec les mêmes résultats en interprété et en natif, puis jouée à la
  main sur 20 655 trames, sauvegarde comprise.
- La suite 240p (multiboot) : écrans parcourus sans défaut visible.
- Chaîne complète `m0boy jeu.gba pc`, touches rejouées, mêmes pas, état, images
  et son en interprété et en natif : Super Mario Advance 2 sur 12 000 trames
  (57 instructions interprétées sur 979 millions, 775 trames/s contre 220 sur le
  PC de développement) ; suite 240p sur 9 000 trames (aucune interprétée).
  L'exploration de Super Mario Advance 2 par deepeel dure plus de 20 minutes.
- A Link to the Past, 19 005 trames du film 2139M, carte d'une campagne deepeel
  de 25 minutes : mêmes pas, état, images et son. 0,0019 % des instructions sont
  interprétées, contre 17,49 % avant que la carte ne retienne le code en RAM (le
  mélangeur de son y est copié). 557 trames/s contre 368 en interprété, mesures
  faites l'une après l'autre sur le PC de développement.
- L'introduction du vrai BIOS s'affiche correctement.

## Rendu Vulkan

Le projet PC généré sait composer l'image avec le shader de calcul GBA
(`targets/gba/video/gba_ppu.comp`) : `--video vulkan` (ou `M0BOY_VIDEO=vulkan`)
le demande, SDL reste le défaut et sert de repli. Le détail, les vérifications
et le coût CPU par trame sont dans
[platform/gba/VULKAN.fr.md](platform/gba/VULKAN.fr.md).

- [x] Capture par ligne (registres, origines affines, blocs VRAM/OAM/palette modifiés).
- [x] Shader modes 0 à 5, tuiles, fonds, objets, fenêtres, effets et échange du vert.
- [x] Rendu logiciel oracle et images identiques au pixel près sur fixtures synthétiques.
- [x] `--video vulkan`, SDL par défaut et repli, projets générés avec et sans Vulkan.
- [x] Coût processeur par trame mesuré.
- [ ] Comparaison des blocs de 256 octets et de 1 Kio, file circulaire sans attente CPU,
      mesures sur cartouches réelles et décision du défaut, HD affine.

## Mesure sans pixels

Pour un profil ou une campagne qui ne consomme pas les images,
`--no-pixels 1` laisse le compteur de lignes, les IRQ, les DMA et les
horloges avancer normalement mais saute la composition des pixels. Les
origines affines avancent tout de même une fois par ligne visible, y compris
en blanc forcé. Le test `test_gba_lcd` vérifie ce cas et `test_gba_waits.py`
compare les dates, pas, état et son avec et sans l'option ; ce mode ne
valide évidemment aucune image.

## Temps

Les durées suivent des bancs de tests écrits par des tiers dont les attendus
ont été relevés sur console. Ces ROM ne sont pas dans le dépôt. Résultats du
cœur interprété, avec le BIOS de la console :

| Suite mGBA | Réussis |
| --- | --- |
| Memory, I/O read, Shifter, Carry, BIOS math | tous (2 530) |
| Timing | 2020/2020 |
| Timer count-up, Timer IRQ | 936/936, 90/90 |
| DMA | 1244/1244 |
| SIO read, SIO timing | 90/90, 8/8 |
| Multiply long | 52/72 |
| Misc. edge case | 5/12 |

- Multiply long : seul le drapeau C laissé par une multiplication longue
  diffère ; l'architecture le déclare sans signification.
- Misc : les écarts restants viennent de boucles d'attente dont la durée dépend
  de la compilation de la ROM de test. Dans celui qui a été suivi instruction par
  instruction (« Hblank »), les trois cycles en trop sont trois instructions que
  le compilateur a placées entre les deux mesures.
- Tests nba-emu : restent un `CpuSet` avec DMA (3 cycles), deux DMA à adresse
  de cartouche décroissante (2 cycles), une annulation d'interruption par IE et
  la date d'une DMA vidéo (2 cycles).
- La suite vidéo de mGBA, qui se juge à l'œil, n'a pas été passée.

Sans BIOS, les services réécrits en C (`gba_bios.c`) prennent la durée des
originaux, attentes des mémoires lues et écrites comprises. Ils ont été
comparés au BIOS exécuté par le même cœur : 266 appels choisis et 720
décompressions aléatoires sans écart de durée ; quelques durées sont fixées
dans `test_gba_parts`. Écarts connus : `r3` après `BgAffineSet`, `r1` après
`MidiKey2Freq` (parfois +1), `r0` après `RegisterRamReset`, et les numéros de
service non définis.

Pendant le tracé d'une ligne, l'affichage occupe certains cycles de la mémoire
vidéo des fonds ; un accès du processeur attend le premier cycle libre. Sur 32
cycles, un fond texte en prend cinq, un fond affine la moitié, un mode bitmap un
sur quatre. Les sprites, la palette, l'effacement forcé et les retours de
balayage ne font pas attendre. Ces cycles ont été mesurés sur un mGBA récent avec
des ROM de test, pas sur une console ; comme chez lui, un DMA n'attend pas.

Une écriture dans l'EEPROM l'occupe environ 6,5 ms. Les anciens émulateurs la
terminaient aussitôt : `--eeprom-cycles 0` reproduit ce comportement pour rejouer
leurs films.

BizHawk compte autrement deux durées, dont ses films dépendent :

- la prélecture de la cartouche. La console n'avance que d'un demi-mot par
  attente et un saut perd ce qui était lu ; mGBA déduit d'avance cette lecture
  de l'attente de l'accès, sauf pendant un DMA ou un décalage par registre, et
  reprend sa lecture en séquence après un DMA. `--mgba-prefetch 1` reproduit ce
  compte, absent par défaut. Cette version (2.9.1) ne fait pas non plus attendre
  la mémoire vidéo, sauf en mode 2 avec ses deux fonds : l'option la suit ;
- l'écriture EEPROM, à rejouer avec `--eeprom-cycles 115000`.

Un film contient une entrée par trame vidéo, trames de lag comprises. Le portage n'en a presque plus : rejoué trame à
trame, il se décale au premier chargement. Il se rejoue avec le relevé des lectures de touches d'un passage fidèle,
sans modifier le film : `--polls-out F` en fidèle (un octet par trame), puis `--polls F` en portage, qui ne passe à
l'entrée suivante qu'après une lecture de KEYINPUT. Vaut avec et sans fenêtre (`--play`), pour la GBA seule.

`--evlog F` (`--evlog-polls A:B` pour une fenêtre) écrit chaque écriture en palette, VRAM et OAM, datée par le nombre
de lectures de touches : `deepeel desync evdiff fidele.ev port.ev --counts --persist 8` donne la première écriture qui
manque durablement.

Ces règles ont été mesurées par un programme de test chronométrant les mêmes
instructions sur les deux émulateurs. Deux écarts restent : `swp`, et un `ldm` lu
dans la cartouche avec huit cycles d'attente.

Un DMA tient le processeur jusqu'à sa fin, parfois plus d'une trame : Minish Cap
efface sa mémoire en 458 672 cycles. Chaque fin de trame traversée est rendue à
l'appelant (`frames_due`), avec l'état de la mémoire à la fin du DMA.

Deux rendus de mosaïque diffèrent volontairement de mGBA 2.9.1 : il ne double pas
les points d'un fond affine pour une largeur de deux, et prolonge un sprite
au-delà de son bord droit jusqu'à la fin du bloc.

Ces films commencent par l'animation du BIOS : il faut le BIOS de la console.
Les 12 000 premières images du film 6214M (Minish Cap) sont alors identiques à
celles de BizHawk 2.9.1.

Les 19 005 images du film 2139M (A Link to the Past) sont identiques à celles
de mGBA recevant les mêmes touches, avec le BIOS de la console comme sans lui.
Ce film, enregistré sous VBA, ne se rejoue lui-même jusqu'au bout sur aucun des
deux : la comparaison porte sur les émulateurs, pas sur la partie jouée.

Limite connue : les films de Super Mario Advance 2 (5559S, 5535S) se
désynchronisent avant la fin.

La fenêtre a été essayée avec les pilotes SDL factices, sans écran ni son
réels. Aucun résultat n'a été comparé directement à une console.
