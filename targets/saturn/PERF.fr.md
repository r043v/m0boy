# Saturn : audits de performance

Audit rapide à chaque lecture de code ; les gains non chiffrés ne sont pas mesurés.

## 16 décembre 2026 : tracé VDP1 (`runtime/saturn_vdp.c`)

- **Fait** : `v1_axis` divisait en 64 bits, environ quatre fois par pixel ; la
  plage des coordonnées permet une division 32 bits. Gain non mesuré.
- À faire : `v1_axis` et `v1_ramp` divisent encore à chaque pixel ; un pas
  incrémental (accumulateur d'erreur, comme le matériel) supprimerait ces
  divisions.
- À faire : `v1_texel` retrie le mode couleur, le code de fin et la transparence
  à chaque pixel ; une boucle par mode les sortirait de la boucle.
- À faire : `v1_plot` reteste le clipping, le maillage et le mélange à chaque
  pixel, même quand PMOD les désactive.
- Le shader `video/shaders/vdp1.comp` n'a pas été audité.

## 16 décembre 2026 : échéances du lot de ticks (`runtime/saturn_devices.c`)

- **Fait** (fidélité) : DMAC SH-2, DSP SCU et VDP1 bornent le lot. Le coût n'est
  pas mesuré : un DSP en marche force un lot d'un cycle.
- À faire : exécuter le DSP par tranches jusqu'à son prochain accès à la work RAM
  au lieu de couper le lot à chaque instruction.
- **Fait** : `chainable()`, les réponses de commande CD et les diagnostics de fin
  de trame lisent leur variable d'environnement une seule fois. Gain non mesuré.

## 16 décembre 2026 : profil du rejeu NiGHTS (2000 trames, `perf`, capture WRAM)

`step_inner` 31 %, `sequential` 9 %, `slave_catch_up` 7 %, `saturn_step` 5 %,
`saturn_devices_tick` 5 %, `cache_read` 5 %, `fetch` 4 %, `write_bus` 4 %,
`read_bus` 4 %, `load_interlock` 4 %. Le SH-2 domine : c'est la cible de la
recompilation. `getenv` n'apparaît pas (moins de 0,5 %) : sa mise en cache,
notée plus haut, n'est pas prioritaire.

## 16 décembre 2026 : interlock de chargement (`runtime/sh2.c`)

- **Fait** : `load_interlock` faisait deux `switch` par instruction ; une table de
  64 Kio d'entrées (registres lus et registre chargé par opcode), construite au
  démarrage à partir des mêmes règles, les remplace. Sur 2 000 trames de NiGHTS :
  41,4–43,6 s avant, 39,2–40,7 s après, capture WRAM identique bit à bit.

## 16 décembre 2026 : 68000 son (`runtime/saturn_m68k.c`)

- **Fait** (fidélité) : le dépassement d'une tranche est reporté sur la suivante ;
  chaque lecture du bus son coûte 2 cycles de plus (6 au lieu de 4, comme
  Saturnus) ; le décodeur de boucles d'attente (`md_m68k_wait.h`) ne facture plus
  ces cycles quand il ne fait que lire le code.
- À faire : `md_wait_branch` redécode à chaque branchement arrière d'une boucle
  non reconnue ; mémoriser les échecs par adresse.
