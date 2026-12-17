#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -lt 3 ]; then
  echo "Usage: $0 <path-to-obs-zeroshader.plugin> <version> <output.pkg>" >&2
  exit 1
fi

PLUGIN_BUNDLE="$1"
VERSION="$2"
OUT_PKG="$3"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

PKG_ROOT="${WORK_DIR}/root/Library/Application Support/obs-studio/plugins"
mkdir -p "${PKG_ROOT}" "${WORK_DIR}/comp"
cp -R "${PLUGIN_BUNDLE}" "${PKG_ROOT}/obs-zeroshader.plugin"

# Disable bundle relocation so macOS Installer always writes into ~/Library/Application Support/obs-studio/plugins.
/usr/bin/pkgbuild --analyze --root "${WORK_DIR}/root" "${WORK_DIR}/components.plist"
/usr/bin/plutil -replace 0.BundleIsRelocatable -bool false "${WORK_DIR}/components.plist"

/usr/bin/pkgbuild \
  --identifier "com.mellowmarshall.obs-zeroshader" \
  --version "${VERSION}" \
  --root "${WORK_DIR}/root" \
  --component-plist "${WORK_DIR}/components.plist" \
  "${WORK_DIR}/comp/obs-zeroshader-component.pkg"

python3 - "${SCRIPT_DIR}/distribution.xml.in" "${WORK_DIR}/distribution.xml" "${VERSION}" <<'PY'
import pathlib, sys
src, dst, ver = sys.argv[1:4]
text = pathlib.Path(src).read_text(encoding="utf-8").replace("@VERSION@", ver)
pathlib.Path(dst).write_text(text, encoding="utf-8")
PY

/usr/bin/productbuild \
  --distribution "${WORK_DIR}/distribution.xml" \
  --package-path "${WORK_DIR}/comp" \
  "${OUT_PKG}"

echo "[zeroshader] Built macOS GUI installer -> ${OUT_PKG}"
