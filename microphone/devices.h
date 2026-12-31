#pragma once
// The driver's two devices as macOS's sound service shows them
// (docs/microphone.md, 1.1, M3). Reading only, but for StartOurs, the one
// function that starts a device for whoever feeds the microphone: it starts
// nothing but these two, so nothing that goes in can come out of a speaker.
#include <CoreAudio/CoreAudio.h>
#include <sys/types.h>

#include <string>
#include <vector>

namespace rdm::microphone {

enum class Device { kFeed, kMicrophone };

// kAudioObjectUnknown: not there (no driver, or, for the microphone, nobody
// feeds it).
AudioObjectID Find(Device which);

// Whether `id` is what it is taken for: its UID, a virtual device, the one
// direction it has, and the feed hidden (macOS never makes a hidden device
// anybody's default). False with *why.
bool IsOurs(AudioObjectID id, Device which, std::string* why);

// Whether some process records from the microphone. (Feeding it is no
// recording.) Listeners are told of it by kAudioDevicePropertyDeviceIsRunningSomewhere.
bool IsRecorded(AudioObjectID microphone);

// The processes that do. They follow IsRecorded some hundredths of a second later.
struct Recorder {
  pid_t pid = 0;
  std::string bundle_id;  // may be empty
};
std::vector<Recorder> Recorders(AudioObjectID microphone);

// Finds the device, makes sure of it and starts `proc` on it. There is no
// other device to fall back to: kAudioObjectUnknown with *why instead.
AudioObjectID StartOurs(Device which, AudioDeviceIOProc proc, void* user, AudioDeviceIOProcID* started, std::string* why);
void StopOurs(AudioObjectID id, AudioDeviceIOProcID started);

}  // namespace rdm::microphone
