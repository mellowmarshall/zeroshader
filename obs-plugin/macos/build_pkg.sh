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

/usr/bin/pkgbuild \
  --identifier "com.mellowmarshall.obs-zeroshader" \
  --version "${VERSION}" \
  --root "${WORK_DIR}/root" \
  "${WORK_DIR}/comp/obs-zeroshader-component.pkg"

sed "s/@VERSION@/${VERSION}/g" "${SCRIPT_DIR}/distribution.xml.in" > "${WORK_DIR}/distribution.xml"

/usr/bin/productbuild \
  --distribution "${WORK_DIR}/distribution.xml" \
  --package-path "${WORK_DIR}/comp" \
  "${OUT_PKG}"

echo "[zeroshader] Built macOS GUI installer -> ${OUT_PKG}"
