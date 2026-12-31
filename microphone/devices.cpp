#include "devices.h"

#include <algorithm>

#include "microphone_ids.h"

namespace rdm::microphone {
namespace {

CFStringRef Uid(Device which) {
  return which == Device::kFeed ? CFSTR(RDM_MICROPHONE_FEED_UID) : CFSTR(RDM_MICROPHONE_DEVICE_UID);
}

AudioObjectPropertyAddress At(AudioObjectPropertySelector what, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return {what, scope, kAudioObjectPropertyElementMain};
}

// `otherwise` when the device does not answer.
UInt32 Number(AudioObjectID id, AudioObjectPropertySelector what, UInt32 otherwise) {
  const auto a = At(what);
  UInt32 v = otherwise, size = sizeof(v);
  return AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, &v) == noErr ? v : otherwise;
}

std::vector<AudioObjectID> List(AudioObjectID id, AudioObjectPropertySelector what, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  const auto a = At(what, scope);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(id, &a, 0, nullptr, &size) != noErr) return {};
  std::vector<AudioObjectID> v(size / sizeof(AudioObjectID));
  if (AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, v.data()) != noErr) return {};
  v.resize(size / sizeof(AudioObjectID));  // fewer by now
  return v;
}

UInt32 Streams(AudioObjectID id, AudioObjectPropertyScope scope) {
  const auto a = At(kAudioDevicePropertyStreams, scope);
  UInt32 size = 0;
  return AudioObjectGetPropertyDataSize(id, &a, 0, nullptr, &size) == noErr ? size / sizeof(AudioObjectID) : 99;
}

}  // namespace

AudioObjectID Find(Device which) {
  const auto a = At(kAudioHardwarePropertyTranslateUIDToDevice);
  CFStringRef uid = Uid(which);
  AudioObjectID id = kAudioObjectUnknown;
  UInt32 size = sizeof(id);
  const OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &size, &id);
  return st == noErr ? id : kAudioObjectUnknown;
}

bool IsOurs(AudioObjectID id, Device which, std::string* why) {
  auto no = [&](const char* what) {
    *why = what;
    return false;
  };
  if (id == kAudioObjectUnknown) return no("it is not there");
  const auto a = At(kAudioDevicePropertyDeviceUID);
  CFStringRef uid = nullptr;
  UInt32 size = sizeof(uid);
  if (AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, &uid) != noErr || !uid) return no("it does not say its UID");
  const bool same = CFEqual(uid, Uid(which));
  CFRelease(uid);
  if (!same) return no("it is another device");
  if (Number(id, kAudioDevicePropertyTransportType, 0) != kAudioDeviceTransportTypeVirtual) return no("it is not a virtual device");
  const bool feed = which == Device::kFeed;
  if (feed && Number(id, kAudioDevicePropertyIsHidden, 0) != 1) return no("it is not hidden");
  if (Streams(id, kAudioObjectPropertyScopeOutput) != (feed ? 1u : 0u) ||
      Streams(id, kAudioObjectPropertyScopeInput) != (feed ? 0u : 1u)) {
    return no("it has other streams than ours");
  }
  return true;
}

bool IsRecorded(AudioObjectID microphone) {
  return microphone != kAudioObjectUnknown && Number(microphone, kAudioDevicePropertyDeviceIsRunningSomewhere, 0) == 1;
}

std::vector<Recorder> Recorders(AudioObjectID microphone) {
  std::vector<Recorder> all;
  for (AudioObjectID p : List(kAudioObjectSystemObject, kAudioHardwarePropertyProcessObjectList)) {
    if (Number(p, kAudioProcessPropertyIsRunningInput, 0) != 1) continue;
    const auto devices = List(p, kAudioProcessPropertyDevices, kAudioObjectPropertyScopeInput);
    if (std::find(devices.begin(), devices.end(), microphone) == devices.end()) continue;
    Recorder r;
    r.pid = static_cast<pid_t>(Number(p, kAudioProcessPropertyPID, 0));
    const auto a = At(kAudioProcessPropertyBundleID);
    CFStringRef id = nullptr;
    UInt32 size = sizeof(id);
    if (AudioObjectGetPropertyData(p, &a, 0, nullptr, &size, &id) == noErr && id) {
      char b[256] = {};
      CFStringGetCString(id, b, sizeof b, kCFStringEncodingUTF8);
      CFRelease(id);
      r.bundle_id = b;
    }
    all.push_back(std::move(r));
  }
  return all;
}

AudioObjectID StartOurs(Device which, AudioDeviceIOProc proc, void* user, AudioDeviceIOProcID* started, std::string* why) {
  const AudioObjectID id = Find(which);
  *started = nullptr;
  if (!IsOurs(id, which, why)) return kAudioObjectUnknown;
  OSStatus st = AudioDeviceCreateIOProcID(id, proc, user, started);
  if (st == noErr) {
    st = AudioDeviceStart(id, *started);
    if (st == noErr) return id;
    AudioDeviceDestroyIOProcID(id, *started);
  }
  *started = nullptr;
  *why = "macOS does not start it (" + std::to_string(st) + ")";
  return kAudioObjectUnknown;
}

void StopOurs(AudioObjectID id, AudioDeviceIOProcID started) {
  AudioDeviceStop(id, started);
  AudioDeviceDestroyIOProcID(id, started);
}

}  // namespace rdm::microphone
