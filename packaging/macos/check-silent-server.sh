#!/bin/sh
# Refuses a program for the server that could make a sound, or change how loud
# this Mac is (docs/microphone.md, 1.1, M1 to M3):
#
#   check-silent-server.sh BINARY STARTS
#
# Of macOS's sound functions it may refer to the ones listed here and to no
# other: all of them read, convert, or belong to the capture. The one that
# sets things (AudioObjectSetPropertyData) is not among them, so no volume, no
# mute and no default device can change.
#
# AudioDeviceStart is, as the capture needs it, and on a speaker it would
# play. So the places that call it are counted, in the program itself, and
# there have to be exactly STARTS. In rdmachine-server two: the capture
# (rdaccel's platform/mac/audio_tap.mm, a device with no hardware in it) and the
# microphone's own hidden device (StartOurs, microphone/devices.cpp).
set -eu
binary=${1:?usage: check-silent-server.sh BINARY STARTS}
starts=${2:?usage: check-silent-server.sh BINARY STARTS}
allowed='AudioConverterDispose AudioConverterFillComplexBuffer AudioConverterNew AudioConverterReset AudioConverterSetProperty
AudioDeviceCreateIOProcID AudioDeviceDestroyIOProcID AudioDeviceStart AudioDeviceStop
AudioHardwareCreateAggregateDevice AudioHardwareCreateProcessTap AudioHardwareDestroyAggregateDevice AudioHardwareDestroyProcessTap
AudioObjectAddPropertyListenerBlock AudioObjectRemovePropertyListenerBlock
AudioObjectGetPropertyData AudioObjectGetPropertyDataSize'
# What belongs to sound: AudioToolbox and CoreAudio (Audio…, AU…, ExtAudio…,
# Music…), AppKit's and the old calls, and every class of AVFoundation's.
sound='^(Audio|AU[A-Z]|ExtAudio|Music|MIDI|CAShow|NSBeep|SysBeep|AlertSound|NewSpeech|Speak|MTAudio|AV)|^OBJC_CLASS_\$_(AV|AU|NSSound|NSSpeech|MP[A-Z]|SCNAudio|SKAudio|PHASE)'
archs=$(lipo -archs "$binary")
bad=0
for arch in $archs; do
  for symbol in $(nm -u -arch "$arch" "$binary" | sed 's/^ *_//' | grep -E "$sound" || true); do
    # shellcheck disable=SC2086
    if ! printf '%s\n' $allowed | grep -qxF -- "$symbol"; then
      echo "check-silent-server: $(basename "$binary") ($arch) refers to $symbol, which is not allowed" >&2
      bad=1
    fi
  done
  n=$(otool -arch "$arch" -tV "$binary" | grep -c 'symbol stub for: _AudioDeviceStart$' || true)
  if [ "$n" != "$starts" ]; then
    echo "check-silent-server: $(basename "$binary") ($arch) starts sound devices in $n places, not $starts" >&2
    bad=1
  fi
done
[ "$bad" = 0 ] || exit 1
echo "$(basename "$binary") ($archs): cannot play a sound or change a volume; starts sound devices in $starts places, none a speaker"
