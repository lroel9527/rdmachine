#!/bin/bash
# Makes "RDMachine Microphone.driver", the signed plug-in for
# /Library/Audio/Plug-Ins/HAL (docs/microphone.md, 4 and 11):
#
#   make-microphone-driver.sh BIN_DIR OUT_DIR [IDENTITY]
#
#   BIN_DIR   the build's bin/, with rdmachine-microphone
#   IDENTITY  code signing identity (default: "rdmachine Local Signing");
#             KEYCHAIN in the environment: the keychain it is in
#
# Refuses a driver that could make a sound (check-microphone-driver.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
bin=${1:?usage: make-microphone-driver.sh BIN_DIR OUT_DIR [IDENTITY]}
out=${2:?usage: make-microphone-driver.sh BIN_DIR OUT_DIR [IDENTITY]}
identity=${3:-rdmachine Local Signing}

version=$(sed -n 's/^#define RDM_MICROPHONE_DRIVER_VERSION "\([0-9.]*\)".*/\1/p' "$root/microphone/microphone_ids.h")
min_macos=$(sed -n 's/.*set(CMAKE_OSX_DEPLOYMENT_TARGET "\([0-9.]*\)".*/\1/p' "$root/CMakeLists.txt")
[ -n "$version" ] && [ -n "$min_macos" ] || { echo "make-microphone-driver: no version found" >&2; exit 1; }

"$here/check-microphone-driver.sh" "$bin/rdmachine-microphone"
driver="$out/RDMachine Microphone.driver"
rm -rf "$driver"
mkdir -p "$driver/Contents/MacOS"
ditto --norsrc --noextattr --noqtn "$bin/rdmachine-microphone" "$driver/Contents/MacOS/RDMachineMicrophone"
strip -x "$driver/Contents/MacOS/RDMachineMicrophone"
sed -e "s/@VERSION@/$version/" -e "s/@MIN_MACOS@/$min_macos/" "$here/microphone-Info.plist.in" >"$driver/Contents/Info.plist"
plutil -lint -s "$driver/Contents/Info.plist"
codesign --force --sign "$identity" --timestamp=none ${KEYCHAIN:+--keychain "$KEYCHAIN"} "$driver"
codesign --verify --strict "$driver"
echo "$driver (version $version, $(lipo -archs "$driver/Contents/MacOS/RDMachineMicrophone"))"
