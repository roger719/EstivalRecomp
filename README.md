# Senran Kagura: Estival Versus — Recompilateur Statique (PC Linux & Nintendo Switch)

Recompilateur statique (AOT ARM/Thumb-2 → C++20) de **Senran Kagura: Estival Versus (PS Vita)** vers **Linux x86_64** (OpenGL 4.5 / SDL2) et **Nintendo Switch** (libnx / EGL / OpenGL 4.5 avec thread de rendu asynchrone dédié).

> **Avertissement légal** : Ce dépôt ne contient **aucun fichier propriétaire** de Marvelous / Tamsoft / Sony (aucun asset, aucun `eboot.bin`, aucun DLC, aucun code généré à partir du jeu). Vous devez fournir votre propre dump légalement acquis et déchiffré de votre cartouche/version PS Vita.

---

## Prérequis

### Linux (PC)
- Compilateur C++20 (`g++` ou `clang++`), `cmake` ≥ 3.15
- Bibliothèques système : `SDL2`, `OpenGL`, `Capstone`, `zlib`, `nlohmann-json`, `FFmpeg` (`libavcodec`, `libswscale`, `libavutil`)
- Optionnel pour le sélecteur de dossier natif : `zenity` ou `kdialog`

Exemple Ubuntu/Debian :
```bash
sudo apt install build-essential cmake libsdl2-dev libgl1-mesa-dev libcapstone-dev zlib1g-dev nlohmann-json3-dev libavcodec-dev libswscale-dev libavutil-dev zenity
```

### Nintendo Switch (cross-compilation)
- **devkitPro / devkitA64** + `libnx` + `switch-sdl2` + `switch-mesa` + `switch-ffmpeg` + `switch-nlohmann-json`

---

## Compilation et utilisation

### 1. Compiler les outils du recompilateur et l'application d'installation (`sk_setup`)
```bash
cmake -B build
cmake --build build --target vita_inspect lifter_generator sk_setup -j$(nproc)
```

### 2. Recompiler le jeu (PC Linux)
```bash
./build/sk_setup
```
1. Cliquez sur **`[1] Choisir dossier...`** ou **glissez-déposez** votre dossier de dump PS Vita déchiffré (contenant `eboot.bin` ainsi que `sound/`, `Movie/`, `tpk/`, etc.).
2. Cliquez sur **`[2] Recompiler le jeu`** (`vita_inspect` → `lifter_generator` → `cmake` → `sk_recomp`).
3. Lancez le jeu via **`[3] Lancer le jeu !`** ou `./build/sk_recomp`.

Mode CLI :
```bash
./build/sk_setup --game-dir /chemin/vers/dump_dechiffre --cli
```

### 3. Compiler pour Nintendo Switch (`.nro`)
Une fois les sources `generated/` produites par l'étape précédente :
```bash
./tools/build_switch.sh
```
Le binaire est généré dans `build_switch/sk_estival_versus.nro`. Copiez-le sur la carte SD dans `sdmc:/switch/sk_estival_versus/` avec `game_data/decrypted/`, `game_data/elfs/{eboot_metadata.json,eboot_relocated.elf}` (et optionnellement `game_data/addcont/` pour vos DLC). Lancez le Homebrew Menu en **Title Override** (maintenez `R` au lancement d'un jeu).

---

## Contrôles & Fonctionnalités

- **Menu Paramètres en jeu** (`-` / Minus sur Switch, `F1` / `Home` sur PC) :
  - **Graphics** : résolution interne, anti-aliasing (`Off`, `FXAA`, `SMAA`, `MSAA 4x`), limite FPS (`30 / 60 / 120 / Illimité`), VSync, overlay performances.
  - **Mods** : gestionnaire de mods PS Vita (`rePatch`) dans `mods/<NomDuMod>/`.
  - **Saves** : gestion multi-profils de sauvegardes (`savedata/`).
  - **Controller** : icônes de boutons (`PlayStation`, `Xbox`, `Nintendo`, `Keyboard`) et inversion `A/B`.
  - **Divers** : activation/désactivation du **Mode Photo (`R3`)**.
- **Mode Photo (Switch)** — clic sur le **Stick Droit (`R3`)** :
  - Caméra libre 6-DoF (`Stick Gauche` déplacer, `Stick Droit` orienter, `L/R` hauteur), **Zoom**, **Inclinaison**, **9 filtres de couleur**, **Flou d'arrière-plan Bokeh (DoF)** avec mise au point Auto/Manuelle, masquage du HUD, capture haute résolution dans `photos/photo_XXXX.bmp` (`A`).
- **Clavier PC (AZERTY)** : `Z/Q/S/D` (stick gauche), Flèches (D-Pad), `K` (Croix), `L` (Rond), `J` (Carré), `I` (Triangle), `A/E` (L/R), `Entrée` (Start), `Échap/Tab` (Select).
