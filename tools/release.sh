#!/bin/sh
# Builds the firmware and publishes it to docs/ (served by GitHub Pages):
#   docs/firmware.bin       app image, installed over the air
#   docs/version.json       what boards check once a day
#   docs/bootloader.bin, partitions.bin, boot_app0.bin + manifest.json
#                           everything else the USB web installer (docs/index.html) needs
# Usage: bump FW_VERSION in departure_board.ino, run tools/release.sh, then commit and push.
set -eu
cd "$(dirname "$0")/.."

CLI=${ARDUINO_CLI:-"/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli"}
FQBN=esp32:esp32:XIAO_ESP32S3_Plus
SKETCH=departure_board

VERSION=$(sed -n 's/^const int *FW_VERSION *= *\([0-9][0-9]*\);.*/\1/p' "$SKETCH/$SKETCH.ino")
[ -n "$VERSION" ] || { echo "FW_VERSION not found in $SKETCH/$SKETCH.ino"; exit 1; }
PUBLISHED=$(sed -n 's/.*"version": *\([0-9][0-9]*\).*/\1/p' docs/version.json 2>/dev/null || true)
if [ -n "$PUBLISHED" ] && [ "$VERSION" -le "$PUBLISHED" ]; then
  echo "FW_VERSION is $VERSION but v$PUBLISHED is already published; bump it first."
  exit 1
fi
[ -f "$SKETCH/secrets.h" ] || echo "warning: $SKETCH/secrets.h missing, building without TfL key and heartbeat"

# Rewrite build paths embedded by assert()/__FILE__ so the public binary doesn't contain $HOME.
STRIP="-ffile-prefix-map=$HOME=~"
rm -rf build
"$CLI" compile --clean --fqbn "$FQBN" --output-dir build \
  --build-property "compiler.c.extra_flags=$STRIP" \
  --build-property "compiler.cpp.extra_flags=$STRIP" \
  "$SKETCH"

cp "build/$SKETCH.ino.bin" docs/firmware.bin
cp "build/$SKETCH.ino.bootloader.bin" docs/bootloader.bin
cp "build/$SKETCH.ino.partitions.bin" docs/partitions.bin
PLATFORM=$("$CLI" compile --fqbn "$FQBN" --show-properties "$SKETCH" | sed -n 's/^runtime.platform.path=//p')
cp "$PLATFORM/tools/partitions/boot_app0.bin" docs/boot_app0.bin
MD5=$(md5 -q docs/firmware.bin)
SIZE=$(stat -f%z docs/firmware.bin)

printf '{"version": %s, "bin": "firmware.bin", "md5": "%s", "size": %s}\n' "$VERSION" "$MD5" "$SIZE" > docs/version.json
cat > docs/manifest.json <<EOF
{
  "name": "Departure board",
  "version": "$VERSION",
  "new_install_prompt_erase": true,
  "builds": [
    { "chipFamily": "ESP32-S3", "parts": [
      { "path": "bootloader.bin", "offset": 0 },
      { "path": "partitions.bin", "offset": 32768 },
      { "path": "boot_app0.bin", "offset": 57344 },
      { "path": "firmware.bin", "offset": 65536 }
    ] }
  ]
}
EOF

echo "Built v$VERSION ($SIZE bytes) into docs/."
echo "Publish: git add -A && git commit -m 'Release v$VERSION' && git push"
echo "Boards install it within a day, or straight away when D1 is pressed."
