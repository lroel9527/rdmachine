#!/bin/bash
# Checks the installed microphone driver from end to end: a computed sound
# goes into the hidden feed and is recorded from "RDMachine 麦克风"
# (docs/microphone.md, 12). Opens no speaker and no real microphone; the first
# time, macOS asks whether "RDMachine 麦克风测试" may use the microphone.
#
# Not while a remote session runs: the server keeps this Mac's programs silent
# then, this one too, and it would record silence. Never get round that by
# making the server leave this program out: its capture starts anew for it, and
# for a moment this Mac is not kept silent (docs/microphone.md, 1.1, M6).
#
#   microphone/tests/listen.sh BIN_DIR [SECONDS]
set -euo pipefail
bin=${1:?usage: listen.sh BIN_DIR [SECONDS]}
seconds=${2:-3}
app="$bin/../RDMachine 麦克风测试.app"
if ! "$bin/rdmachine-microphone-probe" session; then
  echo "listen.sh: not while a remote session runs" >&2
  exit 1
fi
rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
ditto "$bin/rdm_microphone_listen" "$app/Contents/MacOS/listen"
cat >"$app/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.rdmachine.microphone.test</string>
  <key>CFBundleName</key><string>RDMachine 麦克风测试</string>
  <key>CFBundleExecutable</key><string>listen</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSUIElement</key><true/>
  <key>NSMicrophoneUsageDescription</key>
  <string>测试 RDMachine 的虚拟麦克风：录一段程序算出来的声音，逐个样本比较。不保存。</string>
</dict></plist>
P
codesign --force --sign "${IDENTITY:-rdmachine Local Signing}" --timestamp=none "$app" 2>/dev/null
out=$(mktemp)
: >"$out"
# As an application of its own (open), so the permission is its own too.
open -n -W --stdout "$out" "$app" --args "$seconds" &
opened=$!
for _ in $(seq 1 1050); do  # the question first (up to 100 s)
  grep -qE "permission|no answer" "$out" && break
  sleep 0.1
done
if grep -q "permission: given" "$out"; then "$bin/rdmachine-microphone-probe" feed "$(echo "$seconds + 1.5" | bc)"; fi
wait "$opened" || true
cat "$out"
result=1
grep -qE "^[1-9][0-9]* samples right and in their place, 0 wrong" "$out" && result=0
rm -f "$out"
exit "$result"
