#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

if [[ -z "${DEVKITPRO:-}" ]]; then
    if [[ -d "$HOME/.local/devkitpro" ]]; then
        export DEVKITPRO="$HOME/.local/devkitpro"
    elif [[ -d "/opt/devkitpro" ]]; then
        export DEVKITPRO="/opt/devkitpro"
    else
        echo "[-] DEVKITPRO introuvable (~/.local/devkitpro ou /opt/devkitpro)" >&2
        exit 1
    fi
fi

export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$DEVKITPRO/portlibs/switch/bin:$PATH"
mkdir -p build_switch

# Convert Switch icon source into a 256x256 baseline (non-progressive) RGB JPEG required by Horizon OS / hbmenu
ICON_SRC=""
if [[ -f "tools/switch_icon.jpg" ]]; then
    ICON_SRC="tools/switch_icon.jpg"
elif [[ -f "game_data/decrypted/sce_sys/icon0.png" ]]; then
    ICON_SRC="game_data/decrypted/sce_sys/icon0.png"
fi
if [[ -n "$ICON_SRC" ]]; then
    if [[ ! -f "build_switch/switch_icon.jpg" || "$ICON_SRC" -nt "build_switch/switch_icon.jpg" ]]; then
        python3 -c "
from PIL import Image
im = Image.open('$ICON_SRC').convert('RGB')
w, h = im.size
if w != h:
    s = min(w, h)
    im = im.crop(((w - s) // 2, (h - s) // 2, (w + s) // 2, (h + s) // 2))
im = im.resize((256, 256), Image.LANCZOS)
im.save('build_switch/switch_icon.jpg', 'JPEG', quality=92, progressive=False, optimize=False)
" && rm -f build_switch/sk_estival_versus.nro && echo "[+] Icône Switch 256x256 générée depuis $ICON_SRC : build_switch/switch_icon.jpg"
    fi
fi

cmake -S "$ROOT_DIR" -B "$ROOT_DIR/build_switch" \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE=Release

(ulimit -S -v 4194304 && cmake --build "$ROOT_DIR/build_switch" -j 1)

echo ""
echo "[+] Build Nintendo Switch terminé !"
ls -lh "$ROOT_DIR/build_switch/sk_estival_versus.nro"
