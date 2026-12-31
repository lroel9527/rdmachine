#!/bin/sh
# Refuses a microphone driver that could make a sound (docs/microphone.md,
# 1.1, M4):
#
#   check-microphone-driver.sh BINARY
#
# The driver is a piece of memory with two ends. This is everything it may
# refer to; whatever else turns up, an audio function above all, fails here
# and has to be looked at before it gets onto this list.
set -eu
binary=${1:?usage: check-microphone-driver.sh BINARY}
allowed='CFEqual CFRelease CFRetain CFUUIDCreateFromUUIDBytes CFUUIDGetConstantUUIDWithBytes
__CFConstantStringClassReference kCFAllocatorDefault kCFAllocatorSystemDefault
_NSConcreteGlobalBlock dispatch_async dispatch_queue_create
mach_absolute_time mach_timebase_info os_unfair_lock_lock os_unfair_lock_unlock
memcmp memcpy memset bzero __bzero __stack_chk_fail __stack_chk_guard __udivti3 dyld_stub_binder'
archs=$(lipo -archs "$binary")
bad=0
for arch in $archs; do
  for symbol in $(nm -u -arch "$arch" "$binary" | sed 's/^ *_//'); do
    # shellcheck disable=SC2086
    if ! printf '%s\n' $allowed | grep -qxF -- "$symbol"; then
      echo "check-microphone-driver: $arch refers to $symbol, which is not allowed" >&2
      bad=1
    fi
  done
done
[ "$bad" = 0 ] || exit 1
echo "microphone driver ($archs): refers to nothing that could play a sound"
