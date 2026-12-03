#!/usr/bin/env bash
# Builds WLED (the tag in wled/WLED_VERSION) with the xfw_return usermod. Output: build/wled.bin
set -euo pipefail
cd "$(dirname "$0")"
TAG=$(tr -d '[:space:]' < wled/WLED_VERSION)
PIO=${PIO:-pio}
if [ ! -d .wled-src ] || [ "$(git -C .wled-src describe --tags 2>/dev/null)" != "$TAG" ]; then
  rm -rf .wled-src
  git clone -q --depth 1 --branch "$TAG" https://github.com/wled/WLED.git .wled-src
fi
rm -rf .wled-src/usermods/xfw_return
cp -R wled/usermods/xfw_return .wled-src/usermods/
cp wled/platformio_override.ini .wled-src/
(cd .wled-src && npm ci --silent && "$PIO" run -e xfw)
mkdir -p build
cp .wled-src/.pio/build/xfw/firmware.bin build/wled.bin
ls -l build/wled.bin
