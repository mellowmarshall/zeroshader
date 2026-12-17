#!/usr/bin/env bash
set -euo pipefail
umask 022

if [ "$#" -lt 4 ]; then
  echo "Usage: $0 <path-to-obs-zeroshader.so> <models-dir> <version> <output.deb>" >&2
  exit 1
fi

PLUGIN_SO="$1"
MODELS_DIR="$2"
VERSION="$3"
OUT_DEB="$4"

ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
case "$ARCH" in
  amd64) MULTIARCH="x86_64-linux-gnu" ;;
  arm64) MULTIARCH="aarch64-linux-gnu" ;;
  *) MULTIARCH="${ARCH}-linux-gnu" ;;
esac

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

PKG_DIR="${WORK_DIR}/pkg"
mkdir -p \
  "${PKG_DIR}/DEBIAN" \
  "${PKG_DIR}/usr/lib/${MULTIARCH}/obs-plugins" \
  "${PKG_DIR}/usr/share/obs/obs-plugins/obs-zeroshader/models"

install -m 755 "${PLUGIN_SO}" "${PKG_DIR}/usr/lib/${MULTIARCH}/obs-plugins/obs-zeroshader.so"
install -m 644 "${MODELS_DIR}/partface_v4.h264" "${PKG_DIR}/usr/share/obs/obs-plugins/obs-zeroshader/models/"
install -m 644 "${MODELS_DIR}/triplane_v3.h264" "${PKG_DIR}/usr/share/obs/obs-plugins/obs-zeroshader/models/"

INSTALLED_KB="$(du -sk "${PKG_DIR}/usr" | awk '{print $1}')"

cat > "${PKG_DIR}/DEBIAN/control" <<EOF
Package: obs-zeroshader
Version: ${VERSION}
Section: video
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_KB}
Depends: obs-studio | libobs0 | libobs0t64
Maintainer: ZeroShader <https://github.com/mellowmarshall/zeroshader>
Homepage: https://github.com/mellowmarshall/zeroshader
Description: ZeroShader H.264 CV filter plugin for OBS Studio
 Runs real-time face detection (auto-frame, privacy blur, boxes) and motion
 detection on idle hardware H.264 video decoder silicon with 0% GPU shaders.
EOF

dpkg-deb --root-owner-group --build "${PKG_DIR}" "${OUT_DEB}"
dpkg-deb --info "${OUT_DEB}"
dpkg-deb --contents "${OUT_DEB}"
