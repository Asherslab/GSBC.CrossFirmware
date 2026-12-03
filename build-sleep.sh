#!/usr/bin/env bash
# Builds the sleep firmware. Output: build/sleep.bin. FW_VERSION in the environment sets its version.
set -euo pipefail
cd "$(dirname "$0")"
PIO=${PIO:-pio}
(cd sleep && "$PIO" run)
mkdir -p build
cp sleep/.pio/build/sleep/firmware.bin build/sleep.bin
ls -l build/sleep.bin
