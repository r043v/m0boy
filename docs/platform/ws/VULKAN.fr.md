# WonderSwan : rendu vidéo Vulkan

Le projet PC généré (`--target pc`) sait composer l'image WonderSwan / WonderSwan Color avec un shader de calcul.
Le renderer SDL reste le défaut.

## Utilisation

```
jeu_pc --video vulkan        # ou M0BOY_VIDEO=vulkan
```

- La partie Vulkan n'est compilée que si la construction trouve les en-têtes Vulkan et `glslangValidator`
  (CMake du projet ou bloc `needs vulkan glslang` de `m0boy.build`).
- Sans périphérique Vulkan utilisable, le programme le dit et reprend le renderer SDL.
- Les filtres (F8) et les modes d'affichage (F10) sont ceux du front PC ; les filtres sont refaits dans le shader
  de présentation.
- La présentation n'attend pas le rafraîchissement de l'écran : le programme se cadence lui-même.

## Fonctionnement

1. À chaque ligne visible, `ws_capture_line` (`targets/wonderswan/video/ws_capture.c`) copie les 64 ports vidéo et le
   mode, les blocs de 256 octets de RAM écrits depuis la ligne précédente, et la table des sprites si elle a changé.
2. `m0_vk_composite` envoie ces blocs à la mémoire vidéo persistante du GPU et lance `ws.comp` par tranches de lignes
   qui partagent la même mémoire : les effets en cours d'image sont donc conservés.
3. L'image n'est jamais relue pendant le jeu. Elle l'est pour une capture d'écran (F12), et après la dernière trame
   pour `--ppm` et l'empreinte `run_hash`.

Le runtime doit être compilé avec `WS_VIDEO_CAPTURE=1` : chaque écriture en RAM (bus, DMA, code traduit) marque son
bloc dans `ws_video_dirty`. **Tout nouveau chemin qui écrit directement `ws->ram` doit appeler `WS_VIDEO_MARK`**,
sinon l'image GPU reste en retard. Le chargement d'un état invalide la capture. La table de marques est globale :
une seule machine capturée par processus.

## Vérification

Le renderer logiciel (`ws_video.c`) est l'oracle. Le test `wonderswan_vulkan` :

- compare pixel à pixel 61 trames synthétiques (mono, couleur 2 bpp, 4 bpp planaire et compacté, changements en cours
  d'image, trame abandonnée) ;
- présente dans une surface « headless » et compare la fenêtre à un modèle CPU des filtres et de la mise à l'échelle,
  avec redimensionnement.

Résultat : identique sur lavapipe (llvmpipe), sans erreur des couches de validation et de synchronisation.
`tests/test_ws_e2e.py` compare aussi l'image `--video vulkan` du projet PC à celle du renderer SDL.

**Non essayé : aucun GPU matériel ni écran réel.** Le code interactif (fenêtre, redimensionnement, plein écran) n'a
tourné qu'avec les pilotes SDL `dummy` et `offscreen`.

## Coût CPU

Mesure du 27/12/2026, `perf stat -e instructions:u`, `ws_video_bench` (clang, Release), 1200 trames. La scène est
générée : deux plans pleins, fenêtre, 128 sprites, tuiles, carte et sprites animés, défilement modifié à chaque ligne.
Le coût de la même scène avec des lignes jetées (`none`) est soustrait.

| Instructions CPU par trame | Couleur 4 bpp | Mono |
| --- | ---: | ---: |
| Rendu logiciel (rendu des lignes et conversion ARGB) | 2 947 000 | 3 733 000 |
| Capture (et recopie des blocs modifiés) | 39 000 | 39 000 |
| Rapport | 76 | 96 |

Mémoire vidéo transmise : environ 3,6 Kio par trame en couleur, 3,1 Kio en mono.

Ce que ces chiffres ne comptent pas :

- le pilote Vulkan (enregistrement et soumission des commandes, copie vers le tampon de transfert) : **non mesuré** ;
- la composition : sur GPU matériel elle quitte le CPU ; sur lavapipe elle s'exécute sur le CPU et peut coûter plus
  que le rendu logiciel ;
- la présentation, des deux côtés ;
- le marquage des écritures (un rangement par écriture en RAM), présent dans les trois variantes du banc.

Le balayage des 256 marques à chaque ligne (`m0_vc_dirty`) saute désormais 32 marques propres d'un coup : la
capture est passée de 107 000 à 39 000 instructions par trame sur cette scène, avec la même somme de contrôle.

Reproduire :

```
ninja ws_video_bench
perf stat -e instructions:u bin/ws_video_bench none 1200
perf stat -e instructions:u bin/ws_video_bench soft 1200
perf stat -e instructions:u bin/ws_video_bench capture 1200     # ajouter "mono" pour le modèle mono
```

## Temps du fil d'émulation et décision (27/12/2026)

`ws_video_bench soft|capture|vulkan 1200` : temps CPU du seul fil d'émulation (`CLOCK_THREAD_CPUTIME_ID`, meilleur
de trois passes, machine chargée par d'autres travaux) ; lavapipe compose sur d'autres fils, comme le ferait
un GPU. Instructions du fil principal (`perf stat -i`), scène `none` comprise.

| Par trame | Logiciel | Capture seule | Vulkan (capture et pilote) |
| --- | ---: | ---: | ---: |
| Temps CPU | 0,12 à 0,19 ms | 0,006 ms | 0,017 ms |
| Instructions | 1 529 000 | — | 215 000 |

**Décision** : Vulkan gagne environ 0,1 à 0,17 ms par trame, soit environ 1 % d'une trame de 13,25 ms. Le backend
reste proposé (`--video vulkan`) ; SDL reste le défaut : il agrandit déjà la texture sur le GPU, l'agrandissement
ne justifie donc pas de composer sur le GPU.

Rendu logiciel : la rangée d'une tuile est décodée une fois (huit pixels) et le mode vidéo lu une fois par ligne :
2 947 000 à 1 529 000 instructions par trame en couleur 4 bpp (-49 %), 3 779 000 à 3 130 000 en mono (-17 %,
total du processus), mêmes sommes de contrôle.

Identité à l'échelle 1 : le test compare désormais beaucoup plus de trames aléatoires, et le nombre de tours
est son argument ; passage long du 27/12/2026 : 3001 trames, toutes identiques (lavapipe).

## Rendu logiciel du 28 décembre 2026

Rangées de huit points (voir [RECOMPILATION.fr.md](RECOMPILATION.fr.md)) : 1 108 000 instructions par trame en
couleur, 1 361 000 en mono sur la scène de `ws_video_bench`. Le logiciel reste le défaut.
