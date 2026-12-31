#pragma once
// What the microphone's driver (driver.cpp) and whoever uses it have to agree
// on (docs/microphone.md, 4). Fixed: applications and macOS remember the
// microphone by its UID.

#define RDM_MICROPHONE_BUNDLE_ID "org.rdmachine.microphone"
// The device the server puts the sound into. Hidden: found by this UID only.
#define RDM_MICROPHONE_FEED_UID "org.rdmachine.microphone.feed"
// The microphone applications see, there while somebody feeds it.
#define RDM_MICROPHONE_DEVICE_UID "org.rdmachine.microphone.device"
#define RDM_MICROPHONE_RATE 48000  // mono, 32-bit float

// The driver's own version: goes up only when the driver changes, because
// putting in another one takes a restart of macOS's sound service
// (packaging/macos/make-microphone-driver.sh reads it from this line).
#define RDM_MICROPHONE_DRIVER_VERSION "1"
