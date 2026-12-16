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
