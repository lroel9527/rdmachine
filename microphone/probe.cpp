// rdmachine-microphone-probe: looks at the microphone's driver from outside
// (docs/microphone.md, 1.2 and 12).
//
//   quiet [--silent]  is any process playing? With --silent also: is the
//                     speaker at volume 0 or muted? Exit 0 = yes, all quiet.
//                     What has to hold before the sound service is restarted.
//   session           exit 1 while RDMachine Server keeps this Mac's programs
//                     silent for a remote session (its capture runs).
//   status            whether macOS has loaded the driver, and its devices.
//                     Exit 0 = loaded.
//   feed [SECONDS]    feeds the microphone with a computed tone and says what
//                     macOS makes of it: the microphone comes and goes, and
//                     whether somebody records from it.
//
// quiet, session and status only read. feed starts the driver's own hidden device and
// cannot start another (StartOurs, devices.h). It never sets anything and
// opens no speaker.
#include <AudioToolbox/AudioHardwareService.h>
#include <CoreAudio/CoreAudio.h>
#include <mach/mach_time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "devices.h"
#include "microphone_ids.h"
#include "tests/tone.h"

using rdm::microphone::Device;
using rdm::microphone::Find;
using rdm::microphone::IsOurs;
using rdm::microphone::StartOurs;
using rdm::microphone::StopOurs;
using rdm::microphone::Tone;

namespace {

using Clock = std::chrono::steady_clock;

template <class T>
bool Read(AudioObjectID id, AudioObjectPropertySelector what, T* v, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  const AudioObjectPropertyAddress a{what, scope, kAudioObjectPropertyElementMain};
  UInt32 size = sizeof(T);
  return AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, v) == noErr;
}
std::vector<AudioObjectID> ReadList(AudioObjectID id, AudioObjectPropertySelector what, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  const AudioObjectPropertyAddress a{what, scope, kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(id, &a, 0, nullptr, &size) != noErr) return {};
  std::vector<AudioObjectID> v(size / sizeof(AudioObjectID));
  if (AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, v.data()) != noErr) return {};
  v.resize(size / sizeof(AudioObjectID));
  return v;
}
std::string ReadText(AudioObjectID id, AudioObjectPropertySelector what) {
  CFStringRef s = nullptr;
  char b[256] = {};
  if (Read(id, what, &s) && s) {
    CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8);
    CFRelease(s);
  }
  return b;
}
std::string DefaultInput() {
  AudioObjectID id = kAudioObjectUnknown;
  Read(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice, &id);
  return id == kAudioObjectUnknown ? "none" : ReadText(id, kAudioObjectPropertyName);
}
// The applications that record from the microphone now.
std::string Recorders() {
  const AudioObjectID mic = Find(Device::kMicrophone);
  std::string who;
  for (AudioObjectID p : ReadList(kAudioObjectSystemObject, kAudioHardwarePropertyProcessObjectList)) {
    UInt32 on = 0;
    if (!Read(p, kAudioProcessPropertyIsRunningInput, &on) || !on) continue;
    for (AudioObjectID d : ReadList(p, kAudioProcessPropertyDevices, kAudioObjectPropertyScopeInput)) {
      if (d == mic) who += (who.empty() ? "" : ", ") + ReadText(p, kAudioProcessPropertyBundleID);
    }
  }
  return who;
}
bool Listed(AudioObjectID id) {
  for (AudioObjectID d : ReadList(kAudioObjectSystemObject, kAudioHardwarePropertyDevices)) {
    if (d == id) return true;
  }
  return false;
}

int Quiet(bool silent) {
  const AudioObjectID feed = Find(Device::kFeed);
  int playing = 0;
  for (AudioObjectID p : ReadList(kAudioObjectSystemObject, kAudioHardwarePropertyProcessObjectList)) {
    UInt32 on = 0;
    if (!Read(p, kAudioProcessPropertyIsRunningOutput, &on) || !on) continue;
    // Whoever only feeds the microphone plays nothing.
    bool elsewhere = false;
    for (AudioObjectID d : ReadList(p, kAudioProcessPropertyDevices, kAudioObjectPropertyScopeOutput)) elsewhere |= d != feed;
    if (!elsewhere) continue;
    ++playing;
    std::printf("playing now: %s\n", ReadText(p, kAudioProcessPropertyBundleID).c_str());
  }
  AudioObjectID out = kAudioObjectUnknown;
  Read(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, &out);
  Float32 volume = -1;
  UInt32 mute = 0;
  const bool has_volume = Read(out, kAudioHardwareServiceDeviceProperty_VirtualMainVolume, &volume, kAudioObjectPropertyScopeOutput);
  const bool has_mute = Read(out, kAudioDevicePropertyMute, &mute, kAudioObjectPropertyScopeOutput);
  const bool still = (has_volume && volume <= 0) || (has_mute && mute);
  std::printf("%d playing; output \"%s\": volume %s, mute %s\n", playing, ReadText(out, kAudioObjectPropertyName).c_str(),
              has_volume ? std::to_string(volume).c_str() : "-", has_mute ? (mute ? "on" : "off") : "-");
  return playing > 0 ? 1 : silent && !still ? 2 : 0;
}

// What another process feeds then arrives as silence; only the server itself
// is left out of that.
int Session() {
  for (AudioObjectID p : ReadList(kAudioObjectSystemObject, kAudioHardwarePropertyProcessObjectList)) {
    UInt32 on = 0;
    if (Read(p, kAudioProcessPropertyIsRunningInput, &on) && on && ReadText(p, kAudioProcessPropertyBundleID) == "org.rdmachine.server") {
      std::printf("a remote session runs: RDMachine Server captures this Mac's sound\n");
      return 1;
    }
  }
  return 0;
}

int Status() {
  const AudioObjectPropertyAddress a{kAudioHardwarePropertyTranslateBundleIDToPlugIn, kAudioObjectPropertyScopeGlobal, 0};
  CFStringRef id = CFSTR(RDM_MICROPHONE_BUNDLE_ID);
  AudioObjectID plugin = kAudioObjectUnknown;
  UInt32 size = sizeof(plugin);
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(id), &id, &size, &plugin);
  if (plugin == kAudioObjectUnknown) {
    std::printf("driver: macOS has not loaded it\n");
    return 1;
  }
  std::printf("driver: loaded (object %u)\n", plugin);
  bool good = true;
  for (Device which : {Device::kFeed, Device::kMicrophone}) {
    const AudioObjectID d = Find(which);
    const char* name = which == Device::kFeed ? "feed" : "microphone";
    if (d == kAudioObjectUnknown) {
      std::printf("%s: not there%s\n", name, which == Device::kFeed ? "" : " (nobody feeds it)");
      good &= which != Device::kFeed;
      continue;
    }
    std::string why;
    const bool ours = IsOurs(d, which, &why);
    UInt32 running = 9;
    Read(d, kAudioDevicePropertyDeviceIsRunningSomewhere, &running);
    std::printf("%s: \"%s\" (object %u), %s, %s the list of devices, running anywhere: %u\n", name,
                ReadText(d, kAudioObjectPropertyName).c_str(), d, ours ? "as it should be" : why.c_str(),
                Listed(d) ? "in" : "not in", running);
    good &= ours && Listed(d) == (which == Device::kMicrophone);
  }
  std::printf("default input: %s\n", DefaultInput().c_str());
  return good ? 0 : 1;
}

struct Feeding {
  std::atomic<uint64_t> cycles{0};
};
OSStatus FeedProc(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*, const AudioTimeStamp*, AudioBufferList* out,
                  const AudioTimeStamp* when, void* user) {
  auto& b = out->mBuffers[0];
  auto* p = static_cast<float*>(b.mData);
  for (UInt32 i = 0; i < b.mDataByteSize / sizeof(float); ++i) p[i] = Tone(when->mSampleTime + i);
  ++static_cast<Feeding*>(user)->cycles;
  return noErr;
}

// Polls every few ms, up to 3 s; how long it took, or -1.
template <class F>
int Until(F done) {
  const auto start = Clock::now();
  while (Clock::now() - start < std::chrono::seconds(3)) {
    if (done()) return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return -1;
}

int Feed(double seconds) {
  std::printf("default input before: %s\n", DefaultInput().c_str());
  Feeding feeding;
  AudioDeviceIOProcID proc = nullptr;
  std::string why;
  const AudioObjectID feed = StartOurs(Device::kFeed, FeedProc, &feeding, &proc, &why);
  if (feed == kAudioObjectUnknown) {
    std::printf("the feed: %s\n", why.c_str());
    return 1;
  }
  const int came = Until([] { const AudioObjectID m = Find(Device::kMicrophone); return m != kAudioObjectUnknown && Listed(m); });
  const int first = Until([&] { return feeding.cycles > 0; });
  std::printf("feeding; the microphone came after %d ms, the first cycle after %d ms\n", came, first);
  const bool ours = IsOurs(Find(Device::kMicrophone), Device::kMicrophone, &why);
  std::printf("the microphone is %s\n", ours ? "as it should be" : why.c_str());
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  std::printf("default input now: %s\n", DefaultInput().c_str());
  UInt32 recorded = 9;
  const auto begun = Clock::now();
  const auto until = Clock::now() + std::chrono::milliseconds(static_cast<int>(seconds * 1000));
  while (Clock::now() < until) {
    UInt32 r = 9;
    Read(Find(Device::kMicrophone), kAudioDevicePropertyDeviceIsRunningSomewhere, &r);
    if (r != recorded) {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));  // the list of processes follows
      std::printf("after %.2f s: somebody records: %s %s\n", std::chrono::duration<double>(Clock::now() - begun).count(),
                  r == 1 ? "yes," : r == 0 ? "no" : "?", r == 1 ? Recorders().c_str() : "");
    }
    recorded = r;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::printf("%llu cycles in %.1f s\n", static_cast<unsigned long long>(feeding.cycles.load()), seconds);
  StopOurs(feed, proc);
  const int went = Until([] { return Find(Device::kMicrophone) == kAudioObjectUnknown; });
  std::printf("stopped; the microphone went after %d ms; default input: %s\n", went, DefaultInput().c_str());
  return came >= 0 && went >= 0 && ours && feeding.cycles > 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string what = argc > 1 ? argv[1] : "";
  const double seconds = argc > 2 ? std::atof(argv[2]) : 3;
  if (what == "quiet") return Quiet(argc > 2 && std::strcmp(argv[2], "--silent") == 0);
  if (what == "session") return Session();
  if (what == "status") return Status();
  if (what == "feed") return Feed(seconds > 0 ? seconds : 3);
  std::fprintf(stderr, "usage: rdmachine-microphone-probe quiet [--silent] | session | status  | feed [SECONDS]\n");
  return 64;
}
