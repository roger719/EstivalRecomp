# Senran Kagura: Estival Versus — Recompilateur Statique (Alpha 0.1)

Recompilateur statique expérimental (AOT ARM/Thumb-2 → C++20) de **Senran Kagura: Estival Versus (PS Vita)** vers Linux x86_64 (OpenGL 4.5 / SDL2, architecture C++ pur préparée pour un futur portage Nintendo Switch).

> **Avertissement légal** : Ce dépôt ne contient **aucun fichier propriétaire** de Marvelous / Tamsoft / Sony (aucun asset, aucun `eboot.bin`, aucun code généré à partir du jeu). Vous devez fournir votre propre dump légalement acquis et déchiffré de votre cartouche/version PS Vita.

---

## Prérequis (Linux)

- Compilateur C++20 (`g++` ou `clang++`), `cmake` ≥ 3.15
- Bibliothèques système : `SDL2`, `OpenGL`, `Capstone`, `zlib`, `nlohmann-json`, `FFmpeg` (`libavcodec`, `libswscale`, `libavutil`)
- Optionnel pour le sélecteur de dossier natif : `zenity` ou `kdialog` (sinon le glisser-déposer et l'option `--game-dir` fonctionnent toujours)

Exemple Ubuntu/Debian :
```bash
sudo apt install build-essential cmake libsdl2-dev libgl1-mesa-dev libcapstone-dev zlib1g-dev nlohmann-json3-dev libavcodec-dev libswscale-dev libavutil-dev zenity
```

---

## Compilation et utilisation (Alpha 0.1)

### 1. Compiler les outils du recompilateur et l'application d'installation (`sk_setup`)
```bash
cmake -B build
cmake --build build --target vita_inspect lifter_generator sk_setup -j$(nproc)
```

### 2. Lancer l'application de recompilation
```bash
./build/sk_setup
```
1. Cliquez sur **`[1] Choisir dossier...`** ou **glissez-déposez** votre dossier de dump PS Vita déchiffré (contenant `eboot.bin` ainsi que les dossiers du jeu `sound/`, `Movie/`, etc.) sur la fenêtre.
2. Cliquez sur **`[2] Recompiler le jeu`** : l'application exécute automatiquement les 4 étapes (`vita_inspect` → `lifter_generator` → `cmake` → compilation de `sk_recomp`).
3. Une fois terminé, cliquez sur **`[3] Lancer le jeu !`** (ou exécutez `./build/sk_recomp`).

#### Mode ligne de commande (CLI)
```bash
./build/sk_setup --game-dir /chemin/vers/dump_dechiffre --cli
```

---

## Contrôles & Menu système en jeu

- **Menu système (C++/OpenGL pur, manette & clavier)** : `F1` / `Home` au clavier, ou `L + R + Start` / `L3 + R3` / `Guide` à la manette.
  - Résolution interne 3D (`1×` à `4×` / jusqu'à 4K)
  - Résolution de fenêtre & Plein écran (`F11`)
  - Framerate cible (`30 / 60 / 120 / Illimité`, ou `F5`) & VSync
  - Overlay **Performances (FPS)** en jeu
  - Gestionnaire de **mods PS Vita (`rePatch`)** : placez vos dossiers de mods dans `mods/<NomDuMod>/` (format `rePatch/<TitleID>/...` ou dossiers `tpk/`/`sound/`/`Movie/` directs) puis activez/désactivez-les directement depuis le menu en jeu (sans jamais modifier les fichiers originaux).
  - Gestionnaire de sauvegardes (créer, restaurer, supprimer un backup, réinitialiser `savedata/`)
- **Manette** : support SDL2 GameController natif.
- **Clavier (AZERTY)** : `Z/Q/S/D` (stick gauche), Flèches (D-Pad), `K` (Croix), `L` (Rond), `J` (Carré), `I` (Triangle), `A/E` (L/R), `Entrée` (Start), `Échap/Tab` (Select).
