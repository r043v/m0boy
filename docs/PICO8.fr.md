# PICO-8 sur la Gamebuino META, la Pokitto et le PC

Pour les captures DSY4 natives v2 de deepeel, régénérer le projet avec p8c. La sonde hôte définit `P8_CAPTURE_IDENTITIES` pour retrouver les noms des globales et captures ainsi que le rang lexical des fonctions. Le jeu ordinaire exclut ces tables à la compilation.

Statut au 2026-10-23. Les étiquettes disent d'où vient chaque affirmation :
**vérifié** (comparaison avec femto8 ou test automatique), **mesuré dans gm0**
(émulateur, pas la console), **estimé**.

## Ce que c'est

`m0recomp cart.p8.png --target meta` (ou `--target pokitto`) compile le Lua d'une
cartouche PICO-8 en C,
puis en firmware pour la console. Ce n'est pas un interpréteur Lua embarqué : le
bytecode de la cartouche devient une fonction C par fonction Lua, sur un petit
runtime (`targets/pico8/runtime/`).

`--target pc` produit aussi une fenêtre SDL2 de 160×128 : l'image PICO-8
occupe les 128 colonnes centrales. Le projet se construit avec CMake et Ninja ;
la fixture synthétique a été générée, compilée et lancée sans fenêtre dans
`tests/test_pc_target.py`. Les états PC exigent un `sd.img` contenant le fichier
`.ST8`, comme les autres projets PC à carte virtuelle.
La fenêtre porte le titre de la cartouche (sa première ligne de commentaire),
la vitesse par rapport au temps réel et les images par seconde. Les deux
chiffres sont affichables en haut à gauche de l'image avec `F3` (rendu SDL
seulement, pas Vulkan). L'image remplit la fenêtre sans se déformer ; `F10`
change de mode d'affichage.

- **Front-end sur le PC** : `p8_text.c` lit directement les cartouches texte `.p8`
  avec leurs sections et les inclusions relatives de fichiers Lua ou de cartouches
  texte entières (16 niveaux, 1 Mio cumulé, source produite inférieure à 128 Kio).
  Une erreur arrête la conversion. Pour comparer une cartouche de confiance à
  l’ancien lecteur, lancer `p8c --legacy-reader jeu.p8 --lua`.
  Les `.p8.png` passent par `p8_png.c` et `p8_code.c` (zlib ≥ 1.2.9,
  RGBA8 non entrelacé 160 × 205, 1 Mio maximum, code brut, `:c:` ou `pxa`).
  La compilation Lua utilise toujours le compilateur de [femto8](https://github.com/benbaker76/femto8) (Lua 5.2
  PICO-8, nombres 16.16). femto8 reste un dépôt à part : `FEMTO8_DIR` (par
  défaut `../femto8`). `m0recomp --p8n` écrit le projet avec `p8n`, le front-end
  propre au projet ; sans femto8, c'est la seule chaîne et elle est prise d'office.
  Le runtime reste pour partie écrit d'après femto8, dont l'avis est joint aux projets.
- **Générateur** (`recompiler/src/system/pico8/p8c.c`) : une fonction C par
  fonction Lua, les registres dans la pile de valeurs du runtime, les globales
  en variables C, les constantes dans la flash. Les fonctions Lua de l'API de
  femto8 (`add`, `del`, `all`, `foreach`, `count`, `deli`) sont compilées avec
  la cartouche quand elle s'en sert.
- **Runtime** : valeurs de 8 octets (nombre, booléen, chaîne, table, fonction),
  tables en tableau + nœuds chaînés (Lua 5.2), fermetures et valeurs montantes,
  tas de 18 Kio avec ramasse-miettes qui tasse les tampons (pas de
  fragmentation), dessin et son entiers (pas de virgule flottante).
- **Frontend** (`targets/pico8/platform/p8_main.cpp`, les trois consoles) :
  l'image 128×128 affichée 1:1 au milieu de l'écran (sur la META, fenêtre de
  colonnes du panneau réduite à 128, 256 octets par ligne ; sur la Pokitto,
  colonnes 46..173, lignes 24..151, chaque ligne poussée par
  `pokitto_p8lcd.c`), D-pad, A = O, B = X, MENU relance la cartouche (sur la
  Pokitto : une impulsion sur C, maintenue à mi-seconde elle ouvre le menu).
  Une erreur d'exécution arrête la cartouche et s'affiche à l'écran.
- **Save states** (0.10.34 sur la META et l'ESPboy, 0.10.35 sur la Pokitto) :
  lignes Etat / Sauver / Charger
  du menu, entre deux images. `p8_state_io` sérialise le tas et ses index,
  l'état du dessin et l'écran, les boutons, le générateur aléatoire, les
  canaux audio et toutes les globales que la cartouche peut changer
  (`p8_gen_state_globals`, émise par p8c). Le tas contient des pointeurs
  absolus : un état ne se recharge que dans le firmware qui l'a écrit,
  reconnu par une empreinte de son code (`p8_state_identity`, FNV-1a de
  0x4000 à `__etext` sur la META, de la zone irom0 sur l'ESPboy, de 0x0 à
  `_sidata` sur la Pokitto) qui entre
  dans le format. Fichier `<NOM>.ST8` sur la carte (créé par `compile.sh`,
  10 emplacements ; sur la Pokitto, cherché à la racine et dans les dossiers
  de premier niveau), dans la flash sur l'ESPboy (6 emplacements pour
  Celeste). **Vérifié** : sur le harnais (sans PIE, mêmes adresses à chaque
  lancement), un état sauvé à l'image 300 puis rechargé finit à l'image 600
  sur l'empreinte de femto8, ramasse-miettes forcé compris
  (`tests/test_pico8_e2e.py`). **Mesuré dans gm0** : Celeste sur META et
  ESPboy, sauver, jouer, charger, « Etat charge » et l'image de la
  sauvegarde ; la pile C mesurée en jeu est donnée plus bas.
- Le menu (META) dessine une ligne de 160 pixels à la fois dans les tampons
  de l'image (640 octets rendus à la pile) et rouvre les 160 colonnes du
  panneau le temps de s'afficher (il était brouillé depuis 0.10.28) ; sur
  l'ESPboy ses lignes sont réduites à 128 colonnes (il était coupé). Sur la
  Pokitto ses lignes sortent telles quelles (fenêtre Game Boy du panneau) et
  l'écran est effacé à la fermeture.
- **ESPboy** : tas de 22 Kio et pile de continuation de 6 Kio en `.bss` (le
  code PICO-8 demande environ 1 Kio de pile C). `compile.sh` traite les
  cartouches (META, Pokitto et ESPboy).

## Vérifié

- Écran identique à femto8, octet pour octet, toutes les 30 images : Celeste
  (1500 images, entrées aléatoires), Celeste Practice Mod (idem), une
  cartouche synthétique qui exerce tables, fermetures, chaînes et dessin
  (`tests/test_pico8_e2e.py`, empreinte de femto8 enregistrée dans le test ;
  le même test fait passer le ramasse-miettes à chaque allocation).
  Pour la comparaison, femto8 a tourné modifié (pas de veille, graine du
  hasard à 0, entrées scriptées, compteur d'images masqué de l'écran).
- Firmware META construit pour les deux Celeste (PlatformIO) et lancé dans gm0 :
  6000 images de jeu avec des entrées aléatoires sans erreur, son audible
  (hauteurs justes à l'analyse spectrale).

## Mesuré dans gm0 (pas sur la console)

- Celeste Practice Mod, firmware META, 6000 images d'affichage (100,46 s
  émulées) à 48 MHz : 2757 images de jeu avant optimisation, 2993 après, soit
  +8,6 % et environ 30,0 images par seconde hors démarrage (27,6 avant) pour
  30 demandées. gm0 ne modélise pas les 72 MHz du `META_OVERCLOCK` ; la
  console, à 72 MHz, a plus de marge (**estimé**, non mesuré).
- Celeste (cartouche d'origine), même mesure après optimisation : 2993 images,
  soit environ 30,0 par seconde hors démarrage.
- RAM 30,5 Kio sur 32 (tas 18 Kio, image 8 Kio, pile C 1 056 octets au plus
  mesurée en jeu sur 1 544 libres), flash 178 Kio sur 240 pour Celeste Practice Mod.
- Le transfert SPI de l'écran reste d'environ 11,7 ms par image (24 MHz) et
  n'est pas recouvert par le calcul de l'image suivante ; c'est la prochaine
  réserve de temps si le calcul devient plus court.
- Le code Lua généré est compilé en `-O2` par défaut ; `-DP8_GEN_SIZE` le
  repasse en `-Os` pour une cartouche qui ne tiendrait plus en flash. Le
  runtime lit les rangées de sprites par mot, copie d'un mot les sprites
  entièrement opaques, remplit l'écran par mots de 32 bits et avance dans les
  sprites mis à l'échelle sans division par pixel. Ces changements ne modifient
  pas l'image (même hash que femto8, y compris sous `P8_GC_STRESS`).

## Limites connues

- **Mémoire** : les objets de Celeste occupent jusqu'à environ 16 Kio vivants
  en jeu (mesuré sur un hôte 32 bits). Une cartouche qui garde plus de données
  vivantes que le tas s'arrête sur « out of memory ». `P8_HEAP_BYTES`
  (`src/p8_config.h`) règle le tas ; la pile C (1 056 octets utilisés au plus
  en jeu sur 1 544 libres pour Celeste Practice Mod) et le reste de la RAM limitent
  sa taille. `-DP8_GEN_SIZE` rend environ 22 Kio de flash et 128 octets de
  pile au prix d'un code Lua plus lent.
- **Métatables** Après régénération, `setmetatable(t, m)` installe ou remplace
  la métatable et renvoie `t`. Passer `nil` la retire. `getmetatable(t)` renvoie
  la métatable ou `nil`. Si le champ local vaut `nil`, la lecture suit les tables
  de repli indiquées par `__index` (100 consultations au maximum). La valeur
  `false` reste prioritaire. Une fonction `__index`
  reçoit la table et la clé, et son premier résultat est retenu. `yield`,
  `flip` et `error` y sont possibles. Une écriture sur une clé
  absente suit `__newindex` : une fonction reçoit la table, la clé et la
  valeur, une table reçoit l’écriture à la place (100 consultations au
  maximum, puis `loop in settable`). Une clé présente est écrite directement.
  Les opérateurs `__add`, `__sub`, `__mul`, `__div`, `__mod`, `__pow`, `__unm`,
  `__eq`, `__lt`, `__le`, `__len`, `__concat` et `__call` sont pris en charge,
  sans suspension, avec `rawget`, `rawset`, `rawlen` et `rawequal`. La
  protection par `__metatable` reste à traiter.
- `cartdata`, `dget`, `dset` : 64 nombres. `cartdata` renvoie `true` si des
  données existaient (manuel PICO-8). Seul l'hôte de test les écrit sur disque
  (`--cartdata DIR`) ; les consoles les gardent en RAM.
- `mset`, `sset`, `fset` : les données de la cartouche passent alors en RAM
  (environ 17 Kio), ce qui ne tient pas sur les plus petites consoles.
- `fillp` : motif et transparence sur les formes ; ni les sprites ni la
  palette secondaire.
- `peek`, `poke`, `memcpy`, `memset`, `reload`, `@ % $` : données de
  cartouche, RAM, cartdata, état de dessin et écran. Les registres matériels
  sans équivalent sont de simples octets.
- `_ENV` comme valeur, locale ou paramètre, et noms de globales calculés : la
  cartouche passe alors à des globales en table, plus lentes et plus
  gourmandes en RAM.
- `reset` et `run` (sans paramètre) : `run` relance la cartouche.
- **Non pris en charge** (la cartouche est compilée, l'appel arrête le jeu) :
  `cstore`, `load`. Le compilateur signale les globales lues sans être définies.
- `rrect`, `rrectfill`, `tline` (précision et registres `0x5f38`–`0x5f3b`
  compris) : **vérifiés** contre femto8 sur 600 trames (`tests/pico8_api.py`
  de deepeel). `rrectfill(x,y,w,h,r)` couvre `w` × `h` pixels comme `rrect` ;
  femto8 en remplit un de plus dans chaque sens. `tline` lit la carte et la
  feuille aux adresses habituelles : le déplacement de la carte (`0x5f56`), le
  sprite 0 opaque et les masques d'écriture ne sont pas pris en charge.
- Texte : `print` dessine les caractères de base (4 ou 8 pixels de large) et
  `\n` ; pas de codes de contrôle P8SCII ni de polices personnalisées.
- Son : quatre canaux, les huit formes d'onde sauf la huitième (silence), les
  effets d'`sfx` ; boucles d'`sfx`, fondu et masque de `music` ignorés comme
  dans femto8. Le mixage est à 22050 Hz (femto8 : 44100) et n'est pas identique
  à l'échantillon près ; aucune comparaison à l'oreille n'a été faite.
- Pokitto (`--target pokitto`) : firmware construit (gcc et clang, sous le
  loader à 0x39000, checksums et vecteurs du LPC vérifiés par le test,
  `tests/test_pico8_e2e.py`), tas de 18 Kio et anneau audio dans la banque
  RAM1 (POKITTO_RAM_BANKS 1 ; 29,7 Kio de RAM principale sur 32 au rapport
  du build, 175 032 octets de firmware sous le loader — **estimé**).
  **Mesuré dans gm0** : l'image 1:1 centrée, les
  boutons, le menu d'options (C maintenu), sauver puis charger un état
  (le `.ST8` à côté du jeu, dans un dossier de premier niveau de la carte —
  la recherche FAT de la Pokitto ne descend pas plus loin, comme pour les
  autres cœurs). Pas encore essayé sur la console : ni l'écran, ni le son.
- ESPboy (`--target espboy`) : construit avec PlatformIO (RAM 75,9 Kio sur 80,
  firmware 383 Ko) et lancé dans gm0 (Celeste affiche et joue, couleurs
  justes) ; la
  cartouche, la police et les tables sont en flash, lues par mots alignés
  (`p8_rom.h`). Tas de 28 Kio. Pas encore essayé sur la console, ni mesuré en
  vitesse ni en son.

Sur META, Celeste manque de mémoire au niveau 4 (tas de 17 408 octets, environ 21,5 Ko nécessaires).
Des entrées se rejouent par USB, une par lecture de manette : firmware construit avec `-DMETA_USB_PLAY=1`, puis
`tools/meta-usb.py play --elf firmware.elf script.txt` (lignes « image boutons »).

## Utilisation

```bash
build/bin/m0recomp roms/pico8/Celeste/celeste.p8.png --target meta -o out/celeste
(cd out/celeste && pio run)           # .pio/build/meta/firmware.bin sur la carte SD
build/bin/m0recomp cart.p8.png --target pokitto -o out/celeste-pokitto
(cd out/celeste-pokitto && cmake -G Ninja -S . -B build -DCMAKE_TOOLCHAIN_FILE=arm-toolchain.cmake && ninja -C build)
                                      # build/firmware.bin sur la carte SD
build/bin/m0recomp cart.p8.png --target desktop -o out/celeste-host   # harnais PC
cmake -G Ninja -S out/celeste-host/host -B out/celeste-host/host/build && ninja -C out/celeste-host/host/build
out/celeste-host/host/build/celeste_host --frames 600 --input "30:16:100,200:2:60" --shot image.ppm
build/bin/p8c cart.p8.png --info      # fonctions, globales, API manquante
build/bin/p8c cart.p8.png --lua       # le Lua tel que compilé
```

La fenêtre PC garde `cartdata` dans un fichier `NOM.p8d` du dossier courant, à côté des états ; les consoles
gardent ces valeurs en RAM (perdues à l'extinction).

`--meta-precise` génère le mode précis : chaque opcode passe par les routines génériques du runtime, sans
spécialisation (équivalent de `P8C_GENERIC=1`). C'est le témoin auquel comparer le code spécialisé, produit par
défaut ; `src/p8_config.h` indique le mode (`P8_PRECISE`).

`--input` : « image:masque:durée » (bits 0 gauche, 1 droite, 2 haut, 3 bas,
4 O, 5 X). `--input-file fichier` lit les mêmes segments dans un fichier —
celui qu'écrit la fenêtre PC avec `M0_RECORD_INPUT=fichier` (un segment se
ferme à chaque changement de boutons ; un redémarrage ou un état sauvegardé
du menu y met fin) et que rejoue aussi la fenêtre avec `M0_INPUT=fichier`.
Variables du harnais : `P8_STATS=1` (mémoire par type), `P8_BINS=préfixe`
(écran brut toutes les 30 images), `P8_GC_EVERY=1`.
Options de construction utiles au débogage du firmware : `-DP8_ERROR_STATS`
(la page d'erreur détaille le tas), `-DP8_STACK_CHECK` (barre de la pile C en
haut de l'image), `-DP8_STOP_AFTER_US=n` (s'arrête à n µs et affiche le nombre
d'images, pour comparer des versions dans gm0). `-DP8_GEN_SIZE` compile le
code Lua généré en `-Os` au lieu de `-O2` : environ 22 Kio de flash et 128
octets de pile en moins, au prix d'environ 10 % sur `p8_frame` pour Celeste
Practice Mod.

## gm0

gm0 ne modélisait pas `DMAC->INTSTATUS` (offset 0x24) : le `DMAC_Handler` de
m0boy, qui s'en sert, tournait en boucle et tout firmware de la META (Game Boy,
SG-1000, PICO-8) restait bloqué sur son premier transfert d'écran. gm0 le
modélise maintenant (un bit par canal dont un drapeau activé est levé).
Ses captures de la META montrent le rouge et le bleu échangés avec le
`META_LCD_BGR` de m0boy ; le même firmware Game Boy ou SG-1000 est touché.

## Profil des instructions Lua

Compiler p8_gen.c avec `-DP8_PROFILE_SITES` pour activer la table
`p8_sites` et les compteurs cumulés `p8_hits` de même indice. Chaque entrée
donne la fonction C, l’opcode, le numéro de prototype et le PC à partir de
zéro, puis la ligne du Lua compilé (1 à N, 0 si inconnue). Le compteur mesure
les passages dans le C émis, y compris les marqueurs EXTRAARG atteints par
enchaînement. Il reste cumulé après restauration. Sans cette option, la
table et les compteurs sont exclus du binaire.

Avec la même option dans le runtime et le code généré, `p8_site_stats[i]`
compte les entrées dans hash_find et p8_get_str (même sans capacité)
et les liens de collision effectivement suivis. Les accès directs au tableau
et les déplacements internes de réinsertion sont exclus. Une primitive
hérite du site appelant. Au retour de chaque fonction Lua, le site précédent
est rétabli. `p8_outside` regroupe le travail hors appel Lua et `p8_total`
cumule les deux catégories.

Les champs `direct_lua`, `indirect_lua`, `direct_native` et `indirect_native`
comptent les appels de la cartouche et de ses callbacks avant optimisation
par le compilateur C. L’entrée f0 est directe. Le dispatch de p8_call est
indirect, vers une fermeture Lua ou une primitive. Aucun appel direct de
primitive n’est encore émis. Les appels internes entre auxiliaires C sont
exclus. Une instruction CALL est attribuée au site de l’appelant.

Pour chaque catégorie de K_STR à K_CHARS, `allocations[kind - K_STR]`
donne le nombre de blocs obtenus et la somme des octets demandés avant
minimum de taille, alignement et en-tête. Une nouvelle tentative après GC
ne compte qu’une fois en cas de succès. Un redimensionnement compte tout
le nouveau tampon. Ces cumuls ne mesurent pas la mémoire vivante.

### Globales et ramasse-miettes

Le ramasse-miettes parcourt les mêmes globales que la sauvegarde. Si la
cartouche remplace une primitive comme `t` ou une constante par une table,
cette globale garde la table en vie. Régénérer les projets avec le nouveau
`p8c` pour bénéficier de la correction.

### Profil des chemins natifs — 1er janvier 2027

Régénérer le projet avant de lancer `tools/pico8_capture.py --profile` de
deepeel. La statistique des opérations sur nombres connus de `p8c` compte
uniquement l’émission finale. Elle exclut les calculs spéculatifs.

Avec `P8_PROFILE_SITES`, le C fournit les familles de chemins dans
`p8_paths`. Les compteurs `p8_routes` distinguent les visites fusionnées
validées, les échecs de lecture et de type à l’entrée de la fusion, les
succès et replis des primitives intégrées et les éléments sautés par
parcours accéléré. Un échec est imputé au début du groupe, même si une
lecture antérieure a réussi. Le parcours compte les éléments sautés
séparément des instructions effectivement visitées. Les recherches et
collisions du runtime excluent les lectures directes internes aux fusions.
Le profilage conserve les accès spécialisés. Pour mesurer la vitesse et
la taille, compiler sans `P8_PROFILE_SITES`.

### Profil des collectes

Avec `P8_PROFILE_SITES`, le pilote hôte compte les collectes périodiques
dans `gc_periodic`. Les allocateurs comptent les collectes après un premier
échec dans `gc_pressure` et celles imposées avant allocation par
`P8_GC_STRESS` dans `gc_stress`. Chaque collecte est imputée au site actif
ou au pilote hors site. Les compteurs de profil couvrent le processus et
ne sont pas restaurés avec la sauvegarde.

### Présentation explicite avec flip() — 28 décembre 2026

Régénérer le projet avec m0recomp. Un appel à `flip()` présente une image au
pilote commun, y compris dans une boucle au chargement ou dans une fonction
imbriquée. La trame suivante reprend après cet appel. La fin de `_draw`
reste une présentation implicite. Une boucle sans présentation ni retour
peut toujours bloquer le pilote.

Les cartouches qui lisent `flip` conservent les points de reprise et la pile
de valeurs dans les états. Le format a changé, utiliser des sauvegardes du
même binaire. Les compteurs d’appels C incluent la reconstruction des appels
suspendus. Cette reprise concerne le fil principal. Le cycle simple des coroutines est décrit ci-dessous.

Contrôle sur hôte Linux depuis deepeel avec `python3 -B tests/pico8_desync.py`.
Les scénarios de boucle et de callbacks concordent sur 600 trames avec la
référence femto8 sans fenêtre. Aucun essai physique sur console.

### Coroutines

Après régénération, `cocreate` accepte une fonction Lua. `coresume` lui passe
les arguments initiaux et renvoie le succès puis les résultats à la fin.
Comme dans femto8, `yield` ignore ses arguments et les valeurs de reprise.
Une coroutine peut en reprendre une autre. Pendant cet appel, `costatus`
indique `normal` pour le parent et `running` pour l’enfant. Après un `yield`,
le fil qui cède devient `suspended` et le parent redevient `running`. La suspension conserve les
registres dans le tas et consomme trois Val par emplacement sauvegardé.
Après la fin, `coresume` renvoie `false` et `"cannot resume dead coroutine"`.
La coroutine reste dans l’état `dead`.
Dans une coroutine, `flip()` présente une image. À la trame suivante, le fil
continue après `flip()` dans le même appel à `coresume`.
Pendant un `yield`, une fermeture peut modifier une variable locale du fil
suspendu. À la reprise, le fil retrouve cette valeur. La fermeture conserve
l’accès à la variable après la fin du fil.
Dans une coroutine, `error(message, 0)` termine le fil
et `coresume` renvoie `false` et le message sans préfixe de localisation.
Après régénération, un cycle par `__index` ou `__newindex` dans une
coroutine fait aussi échouer `coresume` avec `false` et `loop in gettable` ou
`loop in settable`, sans préfixe de localisation. Hors coroutine, cette erreur reste fatale. Les autres niveaux,
le niveau implicite et les autres erreurs du moteur restent fatals.

## Primitives ajoutées le 30 décembre 2026

`ipairs`, `pack` et `stop` (le jeu s’arrête avec le message) ; `holdframe` et `extcmd` sont acceptées sans effet. Restent absentes et annoncées à la conversion : `load`, `cstore`, `serial`, `trace`.
