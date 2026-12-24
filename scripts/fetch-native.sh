#!/usr/bin/env bash
# Download & SHA-256-verify prebuilt BJs native libraries (boxc_native + bquickjs_shim + Tier 1/2 headers)
# from GitHub Releases into boxc/native/target/release/ and bquickjs/native/out/.
# Usage: ./scripts/fetch-native.sh [TAG]   (default: v0.1.3)
set -euo pipefail

TAG="${1:-${BJS_NATIVE_TAG:-v0.1.3}}"
REPO="${BJS_REPO:-six-tech/BJs}"
cd "$(dirname "$0")/.."

case "$(uname -sm)" in
  "Linux x86_64")  TARGET="linux-x86_64" ;;
  "Linux aarch64") TARGET="linux-arm64" ;;
  "Darwin arm64")  TARGET="macos-arm64" ;;
  *)
    echo "Unsupported host for prebuilt fetch: $(uname -sm)" >&2
    exit 1
    ;;
esac

ARCHIVE="bjs-native-${TAG}-${TARGET}.tar.gz"
BASE="https://github.com/${REPO}/releases/download/${TAG}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

curl -fsSL "${BASE}/${ARCHIVE}" -o "${TMP}/${ARCHIVE}"
curl -fsSL "${BASE}/SHA256SUMS.txt" -o "${TMP}/SHA256SUMS.txt"
(
  cd "${TMP}"
  grep "  ${ARCHIVE}\$" SHA256SUMS.txt > archive.sha256
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum -c archive.sha256
  else
    shasum -a 256 -c archive.sha256
  fi
)

mkdir -p "${TMP}/extract" "boxc/native/target/release" "bquickjs/native/out"
tar -xzf "${TMP}/${ARCHIVE}" -C "${TMP}/extract"
cp -f "${TMP}/extract/boxc/"* "boxc/native/target/release/"
if [ -d "${TMP}/extract/bquickjs" ]; then
  cp -f "${TMP}/extract/bquickjs/"* "bquickjs/native/out/"
fi
echo "Installed verified BJs native artifacts (${TAG}, ${TARGET})."
