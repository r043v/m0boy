# Affichage Saturn

Depuis la racine du dépôt, avec une image disque et un BIOS compatibles
conservés hors du dépôt, lancer la fenêtre avec les commandes suivantes.

```sh
cmake --build build --target saturn_host
build/bin/saturn_host "$CUE" --bios "$BIOS" --window
```

La fenêtre conserve le format 4:3 lors des changements de résolution.
Un passage de 352 × 224 à 704 × 224 double le nombre de points horizontaux
sans élargir la scène. Les captures conservent leurs dimensions natives.

## Comparer les moteurs

- Par défaut, la fenêtre utilise Vulkan si disponible.
- `DEEPEEL_SATURN_VDP1_VULKAN=0` confie les sprites au CPU et conserve la
  composition Vulkan. Cette combinaison permet d’isoler le dessin VDP1.
- `DEEPEEL_SATURN_VIDEO=software` confie aussi la composition au CPU.
- `DEEPEEL_SAT_SOUND_WRITE=1` active les écritures différées en RAM son
  comme dans deepeel. Garder la même valeur pour comparer deux rejeux.

## Listes de dessin et composition

Le VDP1 aligne les cibles de saut sur 32 octets. Un appel imbriqué conserve
la première adresse de retour. Les sommets sont signés sur 13 bits et
l’origine locale sur 11 bits. Pour une liste instantanée, les moteurs CPU
et Vulkan détectent les cycles en suivant l’adresse de commande et le
retour éventuel. Le plafond de 8 192 commandes demeure. Sur CPU, le
découpage des segments préserve les codes de fin de texture et le pixel
voisin d’une diagonale.

Le rendu logiciel applique les fenêtres rectangulaires ou par ligne,
la transformation affine du fond RBG0 et l’addition des couleurs des
fonds. Ces fonctions couvrent la scène testée dans NiGHTS. Pour les
tables de coefficients de rotation, RBG1 ou le mélange pondéré, utiliser
Vulkan. Le rendu logiciel ne couvre pas encore ces effets.
