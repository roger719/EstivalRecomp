#!/usr/bin/env bash
set -euo pipefail

VERSION="v0.1-alpha"
PKG_NAME="EstivalRecomp-${VERSION}-linux-x86_64"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
DIST_DIR="${ROOT_DIR}/dist"
STAGE_DIR="${DIST_DIR}/${PKG_NAME}"

echo "================================================================="
echo "  Construction de l'installateur GitHub Release : ${PKG_NAME}"
echo "================================================================="

# 1. Ensure clean toolchain binaries are built
if [[ ! -x "${ROOT_DIR}/build/sk_setup" || ! -x "${ROOT_DIR}/build/vita_inspect" || ! -x "${ROOT_DIR}/build/lifter_generator" ]]; then
    echo "[+] Compilation des outils (vita_inspect, lifter_generator, sk_setup)..."
    cmake -S "${ROOT_DIR}" -B "${ROOT_DIR}/build"
    cmake --build "${ROOT_DIR}/build" --target vita_inspect lifter_generator sk_setup -j 1
fi

# 2. Prepare clean staging directory (ZERO proprietary files!)
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/build" "${STAGE_DIR}/tools" "${STAGE_DIR}/src"

cp "${ROOT_DIR}/CMakeLists.txt" "${STAGE_DIR}/"
cp "${ROOT_DIR}/README.md" "${STAGE_DIR}/"
cp -r "${ROOT_DIR}/lifter" "${STAGE_DIR}/"
cp -r "${ROOT_DIR}/runtime" "${STAGE_DIR}/"
cp "${ROOT_DIR}/src/main.cpp" "${STAGE_DIR}/src/"
cp "${ROOT_DIR}/tools/vita_inspect.cpp" "${STAGE_DIR}/tools/"
cp "${ROOT_DIR}/tools/lifter_generator.cpp" "${STAGE_DIR}/tools/"
cp "${ROOT_DIR}/tools/sk_setup.cpp" "${STAGE_DIR}/tools/"
cp "${ROOT_DIR}/tools/nids_db.json" "${STAGE_DIR}/tools/"
cp "${ROOT_DIR}/build/sk_setup" "${STAGE_DIR}/build/"
cp "${ROOT_DIR}/build/vita_inspect" "${STAGE_DIR}/build/"
cp "${ROOT_DIR}/build/lifter_generator" "${STAGE_DIR}/build/"

# 3. Write interactive installer script bundled inside the package
cat > "${STAGE_DIR}/install.sh" << 'INSTALL_EOF'
#!/usr/bin/env bash
set -euo pipefail

INSTALL_DIR="${HOME}/.local/share/EstivalRecomp"
BIN_DIR="${HOME}/.local/bin"
DESKTOP_DIR="${HOME}/.local/share/applications"
LAUNCH_AFTER=1

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix) INSTALL_DIR="$2"; shift 2 ;;
        --no-launch) LAUNCH_AFTER=0; shift ;;
        *) shift ;;
    esac
done

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "================================================================="
echo "  EstivalRecomp (Alpha 0.1) — Installateur Linux x86_64"
echo "================================================================="
echo "  Aucun fichier proprietaire Marvelous/Tamsoft/Sony n'est inclus."
echo "  Dossier d'installation : ${INSTALL_DIR}"
echo ""

# Check required build/runtime tools
MISSING=()
for tool in cmake g++; do
    command -v "$tool" >/dev/null 2>&1 || MISSING+=("$tool")
done
for hdr in "SDL2/SDL.h" "capstone/capstone.h" "libavcodec/avcodec.h" "nlohmann/json.hpp" "zlib.h"; do
    if [[ ! -f "/usr/include/${hdr}" && ! -f "/usr/local/include/${hdr}" ]]; then
        MISSING+=("${hdr}")
    fi
done

if [[ ${#MISSING[@]} -gt 0 ]]; then
    echo "[!] Dependances manquantes detectees : ${MISSING[*]}"
    echo ""
    echo "    Installez-les selon votre distribution :"
    echo "    - Ubuntu/Debian : sudo apt install build-essential cmake libsdl2-dev libgl1-mesa-dev libcapstone-dev zlib1g-dev nlohmann-json3-dev libavcodec-dev libswscale-dev libavutil-dev zenity"
    echo "    - Arch/Manjaro  : sudo pacman -S base-devel cmake sdl2 mesa capstone zlib nlohmann-json ffmpeg zenity"
    echo "    - Fedora        : sudo dnf install gcc-c++ cmake SDL2-devel mesa-libGL-devel capstone-devel zlib-devel json-devel ffmpeg-free-devel zenity"
    echo ""
fi

mkdir -p "${INSTALL_DIR}" "${BIN_DIR}" "${DESKTOP_DIR}"
cp -a "${SRC_DIR}/." "${INSTALL_DIR}/"
rm -f "${INSTALL_DIR}/install.sh"
chmod +x "${INSTALL_DIR}/build/sk_setup" "${INSTALL_DIR}/build/vita_inspect" "${INSTALL_DIR}/build/lifter_generator"

# Rebuild tools natively if system libraries differ (e.g. different glibc/libcapstone)
if ! "${INSTALL_DIR}/build/sk_setup" --help >/dev/null 2>&1; then
    echo "[+] Recompilation locale des outils pour votre systeme..."
    cmake -S "${INSTALL_DIR}" -B "${INSTALL_DIR}/build"
    cmake --build "${INSTALL_DIR}/build" --target vita_inspect lifter_generator sk_setup -j 1
fi

# Create CLI launcher
cat > "${BIN_DIR}/estivalrecomp" << LAUNCH_EOF
#!/usr/bin/env bash
cd "${INSTALL_DIR}"
if [[ "\${1:-}" == "--setup" || ! -x "./build/sk_recomp" ]]; then
    exec ./build/sk_setup "\$@"
else
    exec ./build/sk_recomp "\$@"
fi
LAUNCH_EOF
chmod +x "${BIN_DIR}/estivalrecomp"

# Create Desktop entry
cat > "${DESKTOP_DIR}/estivalrecomp.desktop" << DESK_EOF
[Desktop Entry]
Type=Application
Name=EstivalRecomp (Alpha 0.1)
Comment=Senran Kagura: Estival Versus Static Recompiler
Exec=${BIN_DIR}/estivalrecomp
Path=${INSTALL_DIR}
Terminal=false
Categories=Game;Emulator;
DESK_EOF

echo ""
echo "[+] Installation terminee dans : ${INSTALL_DIR}"
echo "[+] Raccourci cree dans le menu d'applications : EstivalRecomp (Alpha 0.1)"
echo "[+] Commande terminal : ${BIN_DIR}/estivalrecomp (ou --setup pour recompiler)"
echo ""

if [[ "${LAUNCH_AFTER}" -eq 1 && -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]]; then
    echo "[+] Lancement de l'assistant de recompilation (sk_setup)..."
    cd "${INSTALL_DIR}"
    exec ./build/sk_setup
fi
INSTALL_EOF
chmod +x "${STAGE_DIR}/install.sh"

# 4. Create portable .tar.gz archive
TAR_PATH="${DIST_DIR}/${PKG_NAME}.tar.gz"
tar -C "${DIST_DIR}" -czf "${TAR_PATH}" "${PKG_NAME}"
echo "[+] Archive portable creee : ${TAR_PATH}"

# 5. Create single-file self-extracting .run installer
RUN_PATH="${DIST_DIR}/${PKG_NAME}.run"
cat > "${RUN_PATH}" << 'STUB_EOF'
#!/usr/bin/env bash
set -euo pipefail

if [[ "${1:-}" == "--check" ]]; then
    ARCHIVE_LINE=$(awk '/^__ARCHIVE_BELOW__$/ {print NR + 1; exit 0;}' "$0")
    tail -n +"${ARCHIVE_LINE}" "$0" | tar -tzf - >/dev/null
    echo "[OK] Integrite de l'installateur verifiee."
    exit 0
fi

TMP_DIR="$(mktemp -d /tmp/estivalrecomp_install.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

ARCHIVE_LINE=$(awk '/^__ARCHIVE_BELOW__$/ {print NR + 1; exit 0;}' "$0")
echo "[+] Extraction de l'installateur EstivalRecomp..."
tail -n +"${ARCHIVE_LINE}" "$0" | tar -xzf - -C "${TMP_DIR}"

PKG_SUBDIR="$(find "${TMP_DIR}" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
exec bash "${PKG_SUBDIR}/install.sh" "$@"
exit 0
__ARCHIVE_BELOW__
STUB_EOF

cat "${TAR_PATH}" >> "${RUN_PATH}"
chmod +x "${RUN_PATH}"
rm -rf "${STAGE_DIR}"

# 6. Verify integrity & generate SHA256SUMS
"${RUN_PATH}" --check
(cd "${DIST_DIR}" && sha256sum "${PKG_NAME}.run" "${PKG_NAME}.tar.gz" > SHA256SUMS.txt)

echo ""
echo "================================================================="
echo "  Release prete dans dist/ :"
ls -lh "${DIST_DIR}"
echo "================================================================="
