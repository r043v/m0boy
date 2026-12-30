# Cœur DOS x86

`dos_host` charge les programmes DOS/4GW LE et exécute le code x86 en C
portable. Le mode protégé plat et les services DOS/DPMI sont partagés avec
deepeel. Les fichiers de données sont lus dans le dossier du programme.

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTS=ON
cmake --build build --target dos_host dos_x86_test
ctest --test-dir build -R '^dos_x86_test$' --output-on-failure
build/bin/dos_host /chemin/PROGRAM.EXE 1000000
build/bin/dos_host /chemin/PROGRAM.EXE --video
```

Le nombre de pas du harnais comprend les itérations des instructions REP.
Avec SDL2, `--video` rend la mémoire et la palette VGA en mode 13h et transmet
les événements de souris au service INT 33h ainsi que les touches usuelles
au gestionnaire IRQ1 du programme.
Le frontal cadence le mode 13h à 70,086 trames/s. Le rythme VGA, le compteur
BIOS et le mixeur partagent une horloge virtuelle déterministe. Une trame
correspond à 262 144 pas de l’interpréteur. Le harnais dispose de 16 Mio de RAM.

Avec `STKRUN.EXE` à côté du programme, le HLE DiamondWare Sound ToolKit
mixe les effets PCM DWD et la musique DWM vers SDL2 en stéréo à 48 kHz.
La synthèse FM à deux opérateurs approxime le rendu OPL.

La fenêtre est la fenêtre commune de m0boy : F5/F7 sauvent et rechargent l'état,
F6 choisit le slot ; F5 à F8, F11, F12 et Pause ne sont pas transmis au programme.

Le menu de Ganja Farmer a été vérifié avec ses fichiers de données.
Le x87 ne couvre qu’une partie des instructions et repose sur le
`long double` de l’hôte.

## Traduction (`m0recomp --system dos`)

`INT`, `IN`/`OUT` et les chargements de registre de segment (`MOV`, `POP`) sont traduits : la région rend les
registres au processeur, appelle le même service, port ou chargeur de descripteur que l'interpréteur, puis les
reprend. Restent à l'interpréteur les transferts lointains (`JMP`/`CALL`/`RET` far, `IRET`), `INT3`, `INTO`,
`HLT`, le x87 et les formes que `supported` ne nomme pas.
