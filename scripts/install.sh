#!/usr/bin/env bash
set -euo pipefail

# ZeroShader 1-line installer for Linux & macOS.
# Installs:
#   1. `zeroshader` CLI + bundled 102 KB .h264 neural models -> ~/.local/bin & ~/.local/share/zeroshader/models
#   2. `obs-zeroshader` native OBS Studio filter plugin (when present in release archive) -> user OBS plugins dir
#   3. `zeroshader-mcp` MCP server -> ~/.local/bin/zeroshader-mcp (via uv/pip)

REPO="${ZEROSHADER_REPO:-mellowmarshall/zeroshader}"
PREFIX="${ZEROSHADER_PREFIX:-$HOME/.local}"
OS="$(uname -s)"
ARCH="$(uname -m)"

case "$OS" in
  Linux)  OS_TAG="linux" ;;
  Darwin) OS_TAG="macos" ;;
  *) echo "Unsupported OS: $OS (use install.ps1 on Windows)" >&2; exit 1 ;;
esac

case "$ARCH" in
  x86_64|amd64) ARCH_TAG="x86_64" ;;
  arm64|aarch64) ARCH_TAG="arm64" ;;
  *) echo "Unsupported arch: $ARCH" >&2; exit 1 ;;
esac

ASSET="zeroshader-${OS_TAG}-${ARCH_TAG}.tar.gz"
URL="https://github.com/${REPO}/releases/latest/download/${ASSET}"
WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT
OBS_INSTALLED=0

echo "[zeroshader] Installing for ${OS_TAG}-${ARCH_TAG} into ${PREFIX}..."
mkdir -p "${PREFIX}/bin" "${PREFIX}/share/zeroshader/models"

if curl -fsSL "$URL" -o "${WORK_DIR}/${ASSET}" 2>/dev/null; then
  tar -xzf "${WORK_DIR}/${ASSET}" -C "${WORK_DIR}"
  install -m 755 "${WORK_DIR}/bin/zeroshader" "${PREFIX}/bin/zeroshader"
  cp "${WORK_DIR}/models/"*.h264 "${PREFIX}/share/zeroshader/models/"

  if [ "$OS_TAG" = "linux" ] && [ -f "${WORK_DIR}/obs-plugin/obs-zeroshader.so" ]; then
    OBS_DIR="${HOME}/.config/obs-studio/plugins/obs-zeroshader"
    mkdir -p "${OBS_DIR}/bin/64bit" "${OBS_DIR}/data/models"
    install -m 755 "${WORK_DIR}/obs-plugin/obs-zeroshader.so" "${OBS_DIR}/bin/64bit/obs-zeroshader.so"
    cp "${WORK_DIR}/models/"*.h264 "${OBS_DIR}/data/models/"
    OBS_INSTALLED=1
    echo "[zeroshader] Installed OBS Studio plugin -> ${OBS_DIR}"
    if [ -d "${HOME}/.var/app/com.obsproject.Studio/config/obs-studio" ]; then
      echo "[zeroshader] Note: Flatpak OBS uses its own FFmpeg ABI; build obs-zeroshader against the Flatpak SDK or use native OBS."
    fi
  elif [ "$OS_TAG" = "macos" ] && [ -d "${WORK_DIR}/obs-plugin/obs-zeroshader.plugin" ]; then
    OBS_PLUGINS_DIR="${HOME}/Library/Application Support/obs-studio/plugins"
    mkdir -p "${OBS_PLUGINS_DIR}"
    rm -rf "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
    cp -R "${WORK_DIR}/obs-plugin/obs-zeroshader.plugin" "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
    xattr -dr com.apple.quarantine "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin" 2>/dev/null || true
    OBS_INSTALLED=1
    echo "[zeroshader] Installed OBS Studio plugin -> ${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
  fi
else
  echo "[zeroshader] Prebuilt release asset not found for ${OS_TAG}-${ARCH_TAG}; building CLI from source..."
  command -v cmake >/dev/null || { echo "cmake is required to build from source" >&2; exit 1; }
  git clone --depth 1 "https://github.com/${REPO}.git" "${WORK_DIR}/src"
  cmake -S "${WORK_DIR}/src" -B "${WORK_DIR}/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${PREFIX}"
  cmake --build "${WORK_DIR}/build" --parallel
  cmake --install "${WORK_DIR}/build"
fi

if command -v uv >/dev/null 2>&1; then
  uv tool install --force "git+https://github.com/${REPO}.git#subdirectory=mcp" || true
elif command -v python3 >/dev/null 2>&1; then
  python3 -m pip install --user --upgrade "git+https://github.com/${REPO}.git#subdirectory=mcp" || true
fi

if [ "$OBS_INSTALLED" -eq 1 ]; then
  OBS_STATUS="Installed (restart OBS -> Source Filters -> + -> ZeroShader H.264 CV)"
else
  OBS_STATUS="Not installed by this run (grab the GUI installer from https://github.com/${REPO}/releases/latest)"
fi

cat <<EOF

[zeroshader] Installation complete!
  CLI:        ${PREFIX}/bin/zeroshader
  Models:     ${PREFIX}/share/zeroshader/models/
  OBS Plugin: ${OBS_STATUS}

Quick MCP config (Claude Desktop / Cursor):
{
  "mcpServers": {
    "zeroshader": {
      "command": "zeroshader-mcp"
    }
  }
}
EOF
