# Audit des modifications depuis le binaire NiGHTS du 24 décembre 2026

Référence : binaire de `jouer/` (24/12, 05:12), source `19ee8dbf`. Binaire actuel (`jouer-nouveau/`) : `9c41bc5b`
(26/12, 22:24) plus quelques retouches ultérieures reportées à la main. Fait le 27 décembre 2026.

## Vitesse du processeur : pas de régression

4 300 trames d'une même partie, rendu logiciel, instructions comptées par `perf` :

| Essai | 19ee8dbf | 9c41bc5b |
|---|---|---|
| mêmes options de build, avec rendu | 313,5 G | 311,5 G |
| machine seule, sans rendu | 60,9 G | 58,9 G |

Binaire du 24 contre binaire actuel avec PGO, sur des appuis que les deux comprennent : 327,6 G / 26,0 s contre
308,1 G / 26,3 s, images identiques aux trames 1500, 3000 et 4299.

**Mesure fausse annoncée d'abord (+31 %, puis +12 %)** : les appuis enregistrés par le binaire actuel marquent la
manette simple (bit 15). Le binaire du 24 ne connaît pas ce bit et jouait une autre partie. Pour comparer deux
versions : effacer le bit 15 et vérifier que les images sont les mêmes.

## Mode HD : plus de travail pour le GPU (non mesuré)

`SATURN_QUALITY=max` allume depuis le 24 deux options qui ajoutent du travail : `SATURN_MESH=alpha` et
`SATURN_ROTATION=fine` (`SATURN_VDP2_SCALE=2`, ajouté aussi, en retire). Le compositeur et le rastériseur Vulkan ont
également été réécrits en partie. C'est la piste probable si la fenêtre HD paraît moins rapide ; elle reste à mesurer
sur la machine du propriétaire.

## Ce qui a changé pour le joueur

| Domaine | Changement | Vérifié |
|---|---|---|
| Vulkan | filtre des fonds limité aux texels voisins (logo « Sonic Team » triplé) | à l'image |
| Fenêtre logicielle | vue VBlank-in (menu « Select Diary » une image sur deux) | à l'image, rejeu |
| Fenêtre | `F5` (instantané), enregistrement des appuis, manette simple | partie jouée |
| VDP1 | ordre mémorisé des faces, désactivé par défaut (`SATURN_ORDER_HOLD=1`) | « Dreams » seulement, sans test |
| VDP1 logiciel | 8 bits par point, double entrelacement | non revérifié ici |
| VDP2 logiciel | « screen-over » 1 des plans tournés | non revérifié ici |
| Bus, SCU, 68000, port | accès groupés, DMA depuis le bus B, temps des attentes | non revérifié ici (images et coût ci-dessus) |

Les manches de NiGHTS hachées et le clignotement des faces existent aussi avec le binaire du 24 : ce ne sont pas des
régressions de cette période.

## Risques

- Les commits de `main` après `9c41bc5b` (interface `port_call` à trois arguments, `SATURN_NATIVE_SYNC`, fenêtre
  commune) ne sont **pas** dans le binaire joué : le code généré de NiGHTS (`gen-n8`) ne compile plus avec eux. Aucune
  régénération de NiGHTS avec `main` n'a été essayée dans cet audit.
- La fenêtre commune (`082f78ae`) avait cassé la compilation de deepeel (corrigé côté deepeel, `00cfa72a`).
- L'ordre mémorisé réécrit la liste en VRAM : à laisser désactivé dans toute comparaison avec une référence.

## Portée

Audit par mesures et lecture ciblée des différences (72 commits sur les cibles Saturn et la fenêtre commune, dont ceux
des autres consoles non relus). La fidélité matérielle poste par poste est traitée à part
(`docs/platform/saturn/FIDELITE.fr.md` de deepeel, en cours).
