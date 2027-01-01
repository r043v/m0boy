# La fenêtre commune des programmes PC

Règle (AGENTS.md) : une seule fenêtre pour tous les modes de toutes les
plateformes (recompilé, port natif, interpréteur, logiciel ou Vulkan). Tout ce
qui suit est écrit une fois dans `targets/consoles/pc/pc_frontend.c`. Une
console ne fournit que son image, son son, son état et la disposition de sa
manette.

## Ce que la fenêtre commune fait

| Touche | Effet |
| --- | --- |
| F5 | sauvegarde d'état (console qui en a) et instantané (voir ci-dessous) |
| F6, F7 | choix de l'emplacement, chargement |
| F8 | filtre (pas sur le rendu Vulkan propre à une console) |
| F10 | mise à l'échelle : `fit`, `fill`, `crop`, `integer` |
| F11 | plein écran |
| F12 | capture d'écran `m0boy-NNN.bmp` |
| P / Pause | pause (l'image reste affichée, y compris après redimensionnement) |
| Tab (maintenu) | vitesse maximale, si la console cadence par la fenêtre |
| Échap | quitte (selon la console) |

Le titre donne la vitesse réelle. `M0BOY_WINDOW=1280x720|full` et
`M0BOY_DISPLAY` fixent la fenêtre de départ.

- **Instantané (F5)** : `M0BOY_SNAPSHOT=DOSSIER` reçoit `snapN.state` (si la
  console a un état) et les 8 images suivantes en PPM. Une console sans état
  rechargeable (Saturn) l'écrit dans le dossier courant à défaut de variable.
  Saturn écrit pour chaque image la composition GPU (`-gpu`), l'agrandie
  (`-xN`) et le rendu logiciel (`-sw`). L'ancien nom `SATURN_SNAPSHOT` reste
  accepté.
- **Enregistrement et rejeu** : `M0BOY_RECORD=FICHIER` garde un enregistrement
  de taille fixe par trame, `M0BOY_REPLAY=FICHIER` le rejoue puis rend la main
  au joueur. Saturn : 8 octets (format `--pads`, manette 3D) ; anciens noms
  `SATURN_RECORD`, `SATURN_WINDOW_PADS`. Les consoles qui lisent
  `pc_frontend_buttons` : 2 octets (bits `PC_UP`…).
  La Master System lit deux manettes (`pc_frontend_players`, 8 octets) : ses
  enregistrements d'avant le 1er janvier 2027 (2 octets) ne se rejouent plus.
- **Clavier MSX** : le programme MSX PC reçoit le clavier comme matrice MSX
  (`pc_keyboard_matrix`, 11 octets après les manettes dans l'enregistrement,
  donc les anciens enregistrements MSX ne se rejouent plus). Les lettres suivent
  le caractère tapé, le reste la place de la touche. Échap, Pause, F3 et F5
  restent à la fenêtre : Fin donne ESC, Arrêt défil STOP, Page haut et Page bas
  F3 et F5, la touche menu SELECT. Tab va au MSX (pas de vitesse maximale) et P
  ne met plus en pause ; les flèches, X et Z servent aussi de manette.

## Pour brancher une console

- Image en mémoire : `pc_frontend_open`, puis `pc_frontend_present_as` à chaque
  trame (tout le reste est automatique) ; `aspect` si les points ne sont pas
  carrés.
- Rendu GPU propre : `pc_frontend_window` (la fenêtre seule), `redraw`,
  `pc_frontend_events`, `pc_frontend_count`, `pc_frontend_hold`.
- Manette : une table `PcButton` et `pc_frontend_layout`.
- Son : `pc_audio_open`, `pc_audio_queue`. Cadence par la fenêtre : `nominal_hz`
  puis `pc_frontend_pace` après chaque image (Tab compris). États : `pc_frontend_states`.

## Avancement par console

| Programme | Fenêtre commune | Reste à faire |
| --- | --- | --- |
| Saturn (`saturn_host`, logiciel et Vulkan) | oui | chargement d'état (F7) |
| Firmwares PC de `pc_hw.c` (GB, NES, SG-1000…) | oui : touches, son | — |
| GBA (`gba_play`) | oui | son commun |
| Mega Drive (`md_full_pc`) | oui : touches, son, cadence, états | — |
| Neo Geo (`neogeo_host`) | oui : touches, son, cadence | chargement d'état (F7) |
| PC Engine (`pce_pc`, `pce_cd_pc`) | oui : touches, son, cadence (états : HuCard seulement) | — |
| SNES (`snes_pc`) | oui : touches, son, cadence, états | — |
| Neo Geo Pocket, Vectrex, WonderSwan (`ws_pc`) | oui : touches, son, cadence, états | — |
| Lecteur (`player/`) | oui | son commun |
| DOS (`dos_host.c`) | non | tout |
| Cortex-M0+ META (`m0_pc.c`) | oui : touches, son, cadence | états |
| Cortex-M0+ Pokitto (`m0_native_pc`) | non : pas d'écran sur la carte commune | écran, son |
| Visionneuse Pokitto gm0 (`m0_firmware_pc`) | non | gardée jusqu'au remplacement de gm0 |
| Game Boy hôte (`gbl_host.c`, `gbl_play`) | oui : touches, son, cadence | états |
| SG-1000 (`sg_player.c`) | oui : touches, son, cadence | états |
| WonderSwan hôte (`ws_play.c`, rejeu TAS) | oui : son, cadence | — |
| GP32 (`gp32_sdl.c`) | non | tout |

« Oui » veut dire : ouverture et touches par la fenêtre commune. Les nouvelles
fonctions (instantané, rejeu) n'ont été essayées en fenêtre que sur Saturn ;
les autres programmes de cette liste les héritent sans essai propre.
