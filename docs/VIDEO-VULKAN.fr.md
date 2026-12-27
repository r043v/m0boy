# Backend vidéo Vulkan commun

Note de conception pour ajouter une plateforme. Premier utilisateur : la WonderSwan
([platform/ws/VULKAN.fr.md](platform/ws/VULKAN.fr.md)).

## Couches

| Couche | Fichiers | Rôle |
| --- | --- | --- |
| Swapchain | `targets/common/video/m0_vk_swapchain.c` | partagé avec la présentation Saturn ; sans système de fenêtre |
| Backend | `targets/common/video/m0_vk.c` | périphérique, image CPU ou compositeur, filtres, présentation |
| Capture | `targets/common/video/m0_vcapture.c` | registres par ligne et blocs de mémoire vidéo modifiés |
| Front PC | `targets/consoles/pc/pc_vulkan.c` | choix à l'exécution, surface SDL, repli sur SDL |

La Saturn garde son propre périphérique, ses pipelines et son shader de présentation ; seul le swapchain est commun.

## Ajouter une plateforme à tuiles et sprites

1. Choisir un espace « mémoire vidéo » plat : VRAM, puis palette, puis table des sprites à des décalages fixes.
2. Choisir les mots de registres par ligne visible.
3. Capture : `m0_vc_line`, puis `m0_vc_dirty` pour les grandes zones (les écritures marquent un octet par bloc de
   256 octets) ou `m0_vc_compare` pour les petites (palette, OAM), puis `m0_vc_line_done`.
4. Écrire le shader : bindings 0 mémoire, 1 registres, 2 image ; constantes `first, count, reg_words, width` ;
   groupes de 32 x 1.
5. Garder le renderer logiciel comme oracle et comparer pixel à pixel par relecture, dans les tests seulement.
6. Front : `m0_vk_compositor`, puis `pc_frontend_present_gpu` à la place de `pc_frontend_present`.

Une plateforme sans compositeur profite déjà du backend : avec `M0BOY_PC_VULKAN`, `pc_frontend_present` envoie
l'image du CPU et Vulkan la met à l'échelle. Il reste à compiler les sources dans son projet généré (voir le
générateur WonderSwan).

## Points d'attention

- Une trame capturée doit être consommée, sinon la capture est invalidée et la suivante transmet toute la mémoire.
- Les états internes du matériel qui dépendent de la ligne précédente (compteurs verticaux, limite de sprites,
  défilement verrouillé) se calculent côté CPU et se passent en registres de ligne.
- Une collision de sprites ou un débordement lisible par le jeu doit rester calculé par le CPU : le GPU n'est pas relu.
- Les écritures en milieu de ligne ne sont pas représentées : la granularité est la ligne.
- Si les marques deviennent globales, une seule machine capturée par processus.

Portées à ce jour, avec un shader par famille de puces :

- WonderSwan / WonderSwan Color : [platform/ws/VULKAN.fr.md](platform/ws/VULKAN.fr.md) ;
- SG-1000 : [platform/sg1000/VULKAN.fr.md](platform/sg1000/VULKAN.fr.md) ;
- Master System et Game Gear : [platform/gg/VULKAN.fr.md](platform/gg/VULKAN.fr.md) ;
- MSX (TMS9918A, même shader que le SG-1000) : [platform/msx/VULKAN.fr.md](platform/msx/VULKAN.fr.md) ;
- Game Boy (DMG et CGB) : [platform/gb/VULKAN.fr.md](platform/gb/VULKAN.fr.md) ;
- Game Boy Advance : [platform/gba/VULKAN.fr.md](platform/gba/VULKAN.fr.md) ;
- NES (2C02) : [platform/nes/VULKAN.fr.md](platform/nes/VULKAN.fr.md) ;
- PC Engine (HuC6270/VCE) : [platform/pce/VULKAN.fr.md](platform/pce/VULKAN.fr.md) ;
- Neo Geo Pocket (K2GE) : [platform/ngp/VULKAN.fr.md](platform/ngp/VULKAN.fr.md) ;
- Mega Drive (VDP) : [platform/megadrive/VULKAN.fr.md](platform/megadrive/VULKAN.fr.md) ;
- SNES (PPU) : [platform/snes/VULKAN.fr.md](platform/snes/VULKAN.fr.md) ;
- Neo Geo (LSPC) : [platform/neogeo/VULKAN.fr.md](platform/neogeo/VULKAN.fr.md).

Les mesures de coût CPU de ces portages sont dans chaque note de plateforme ;
elles ont été faites sous lavapipe uniquement. `m0_vcapture.c` n'a pas été
modifié par ces portages.
