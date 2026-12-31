#!/usr/bin/env bash
# SdFat must use software SPI in every translation unit.
# D11 is a button, so the SD module is not on the hardware SPI pins.
set -euo pipefail

candidates=(
  "${ARDUINO_LIBRARIES:-}"
  "$HOME/Arduino/libraries"
  "$HOME/Documents/Arduino/libraries"
  "$HOME/arduino/libraries"
)

config=""
for dir in "${candidates[@]}"; do
  if [[ -n "$dir" && -f "$dir/SdFat/src/SdFatConfig.h" ]]; then
    config="$dir/SdFat/src/SdFatConfig.h"
    break
  fi
done

if [[ -z "$config" ]]; then
  echo "SdFatConfig.h not found. Install the SdFat library first." >&2
  exit 1
fi

if grep -q '^#define SPI_DRIVER_SELECT 2$' "$config"; then
  echo "Already enabled: $config"
  exit 0
fi

if grep -q '^#define SPI_DRIVER_SELECT 0$' "$config"; then
  sed -i 's/^#define SPI_DRIVER_SELECT 0$/#define SPI_DRIVER_SELECT 2/' "$config"
  echo "Enabled software SPI in $config"
  exit 0
fi

echo "Could not find the default SPI_DRIVER_SELECT line in $config" >&2
echo "Set SPI_DRIVER_SELECT to 2 in that file." >&2
exit 1
