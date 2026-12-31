// RDMachine Microphone: the driver of a microphone that is there while the
// server feeds it with what the client's microphone hears
// (docs/microphone.md, 4). An Audio Server plug-in, macOS's own way to make
// an audio device in software (CoreAudio/AudioServerPlugIn.h): macOS's sound
// service loads it from /Library/Audio/Plug-Ins/HAL into a sandboxed process
// of its own and calls the functions of `interface_` below.
//
//   the feed        a hidden output device: what the server plays into it ...
//   the microphone  ... is what applications record from this input device
//
// The microphone comes into the list of devices when the first one starts
// feeding and goes when the last one stops, as if it was plugged in and
// pulled out. macOS stops the feed of a process that dies, so it cannot be
// left behind.
//
// This cannot make a sound: it is a piece of memory with two ends
// (sample_store.h). Apple's rules forbid a plug-in to use the audio devices
// itself, and the build refuses one that refers to any function that could
// (packaging/macos/make-microphone-driver.sh).
//
// No exceptions leave this file (it is compiled without them): one would take
// the sound service down.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/lock.h>

#include <atomic>
#include <cstring>
#include <type_traits>

#include "microphone_ids.h"
#include "sample_store.h"

namespace {

using Address = AudioObjectPropertyAddress;

enum : AudioObjectID {
  kPlugIn = kAudioObjectPlugInObject,
  kFeed = 2,
  kFeedStream = 3,
  kMicrophone = 4,
  kMicrophoneStream = 5,
};

constexpr UInt32 kRate = RDM_MICROPHONE_RATE;
// Frames between two time stamps. AudioServerPlugIn.h asks for 10923 or more.
constexpr UInt32 kStampPeriod = 16384;

struct {
  AudioServerPlugInHostRef host = nullptr;
  // Where the host is told of changes: never from inside one of its calls.
  dispatch_queue_t tell = nullptr;
  std::atomic<ULONG> references{0};

  // Starting and stopping, not the sound itself: no IO thread takes it.
  os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
  std::atomic<UInt32> feeding{0};    // how many feed it now
  std::atomic<UInt32> recording{0};  // how many record from it now
  std::atomic<bool> there{false};    // the microphone is in the list of devices

  std::atomic<UInt32> feed_active{1}, microphone_active{1};  // kAudioStreamPropertyIsActive

  // The time line both devices count on: position 0 and the clock's speed.
  UInt64 zero = 0;
  UInt64 ticks_per_second = 0;
} state_;

rdm::microphone::SampleStore sound_;

// ---- properties --------------------------------------------------------------
// Describe() is the one place that knows what an object answers. Whether it
// has a property, how large that is and what it holds all come from there.

struct Answer {
  enum Kind { kNone, kValue, kList, kString } kind = kNone;
  UInt32 size = 0;  // bytes
  UInt32 item = 1;  // bytes of one entry: a caller with less room gets the first ones
  CFStringRef string = nullptr;
  alignas(8) unsigned char bytes[64];
};

template <class T>
Answer Value(const T& v) {
  static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= sizeof(Answer::bytes));
  Answer a;
  a.kind = Answer::kValue;
  a.size = sizeof(T);
  std::memcpy(a.bytes, &v, sizeof(T));
  return a;
}
Answer Number(UInt32 v) { return Value(v); }

template <class T>
Answer List(const T* entries, UInt32 count) {
  Answer a;
  a.kind = Answer::kList;
  a.size = count * static_cast<UInt32>(sizeof(T));
  a.item = sizeof(T);
  if (a.size > 0) std::memcpy(a.bytes, entries, a.size);
  return a;
}

Answer String(CFStringRef s) {
  Answer a;
  a.kind = Answer::kString;
  a.size = sizeof(CFStringRef);
  a.string = s;
  return a;
}

AudioStreamBasicDescription Format() {
  AudioStreamBasicDescription f{};
  f.mSampleRate = kRate;
  f.mFormatID = kAudioFormatLinearPCM;
  f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
  f.mBytesPerPacket = f.mBytesPerFrame = sizeof(float);
  f.mFramesPerPacket = 1;
  f.mChannelsPerFrame = 1;
  f.mBitsPerChannel = 32;
  return f;
}

// The objects of a class the caller asks for (kAudioObjectPropertyOwnedObjects
// takes the classes as its qualifier; without one, all).
bool Wanted(AudioClassID cls, UInt32 qualifier_size, const void* qualifier) {
  const UInt32 n = qualifier ? qualifier_size / sizeof(AudioClassID) : 0;
  for (UInt32 i = 0; i < n; ++i) {
    AudioClassID asked;
    std::memcpy(&asked, static_cast<const char*>(qualifier) + i * sizeof(asked), sizeof(asked));
    if (asked == cls || asked == kAudioObjectClassID) return true;
  }
  return n == 0;
}

Answer Devices() {
  const AudioObjectID ids[] = {kFeed, kMicrophone};
  return List(ids, state_.there ? 2 : 1);
}

Answer DescribePlugIn(const Address& a, UInt32 qualifier_size, const void* qualifier) {
  switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return Number(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return Number(kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: return Number(kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: return String(CFSTR("RDMachine"));
    case kAudioPlugInPropertyResourceBundle: return String(CFSTR(""));
    case kAudioPlugInPropertyDeviceList: return Devices();
    case kAudioObjectPropertyOwnedObjects:
      return Wanted(kAudioDeviceClassID, qualifier_size, qualifier) ? Devices() : List<AudioObjectID>(nullptr, 0);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
      CFStringRef uid = nullptr;
      if (qualifier && qualifier_size == sizeof(uid)) std::memcpy(&uid, qualifier, sizeof(uid));
      if (uid && CFEqual(uid, CFSTR(RDM_MICROPHONE_FEED_UID))) return Number(kFeed);
      if (uid && CFEqual(uid, CFSTR(RDM_MICROPHONE_DEVICE_UID)) && state_.there) return Number(kMicrophone);
      return Number(kAudioObjectUnknown);
    }
    default: return {};
  }
}

Answer DescribeDevice(bool microphone, const Address& a, UInt32 qualifier_size, const void* qualifier) {
  const AudioObjectID self = microphone ? kMicrophone : kFeed;
  const AudioObjectID stream = microphone ? kMicrophoneStream : kFeedStream;
  // Each has one stream, one way: the other direction has none.
  const AudioObjectPropertyScope way = microphone ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
  const bool here = a.mScope == way || a.mScope == kAudioObjectPropertyScopeGlobal;
  switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return Number(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return Number(kAudioDeviceClassID);
    case kAudioObjectPropertyOwner: return Number(kPlugIn);
    case kAudioObjectPropertyName:
      return String(microphone ? CFSTR("RDMachine 麦克风") : CFSTR("RDMachine Microphone Feed"));
    case kAudioObjectPropertyManufacturer: return String(CFSTR("RDMachine"));
    case kAudioObjectPropertyOwnedObjects:
      return List(&stream, here && Wanted(kAudioStreamClassID, qualifier_size, qualifier) ? 1 : 0);
    case kAudioDevicePropertyStreams: return List(&stream, here ? 1 : 0);
    case kAudioObjectPropertyControlList: return List<AudioObjectID>(nullptr, 0);  // no volume, no mute
    case kAudioDevicePropertyDeviceUID:
      return String(microphone ? CFSTR(RDM_MICROPHONE_DEVICE_UID) : CFSTR(RDM_MICROPHONE_FEED_UID));
    case kAudioDevicePropertyModelUID: return String(CFSTR(RDM_MICROPHONE_BUNDLE_ID ".model"));
    case kAudioDevicePropertyTransportType: return Number(kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices: return List(&self, 1);
    case kAudioDevicePropertyClockDomain: return Number(0);
    case kAudioDevicePropertyDeviceIsAlive: return Number(1);
    case kAudioDevicePropertyDeviceIsRunning: return Number((microphone ? state_.recording : state_.feeding) != 0);
    // Hidden, and never anybody's default: nothing but the server plays into the feed.
    case kAudioDevicePropertyIsHidden: return Number(!microphone);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice: return Number(microphone && a.mScope == way);
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return Number(0);  // for alert sounds
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset: return Number(0);
    case kAudioDevicePropertyNominalSampleRate: return Value(Float64{kRate});
    case kAudioDevicePropertyAvailableNominalSampleRates: {
      const AudioValueRange only{kRate, kRate};
      return List(&only, 1);
    }
    case kAudioDevicePropertyZeroTimeStampPeriod: return Number(kStampPeriod);
    case kAudioDevicePropertyPreferredChannelsForStereo: {
      const UInt32 both[] = {1, 1};
      return here ? Value(both) : Answer{};
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
      AudioChannelLayout mono{};
      mono.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
      mono.mNumberChannelDescriptions = 1;
      mono.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
      return here ? Value(mono) : Answer{};
    }
    default: return {};
  }
}

Answer DescribeStream(bool microphone, const Address& a) {
  switch (a.mSelector) {
    case kAudioObjectPropertyBaseClass: return Number(kAudioObjectClassID);
    case kAudioObjectPropertyClass: return Number(kAudioStreamClassID);
    case kAudioObjectPropertyOwner: return Number(microphone ? kMicrophone : kFeed);
    case kAudioObjectPropertyOwnedObjects: return List<AudioObjectID>(nullptr, 0);
    case kAudioStreamPropertyIsActive: return Number(microphone ? state_.microphone_active : state_.feed_active);
    case kAudioStreamPropertyDirection: return Number(microphone ? 1 : 0);  // 1 = input
    case kAudioStreamPropertyTerminalType:
      return Number(microphone ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeLine);
    case kAudioStreamPropertyStartingChannel: return Number(1);
    case kAudioStreamPropertyLatency: return Number(0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: return Value(Format());
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
      const AudioStreamRangedDescription only{Format(), {kRate, kRate}};
      return List(&only, 1);
    }
    default: return {};
  }
}

bool IsObject(AudioObjectID id) { return id >= kPlugIn && id <= kMicrophoneStream; }
bool IsDevice(AudioObjectID id) { return id == kFeed || id == kMicrophone; }

Answer Describe(AudioObjectID id, const Address& a, UInt32 qualifier_size, const void* qualifier) {
  switch (id) {
    case kPlugIn: return DescribePlugIn(a, qualifier_size, qualifier);
    case kFeed: return DescribeDevice(false, a, qualifier_size, qualifier);
    case kMicrophone: return DescribeDevice(true, a, qualifier_size, qualifier);
    case kFeedStream: return DescribeStream(false, a);
    case kMicrophoneStream: return DescribeStream(true, a);
    default: return {};
  }
}

Boolean HasProperty(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const Address* a) {
  return a && Describe(id, *a, 0, nullptr).kind != Answer::kNone;
}

OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const Address* a,
                             UInt32 qualifier_size, const void* qualifier, UInt32* size) {
  if (!a || !size) return kAudioHardwareIllegalOperationError;
  if (!IsObject(id)) return kAudioHardwareBadObjectError;
  const Answer answer = Describe(id, *a, qualifier_size, qualifier);
  if (answer.kind == Answer::kNone) return kAudioHardwareUnknownPropertyError;
  *size = answer.size;
  return kAudioHardwareNoError;
}

OSStatus GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID id, pid_t, const Address* a, UInt32 qualifier_size,
                         const void* qualifier, UInt32 room, UInt32* size, void* data) {
  if (!a || !size || (!data && room > 0)) return kAudioHardwareIllegalOperationError;
  if (!IsObject(id)) return kAudioHardwareBadObjectError;
  const Answer answer = Describe(id, *a, qualifier_size, qualifier);
  switch (answer.kind) {
    case Answer::kNone: return kAudioHardwareUnknownPropertyError;
    case Answer::kList: *size = std::min(answer.size, room / answer.item * answer.item); break;
    default:
      if (room < answer.size) return kAudioHardwareBadPropertySizeError;
      *size = answer.size;
  }
  if (answer.kind == Answer::kString) {
    CFRetain(answer.string);  // the caller releases it
    std::memcpy(data, &answer.string, sizeof(answer.string));
  } else if (*size > 0) {
    std::memcpy(data, answer.bytes, *size);
  }
  return kAudioHardwareNoError;
}

// There is one rate and one format. They can be "set" all the same, to what
// they are: some applications always do, and take a refusal for a fault.
OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID id, pid_t pid, const Address* a,
                            Boolean* settable) {
  if (!a || !settable) return kAudioHardwareIllegalOperationError;
  if (!IsObject(id)) return kAudioHardwareBadObjectError;
  if (!HasProperty(driver, id, pid, a)) return kAudioHardwareUnknownPropertyError;
  *settable = a->mSelector == kAudioDevicePropertyNominalSampleRate ||
              a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat ||
              a->mSelector == kAudioStreamPropertyIsActive;
  return kAudioHardwareNoError;
}

OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID id, pid_t pid, const Address* a, UInt32,
                         const void*, UInt32 size, const void* data) {
  Boolean settable = false;
  const OSStatus known = IsPropertySettable(driver, id, pid, a, &settable);
  if (known != kAudioHardwareNoError) return known;
  if (!settable) return kAudioHardwareIllegalOperationError;
  const Answer now = Describe(id, *a, 0, nullptr);
  if (!data || size != now.size) return kAudioHardwareBadPropertySizeError;
  if (a->mSelector == kAudioStreamPropertyIsActive) {
    UInt32 on = 0;
    std::memcpy(&on, data, sizeof(on));
    (id == kMicrophoneStream ? state_.microphone_active : state_.feed_active) = on != 0;
    return kAudioHardwareNoError;
  }
  if (a->mSelector == kAudioDevicePropertyNominalSampleRate) {
    return std::memcmp(data, now.bytes, size) == 0 ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
  }
  // (Not its last field, which is reserved.)
  return std::memcmp(data, now.bytes, offsetof(AudioStreamBasicDescription, mReserved)) == 0
             ? kAudioHardwareNoError
             : kAudioDeviceUnsupportedFormatError;
}

// ---- there or not --------------------------------------------------------------

// Holding the lock. The host asks for the list again when it is told.
void Show(bool there) {
  if (state_.there.exchange(there) == there) return;
  if (!there) state_.recording = 0;  // whoever recorded is cut off; no StopIO need come for it
  dispatch_async(state_.tell, ^{
    const Address changed[] = {
        {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
    state_.host->PropertiesChanged(state_.host, kPlugIn, 2, changed);
  });
}

OSStatus StartIO(AudioServerPlugInDriverRef, AudioObjectID id, UInt32) {
  if (!IsDevice(id)) return kAudioHardwareBadObjectError;
  OSStatus result = kAudioHardwareNoError;
  os_unfair_lock_lock(&state_.lock);
  if (id == kFeed) {
    if (state_.feeding++ == 0) Show(true);
  } else if (state_.there) {
    ++state_.recording;
  } else {
    result = kAudioHardwareBadDeviceError;  // pulled out just now
  }
  os_unfair_lock_unlock(&state_.lock);
  return result;
}

OSStatus StopIO(AudioServerPlugInDriverRef, AudioObjectID id, UInt32) {
  if (!IsDevice(id)) return kAudioHardwareBadObjectError;
  os_unfair_lock_lock(&state_.lock);
  if (id == kFeed) {
    if (state_.feeding > 0 && --state_.feeding == 0) Show(false);
  } else if (state_.recording > 0) {
    --state_.recording;
  }
  os_unfair_lock_unlock(&state_.lock);
  return kAudioHardwareNoError;
}

// ---- the clock and the sound (real-time threads) ---------------------------------

// The latest multiple of kStampPeriod on the time line, and when it was. It
// is the computer's own clock, counted in samples, for both devices: they
// never drift apart. It never starts anew, so the seed stays.
OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, Float64* sample, UInt64* host,
                          UInt64* seed) {
  if (!IsDevice(id)) return kAudioHardwareBadObjectError;
  const auto ticks = static_cast<unsigned __int128>(mach_absolute_time() - state_.zero);
  const auto period = static_cast<UInt64>(ticks * kRate / state_.ticks_per_second / kStampPeriod);
  const auto frames = static_cast<unsigned __int128>(period) * kStampPeriod;
  *sample = static_cast<Float64>(period) * kStampPeriod;
  *host = state_.zero + static_cast<UInt64>(frames * state_.ticks_per_second / kRate);
  *seed = 1;
  return kAudioHardwareNoError;
}

OSStatus WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, UInt32 operation, Boolean* will,
                           Boolean* in_place) {
  if (!IsDevice(id)) return kAudioHardwareBadObjectError;
  *will = operation == (id == kFeed ? kAudioServerPlugInIOOperationWriteMix : kAudioServerPlugInIOOperationReadInput);
  *in_place = true;
  return kAudioHardwareNoError;
}

OSStatus BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID id, UInt32, UInt32, UInt32,
                          const AudioServerPlugInIOCycleInfo*) {
  return IsDevice(id) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

int64_t Position(const AudioTimeStamp& t) {
  const bool valid = (t.mFlags & kAudioTimeStampSampleTimeValid) && t.mSampleTime >= 0 && t.mSampleTime < 1e15;
  return valid ? static_cast<int64_t>(t.mSampleTime + 0.5) : -1;
}

OSStatus DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID id, AudioObjectID stream, UInt32, UInt32 operation,
                       UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle, void* buffer, void*) {
  if (!IsDevice(id)) return kAudioHardwareBadObjectError;
  if (!cycle || !buffer) return kAudioHardwareIllegalOperationError;
  auto* samples = static_cast<float*>(buffer);
  if (id == kFeed && stream == kFeedStream && operation == kAudioServerPlugInIOOperationWriteMix) {
    if (state_.feed_active) sound_.Write(Position(cycle->mOutputTime), samples, frames);
    return kAudioHardwareNoError;
  }
  if (id == kMicrophone && stream == kMicrophoneStream && operation == kAudioServerPlugInIOOperationReadInput) {
    const int64_t at = Position(cycle->mInputTime);
    if (state_.microphone_active && at >= 0) {
      sound_.Read(at, samples, frames);
    } else {
      std::fill_n(samples, frames, 0.0f);
    }
    return kAudioHardwareNoError;
  }
  return kAudioHardwareIllegalOperationError;
}

// ---- the plug-in -----------------------------------------------------------------

ULONG AddRef(void*) { return ++state_.references; }
ULONG Release(void*) { return state_.references > 0 ? --state_.references : 0; }  // it stays as long as the process

OSStatus Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef host) {
  mach_timebase_info_data_t base{};
  mach_timebase_info(&base);
  state_.ticks_per_second = UInt64{1'000'000'000} * base.denom / base.numer;
  state_.zero = mach_absolute_time();
  state_.host = host;
  if (!state_.tell) state_.tell = dispatch_queue_create(RDM_MICROPHONE_BUNDLE_ID, DISPATCH_QUEUE_SERIAL);
  return kAudioHardwareNoError;
}

// The two devices are all there is.
OSStatus CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo*, AudioObjectID*) {
  return kAudioHardwareUnsupportedOperationError;
}
OSStatus DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID) { return kAudioHardwareUnsupportedOperationError; }

OSStatus DeviceClient(AudioServerPlugInDriverRef, AudioObjectID id, const AudioServerPlugInClientInfo*) {
  return IsDevice(id) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
OSStatus ConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID id, UInt64, void*) {  // none is ever asked for
  return IsDevice(id) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

HRESULT QueryInterface(void*, REFIID bytes, LPVOID* out);

AudioServerPlugInDriverInterface interface_ = {
    ._reserved = nullptr,
    .QueryInterface = QueryInterface,
    .AddRef = AddRef,
    .Release = Release,
    .Initialize = Initialize,
    .CreateDevice = CreateDevice,
    .DestroyDevice = DestroyDevice,
    .AddDeviceClient = DeviceClient,
    .RemoveDeviceClient = DeviceClient,
    .PerformDeviceConfigurationChange = ConfigurationChange,
    .AbortDeviceConfigurationChange = ConfigurationChange,
    .HasProperty = HasProperty,
    .IsPropertySettable = IsPropertySettable,
    .GetPropertyDataSize = GetPropertyDataSize,
    .GetPropertyData = GetPropertyData,
    .SetPropertyData = SetPropertyData,
    .StartIO = StartIO,
    .StopIO = StopIO,
    .GetZeroTimeStamp = GetZeroTimeStamp,
    .WillDoIOOperation = WillDoIOOperation,
    .BeginIOOperation = BeginIOOperation,
    .DoIOOperation = DoIOOperation,
    .EndIOOperation = BeginIOOperation,
};
AudioServerPlugInDriverInterface* driver_ = &interface_;

HRESULT QueryInterface(void*, REFIID bytes, LPVOID* out) {
  if (!out) return E_POINTER;
  CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(kCFAllocatorDefault, bytes);
  const bool ours = asked && (CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID));
  if (asked) CFRelease(asked);
  *out = ours ? &driver_ : nullptr;
  if (!ours) return E_NOINTERFACE;
  AddRef(nullptr);
  return S_OK;
}

}  // namespace

// What macOS calls first: Info.plist names it (CFPlugInFactories).
extern "C" __attribute__((visibility("default"))) void* RDMachineMicrophoneFactory(CFAllocatorRef, CFUUIDRef type) {
  if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID)) return nullptr;
  AddRef(nullptr);
  return &driver_;
}
