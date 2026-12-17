#!/usr/bin/env bash
set -euo pipefail

# ZeroShader 1-line installer for Linux & macOS.
# Installs:
#   1. `zeroshader` CLI + bundled 102 KB .h264 neural models -> ~/.local/bin & ~/.local/share/zeroshader/models
#   2. `obs-zeroshader` native OBS Studio filter plugin -> user OBS plugins dir (and Flatpak OBS on Linux)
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
TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

echo "[zeroshader] Installing for ${OS_TAG}-${ARCH_TAG} into ${PREFIX}..."
mkdir -p "${PREFIX}/bin" "${PREFIX}/share/zeroshader/models"

if curl -fsSL "$URL" -o "${TMPDIR}/${ASSET}" 2>/dev/null; then
  tar -xzf "${TMPDIR}/${ASSET}" -C "${TMPDIR}"
  install -m 755 "${TMPDIR}/bin/zeroshader" "${PREFIX}/bin/zeroshader"
  cp "${TMPDIR}/models/"*.h264 "${PREFIX}/share/zeroshader/models/"

  if [ "$OS_TAG" = "linux" ] && [ -f "${TMPDIR}/obs-plugin/obs-zeroshader.so" ]; then
    install_linux_obs() {
      local target_dir="$1"
      mkdir -p "${target_dir}/bin/64bit" "${target_dir}/data/models"
      install -m 755 "${TMPDIR}/obs-plugin/obs-zeroshader.so" "${target_dir}/bin/64bit/obs-zeroshader.so"
      cp "${TMPDIR}/models/"*.h264 "${target_dir}/data/models/"
      echo "[zeroshader] Installed OBS Studio plugin -> ${target_dir}"
    }
    install_linux_obs "${HOME}/.config/obs-studio/plugins/obs-zeroshader"
    if [ -d "${HOME}/.var/app/com.obsproject.Studio/config/obs-studio" ]; then
      install_linux_obs "${HOME}/.var/app/com.obsproject.Studio/config/obs-studio/plugins/obs-zeroshader"
    fi
  elif [ "$OS_TAG" = "macos" ] && [ -d "${TMPDIR}/obs-plugin/obs-zeroshader.plugin" ]; then
    OBS_PLUGINS_DIR="${HOME}/Library/Application Support/obs-studio/plugins"
    mkdir -p "${OBS_PLUGINS_DIR}"
    rm -rf "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
    cp -R "${TMPDIR}/obs-plugin/obs-zeroshader.plugin" "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
    xattr -dr com.apple.quarantine "${OBS_PLUGINS_DIR}/obs-zeroshader.plugin" 2>/dev/null || true
    echo "[zeroshader] Installed OBS Studio plugin -> ${OBS_PLUGINS_DIR}/obs-zeroshader.plugin"
  fi
else
  echo "[zeroshader] Prebuilt release asset not found; building from source..."
  command -v cmake >/dev/null || { echo "cmake is required to build from source" >&2; exit 1; }
  git clone --depth 1 "https://github.com/${REPO}.git" "${TMPDIR}/src"
  cmake -S "${TMPDIR}/src" -B "${TMPDIR}/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${PREFIX}"
  cmake --build "${TMPDIR}/build" --parallel
  cmake --install "${TMPDIR}/build"
fi

if command -v uv >/dev/null 2>&1; then
  uv tool install --force "git+https://github.com/${REPO}.git#subdirectory=mcp" || true
elif command -v python3 >/dev/null 2>&1; then
  python3 -m pip install --user --upgrade "git+https://github.com/${REPO}.git#subdirectory=mcp" || true
fi

cat <<EOF

[zeroshader] Installation complete!
  CLI:        ${PREFIX}/bin/zeroshader
  Models:     ${PREFIX}/share/zeroshader/models/
  OBS Plugin: Restart OBS -> right-click Camera/Media Source -> Filters -> + -> ZeroShader H.264 CV

Quick MCP config (Claude Desktop / Cursor):
{
  "mcpServers": {
    "zeroshader": {
      "command": "zeroshader-mcp"
    }
  }
}
EOF
