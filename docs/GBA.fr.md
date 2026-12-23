# Game Boy Advance

Le système `gba` est écrit pour ce dépôt, sans code d'émulateur tiers. Son
processeur est le cœur ARMv4T commun (`targets/common/runtime/armv4t_*.h`),
en profil ARM7TDMI ; la GP32 utilise le même en profil ARM920T. La sémantique
des instructions n'existe donc qu'une fois, pour l'exécution comme pour le
code recompilé.

## Utilisation

```sh
m0boy jeu.gba pc --no-deepeel     # carte jeu.code à côté de la ROM si elle existe
./m0_gba jeu.gba --play           # fenêtre, son, états F5/F7
```

Aucun BIOS n'est nécessaire : ses services sont réécrits dans `gba_bios.c`.
`--bios FICHIER` utilise celui de la console. La sauvegarde est le fichier
`.sav` placé à côté de la ROM.

Sans carte de code, le projet fonctionne entièrement par le cœur ARMv4T.
deepeel n'explore pas encore la GBA : la carte vient d'une exécution.

```sh
./m0_gba jeu.gba --frames 6000 --input touches --code jeu.code
m0recomp jeu.gba --system gba --target pc -o projet --coverage jeu.code
```

`--input` lit un masque de touches par trame. Plusieurs `--coverage` se
fusionnent. Le code présent dans la carte est traduit en C ; le reste passe
par le cœur. Le code exécuté en RAM est comparé à celui de la carte à chaque
passage : un code remplacé en cours de jeu reste donc exact.

## Ce qui est vérifié

- `tests/test_gba_native.py` construit une cartouche ARM/Thumb synthétique
  (ROM, RAM, interruptions, `Halt`, code réécrit) et exige le même nombre de
  pas, le même état, les mêmes images et le même son en interprété et en natif,
  y compris avec une carte trouée.
- `targets/gba` contient les tests des composants, du bus, de l'affichage et
  des séquences.
- Une cartouche commerciale a été rejouée sur 6 000 trames d'introduction et de
  menus, avec les mêmes résultats en interprété et en natif. La suite du jeu
  n'a pas été essayée.

La fenêtre a été essayée avec les pilotes SDL factices, sans écran ni son
réels. Aucun résultat n'a été comparé à une console.
