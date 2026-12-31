// The driver, called as macOS calls it, in this process and with a host of
// the test's own: the sound service has no part in it and no audio device is
// opened. The last test loads the finished plug-in through Info.plist.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <gtest/gtest.h>
#include <mach/mach_time.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "microphone_ids.h"

extern "C" void* RDMachineMicrophoneFactory(CFAllocatorRef, CFUUIDRef);

namespace {

using Address = AudioObjectPropertyAddress;
constexpr AudioObjectPropertyScope kGlobal = kAudioObjectPropertyScopeGlobal, kIn = kAudioObjectPropertyScopeInput,
                                   kOut = kAudioObjectPropertyScopeOutput;
constexpr OSStatus kOk = kAudioHardwareNoError;

std::string Text(CFStringRef s) {
  char b[256] = {};
  return s && CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8) ? b : "";
}

// What macOS offers a plug-in; here it notes what the driver tells it.
struct Host {
  AudioServerPlugInHostInterface face{};
  std::mutex mu;
  std::condition_variable cv;
  int told = 0;
  std::set<AudioObjectPropertySelector> what;
  Host() {
    face.PropertiesChanged = [](AudioServerPlugInHostRef h, AudioObjectID id, UInt32 n, const Address* a) -> OSStatus {
      auto* self = reinterpret_cast<Host*>(const_cast<AudioServerPlugInHostInterface*>(h));
      std::lock_guard l(self->mu);
      EXPECT_EQ(id, AudioObjectID{kAudioObjectPlugInObject});
      ++self->told;
      for (UInt32 i = 0; i < n; ++i) self->what.insert(a[i].mSelector);
      self->cv.notify_all();
      return 0;
    };
  }
  bool ToldMoreThan(int before) {
    std::unique_lock l(mu);
    return cv.wait_for(l, std::chrono::seconds(5), [&] { return told > before; });
  }
  int Told() {
    std::lock_guard l(mu);
    return told;
  }
};
Host& TheHost() {
  static Host* h = new Host;  // the driver keeps it for as long as the process runs
  return *h;
}

class Driver : public ::testing::Test {
 protected:
  void SetUp() override {
    static AudioServerPlugInDriverRef made = [] {
      auto d = static_cast<AudioServerPlugInDriverRef>(RDMachineMicrophoneFactory(nullptr, kAudioServerPlugInTypeUUID));
      EXPECT_EQ((*d)->Initialize(d, &TheHost().face), kOk);
      return d;
    }();
    d_ = made;
    ASSERT_EQ(Devices(), std::vector<AudioObjectID>{Find(RDM_MICROPHONE_FEED_UID)}) << "a test before left it running";
    feed_ = Find(RDM_MICROPHONE_FEED_UID);
  }

  template <class T>
  std::vector<T> GetList(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kGlobal) {
    const Address a{sel, scope, 0};
    UInt32 size = 0;
    if ((*d_)->GetPropertyDataSize(d_, id, 0, &a, 0, nullptr, &size) != kOk) return {};
    std::vector<T> v(size / sizeof(T));
    EXPECT_EQ((*d_)->GetPropertyData(d_, id, 0, &a, 0, nullptr, size, &size, v.data()), kOk);
    v.resize(size / sizeof(T));
    return v;
  }
  template <class T = UInt32>
  T Get(AudioObjectID id, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kGlobal) {
    const Address a{sel, scope, 0};
    T v{};
    UInt32 size = 0;
    EXPECT_EQ((*d_)->GetPropertyData(d_, id, 0, &a, 0, nullptr, sizeof v, &size, &v), kOk) << sel;
    EXPECT_EQ(size, sizeof v);
    return v;
  }
  std::string GetText(AudioObjectID id, AudioObjectPropertySelector sel) {
    CFStringRef s = Get<CFStringRef>(id, sel);
    std::string t = Text(s);
    if (s) CFRelease(s);
    return t;
  }
  AudioObjectID Find(const char* uid) {
    const Address a{kAudioPlugInPropertyTranslateUIDToDevice, kGlobal, 0};
    CFStringRef s = CFStringCreateWithCString(nullptr, uid, kCFStringEncodingUTF8);
    AudioObjectID id = 99;
    UInt32 size = 0;
    EXPECT_EQ((*d_)->GetPropertyData(d_, kAudioObjectPlugInObject, 0, &a, sizeof s, &s, sizeof id, &size, &id), kOk);
    CFRelease(s);
    return id;
  }
  std::vector<AudioObjectID> Devices() {
    return GetList<AudioObjectID>(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList);
  }
  OSStatus Start(AudioObjectID id, UInt32 client = 1) { return (*d_)->StartIO(d_, id, client); }
  OSStatus Stop(AudioObjectID id, UInt32 client = 1) { return (*d_)->StopIO(d_, id, client); }
  AudioObjectID PlugIn() {  // starts the feed; the microphone
    EXPECT_EQ(Start(feed_), kOk);
    return Find(RDM_MICROPHONE_DEVICE_UID);
  }
  AudioObjectID Stream(AudioObjectID device) { return GetList<AudioObjectID>(device, kAudioDevicePropertyStreams).at(0); }

  OSStatus Io(AudioObjectID device, AudioObjectID stream, UInt32 op, double at, std::vector<float>& samples) {
    AudioServerPlugInIOCycleInfo c{};
    c.mInputTime.mSampleTime = c.mOutputTime.mSampleTime = at;
    c.mInputTime.mFlags = c.mOutputTime.mFlags = kAudioTimeStampSampleTimeValid;
    return (*d_)->DoIOOperation(d_, device, stream, 1, op, static_cast<UInt32>(samples.size()), &c, samples.data(), nullptr);
  }

  AudioServerPlugInDriverRef d_ = nullptr;
  AudioObjectID feed_ = 0;
};

TEST_F(Driver, IsWhatMacOSAsksFor) {
  EXPECT_EQ(RDMachineMicrophoneFactory(nullptr, nullptr), nullptr);
  EXPECT_EQ(RDMachineMicrophoneFactory(nullptr, IUnknownUUID), nullptr);  // no plug-in type
  for (CFUUIDRef id : {IUnknownUUID, kAudioServerPlugInDriverInterfaceUUID}) {
    void* face = nullptr;
    EXPECT_EQ((*d_)->QueryInterface(d_, CFUUIDGetUUIDBytes(id), &face), S_OK);
    EXPECT_EQ(face, d_);
    (*d_)->Release(d_);
  }
  void* face = d_;
  EXPECT_EQ((*d_)->QueryInterface(d_, CFUUIDGetUUIDBytes(kAudioServerPlugInTypeUUID), &face), E_NOINTERFACE);
  EXPECT_EQ(face, nullptr);
}

// For every object, property and scope: whether it is there, how large it is
// and what it holds agree, and a caller with too little room is told so.
TEST_F(Driver, EveryPropertyAgreesWithItself) {
  PlugIn();
  const std::set<AudioObjectPropertySelector> texts = {
      kAudioObjectPropertyName, kAudioObjectPropertyManufacturer, kAudioDevicePropertyDeviceUID,
      kAudioDevicePropertyModelUID, kAudioPlugInPropertyResourceBundle};
  const AudioObjectPropertySelector all[] = {
      kAudioObjectPropertyBaseClass, kAudioObjectPropertyClass, kAudioObjectPropertyOwner, kAudioObjectPropertyName,
      kAudioObjectPropertyModelName, kAudioObjectPropertyManufacturer, kAudioObjectPropertyElementName,
      kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyIdentify, kAudioObjectPropertySerialNumber,
      kAudioObjectPropertyControlList, kAudioPlugInPropertyBundleID, kAudioPlugInPropertyDeviceList,
      kAudioPlugInPropertyTranslateUIDToDevice, kAudioPlugInPropertyBoxList, kAudioPlugInPropertyResourceBundle,
      kAudioDevicePropertyConfigurationApplication, kAudioDevicePropertyDeviceUID, kAudioDevicePropertyModelUID,
      kAudioDevicePropertyTransportType, kAudioDevicePropertyRelatedDevices, kAudioDevicePropertyClockDomain,
      kAudioDevicePropertyDeviceIsAlive, kAudioDevicePropertyDeviceIsRunning, kAudioDevicePropertyDeviceCanBeDefaultDevice,
      kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioDevicePropertyLatency, kAudioDevicePropertyStreams,
      kAudioDevicePropertySafetyOffset, kAudioDevicePropertyNominalSampleRate,
      kAudioDevicePropertyAvailableNominalSampleRates, kAudioDevicePropertyIcon, kAudioDevicePropertyIsHidden,
      kAudioDevicePropertyPreferredChannelsForStereo, kAudioDevicePropertyPreferredChannelLayout,
      kAudioDevicePropertyZeroTimeStampPeriod, kAudioStreamPropertyIsActive, kAudioStreamPropertyDirection,
      kAudioStreamPropertyTerminalType, kAudioStreamPropertyStartingChannel, kAudioStreamPropertyVirtualFormat,
      kAudioStreamPropertyAvailableVirtualFormats, kAudioStreamPropertyPhysicalFormat,
      kAudioStreamPropertyAvailablePhysicalFormats};
  int there = 0;
  for (AudioObjectID id = 1; id <= 5; ++id) {
    for (auto sel : all) {
      for (auto scope : {kGlobal, kIn, kOut}) {
        SCOPED_TRACE("object " + std::to_string(id) + " property " + std::to_string(sel) + " scope " + std::to_string(scope));
        const Address a{sel, scope, 0};
        const bool has = (*d_)->HasProperty(d_, id, 0, &a);
        UInt32 size = 77, got = 77;
        unsigned char data[256];
        std::memset(data, 0xEE, sizeof data);
        const OSStatus s = (*d_)->GetPropertyDataSize(d_, id, 0, &a, 0, nullptr, &size);
        const OSStatus g = (*d_)->GetPropertyData(d_, id, 0, &a, 0, nullptr, sizeof data, &got, data);
        Boolean settable = 9;
        const OSStatus t = (*d_)->IsPropertySettable(d_, id, 0, &a, &settable);
        if (!has) {
          EXPECT_EQ(s, kAudioHardwareUnknownPropertyError);
          EXPECT_EQ(g, kAudioHardwareUnknownPropertyError);
          EXPECT_EQ(t, kAudioHardwareUnknownPropertyError);
          continue;
        }
        ++there;
        EXPECT_EQ(s, kOk);
        EXPECT_EQ(g, kOk);
        EXPECT_EQ(t, kOk);
        EXPECT_LE(settable, 1);
        EXPECT_EQ(got, size);
        EXPECT_EQ(data[size], 0xEE) << "wrote past its size";
        if (texts.count(sel)) {
          CFStringRef text;
          std::memcpy(&text, data, sizeof text);
          ASSERT_NE(text, nullptr);
          EXPECT_EQ(CFGetTypeID(text), CFStringGetTypeID());
          CFRelease(text);
        }
        if (size > 0) {  // one byte short: refused, or (a list) one entry less
          const OSStatus less = (*d_)->GetPropertyData(d_, id, 0, &a, 0, nullptr, size - 1, &got, data);
          EXPECT_TRUE(less == kAudioHardwareBadPropertySizeError || (less == kOk && got < size));
        }
      }
    }
  }
  EXPECT_GT(there, 150);
  const Address cls{kAudioObjectPropertyClass, kGlobal, 0};
  EXPECT_FALSE((*d_)->HasProperty(d_, 6, 0, &cls));
  UInt32 size = 0;
  EXPECT_EQ((*d_)->GetPropertyDataSize(d_, 6, 0, &cls, 0, nullptr, &size), kAudioHardwareBadObjectError);
  Stop(feed_);
}

// docs/microphone.md, 1.1 (M3) and 4.1.
TEST_F(Driver, TheFeedIsHiddenAndNeverAnybodysDefault) {
  EXPECT_EQ(Get(feed_, kAudioDevicePropertyIsHidden), 1u);
  for (auto scope : {kGlobal, kIn, kOut}) {
    EXPECT_EQ(Get(feed_, kAudioDevicePropertyDeviceCanBeDefaultDevice, scope), 0u);
    EXPECT_EQ(Get(feed_, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, scope), 0u);
  }
  EXPECT_EQ(Get(feed_, kAudioDevicePropertyTransportType), UInt32{kAudioDeviceTransportTypeVirtual});
  EXPECT_EQ(GetText(feed_, kAudioDevicePropertyDeviceUID), RDM_MICROPHONE_FEED_UID);
  EXPECT_TRUE(GetList<AudioObjectID>(feed_, kAudioDevicePropertyStreams, kIn).empty());
  ASSERT_EQ(GetList<AudioObjectID>(feed_, kAudioDevicePropertyStreams, kOut).size(), 1u);
  EXPECT_EQ(Get(Stream(feed_), kAudioStreamPropertyDirection), 0u);
}

TEST_F(Driver, TheMicrophoneIsAnOrdinaryMicrophone) {
  const AudioObjectID mic = PlugIn();
  EXPECT_EQ(GetText(mic, kAudioObjectPropertyName), "RDMachine 麦克风");
  EXPECT_EQ(GetText(mic, kAudioDevicePropertyDeviceUID), RDM_MICROPHONE_DEVICE_UID);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyIsHidden), 0u);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceCanBeDefaultDevice, kIn), 1u);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceCanBeDefaultDevice, kOut), 0u);  // no speaker
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kOut), 0u);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyTransportType), UInt32{kAudioDeviceTransportTypeVirtual});
  EXPECT_TRUE(GetList<AudioObjectID>(mic, kAudioDevicePropertyStreams, kOut).empty());
  EXPECT_EQ(GetList<AudioObjectID>(mic, kAudioDevicePropertyStreams, kIn).size(), 1u);
  EXPECT_TRUE(GetList<AudioObjectID>(mic, kAudioObjectPropertyControlList).empty());
  EXPECT_GE(Get(mic, kAudioDevicePropertyZeroTimeStampPeriod), 10923u);  // AudioServerPlugIn.h
  EXPECT_EQ(Get<Float64>(mic, kAudioDevicePropertyNominalSampleRate), 48000.0);
  const AudioObjectID stream = Stream(mic);
  EXPECT_EQ(Get(stream, kAudioStreamPropertyDirection), 1u);
  EXPECT_EQ(Get(stream, kAudioStreamPropertyTerminalType), UInt32{kAudioStreamTerminalTypeMicrophone});
  const auto f = Get<AudioStreamBasicDescription>(stream, kAudioStreamPropertyVirtualFormat);
  EXPECT_EQ(f.mSampleRate, 48000.0);
  EXPECT_EQ(f.mChannelsPerFrame, 1u);
  EXPECT_EQ(f.mBitsPerChannel, 32u);
  EXPECT_TRUE(f.mFormatFlags & kAudioFormatFlagIsFloat);
  Stop(feed_);
}

TEST_F(Driver, TheObjectsBelongTogether) {
  const AudioObjectID mic = PlugIn();
  for (AudioObjectID dev : Devices()) {
    EXPECT_EQ(Get(dev, kAudioObjectPropertyOwner), UInt32{kAudioObjectPlugInObject});
    EXPECT_EQ(Get(Stream(dev), kAudioObjectPropertyOwner), dev);
    EXPECT_EQ(GetList<AudioObjectID>(dev, kAudioObjectPropertyOwnedObjects), std::vector<AudioObjectID>{Stream(dev)});
  }
  EXPECT_EQ(GetList<AudioObjectID>(kAudioObjectPlugInObject, kAudioObjectPropertyOwnedObjects),
            (std::vector<AudioObjectID>{feed_, mic}));
  // Asked for by class.
  const Address owned{kAudioObjectPropertyOwnedObjects, kGlobal, 0};
  const std::map<AudioClassID, UInt32> count = {{kAudioDeviceClassID, 2}, {kAudioObjectClassID, 2}, {kAudioStreamClassID, 0}};
  for (const auto& [cls, n] : count) {
    UInt32 size = 0;
    EXPECT_EQ((*d_)->GetPropertyDataSize(d_, kAudioObjectPlugInObject, 0, &owned, sizeof cls, &cls, &size), kOk);
    EXPECT_EQ(size, n * sizeof(AudioObjectID));
  }
  Stop(feed_);
}

// docs/microphone.md, 4.3.
TEST_F(Driver, TheMicrophoneIsThereWhileSomebodyFeedsIt) {
  EXPECT_EQ(Find(RDM_MICROPHONE_DEVICE_UID), AudioObjectID{kAudioObjectUnknown});
  EXPECT_NE(Start(4), kOk);  // nothing to record from yet
  int before = TheHost().Told();
  const AudioObjectID mic = PlugIn();
  EXPECT_EQ(Devices(), (std::vector<AudioObjectID>{feed_, mic}));
  EXPECT_TRUE(TheHost().ToldMoreThan(before));
  EXPECT_TRUE(TheHost().what.count(kAudioPlugInPropertyDeviceList));

  // Who feeds it does not count as recording.
  EXPECT_EQ(Get(feed_, kAudioDevicePropertyDeviceIsRunning), 1u);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceIsRunning), 0u);
  EXPECT_EQ(Start(mic, 7), kOk);
  EXPECT_EQ(Start(mic, 8), kOk);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceIsRunning), 1u);
  Stop(mic, 7);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceIsRunning), 1u);
  Stop(mic, 8);
  EXPECT_EQ(Get(mic, kAudioDevicePropertyDeviceIsRunning), 0u);

  // A second one feeds it (another server takes over): it stays until both have stopped.
  before = TheHost().Told();
  Start(feed_, 2);
  Stop(feed_, 1);
  EXPECT_EQ(Devices().size(), 2u);
  EXPECT_EQ(TheHost().Told(), before);
  Start(mic, 7);
  Stop(feed_, 2);
  EXPECT_EQ(Devices(), std::vector<AudioObjectID>{feed_});
  EXPECT_TRUE(TheHost().ToldMoreThan(before));
  EXPECT_EQ(Find(RDM_MICROPHONE_DEVICE_UID), AudioObjectID{kAudioObjectUnknown});
  EXPECT_EQ(Stop(mic, 7), kOk);  // too late: it was pulled out while somebody recorded
  EXPECT_EQ(Stop(feed_, 2), kOk);  // once too often
  EXPECT_EQ(Get(feed_, kAudioDevicePropertyDeviceIsRunning), 0u);
}

TEST_F(Driver, PluggingInAndOutOftenEndsRight) {
  std::vector<std::thread> feeders;
  for (UInt32 c = 1; c <= 4; ++c) {
    feeders.emplace_back([this, c] {
      for (int i = 0; i < 1000; ++i) {
        Start(feed_, c);
        Stop(feed_, c);
      }
    });
  }
  for (auto& t : feeders) t.join();
  EXPECT_EQ(Devices(), std::vector<AudioObjectID>{feed_});
  EXPECT_NE(PlugIn(), AudioObjectID{kAudioObjectUnknown});
  EXPECT_EQ(Devices().size(), 2u);
  Stop(feed_);
}

TEST_F(Driver, SoundGoesFromTheFeedToTheMicrophone) {
  const AudioObjectID mic = PlugIn(), in = Stream(feed_), out = Stream(mic);
  constexpr UInt32 kWrite = kAudioServerPlugInIOOperationWriteMix, kRead = kAudioServerPlugInIOOperationReadInput;
  double at = 10 * 48000;
  for (int i = 0; i < 50; ++i, at += 512) {
    std::vector<float> sound(512), heard(512, 9.0f);
    for (int k = 0; k < 512; ++k) sound[k] = 0.3f * std::sin(0.01f * static_cast<float>(at + k));
    std::vector<float> sent = sound;
    ASSERT_EQ(Io(feed_, in, kWrite, at, sent), kOk);
    ASSERT_EQ(Io(mic, out, kRead, at, heard), kOk);
    ASSERT_EQ(heard, sound) << i;
  }
  // Nobody feeds it any more: silence, not the last second again.
  for (int i = 0; i < 400; ++i, at += 512) {
    std::vector<float> heard(512, 9.0f);
    ASSERT_EQ(Io(mic, out, kRead, at, heard), kOk);
    ASSERT_EQ(heard, std::vector<float>(512, 0.0f)) << i;
  }
  // The wrong way round, the wrong stream, no time: nothing, and no sound either.
  std::vector<float> b(512, 0.5f);
  EXPECT_NE(Io(feed_, in, kRead, at, b), kOk);
  EXPECT_NE(Io(mic, out, kWrite, at, b), kOk);
  EXPECT_NE(Io(mic, in, kRead, at, b), kOk);
  EXPECT_EQ(Io(mic, out, kRead, std::nan(""), b), kOk);
  EXPECT_EQ(b, std::vector<float>(512, 0.0f));
  // A stream that is switched off carries nothing.
  const Address active{kAudioStreamPropertyIsActive, kGlobal, 0};
  UInt32 v = 0;
  EXPECT_EQ((*d_)->SetPropertyData(d_, out, 0, &active, 0, nullptr, sizeof v, &v), kOk);
  std::vector<float> sent(512, 0.5f), heard(512, 9.0f);
  Io(feed_, in, kWrite, at, sent);
  Io(mic, out, kRead, at, heard);
  EXPECT_EQ(heard, std::vector<float>(512, 0.0f));
  v = 1;
  EXPECT_EQ((*d_)->SetPropertyData(d_, out, 0, &active, 0, nullptr, sizeof v, &v), kOk);
  Io(mic, out, kRead, at, heard);
  EXPECT_EQ(heard, sent);
  Stop(feed_);
}

TEST_F(Driver, EachDeviceDoesItsOneOperation) {
  const AudioObjectID mic = PlugIn();
  for (UInt32 op : {kAudioServerPlugInIOOperationThread, kAudioServerPlugInIOOperationCycle,
                    kAudioServerPlugInIOOperationReadInput, kAudioServerPlugInIOOperationConvertInput,
                    kAudioServerPlugInIOOperationProcessInput, kAudioServerPlugInIOOperationProcessOutput,
                    kAudioServerPlugInIOOperationMixOutput, kAudioServerPlugInIOOperationProcessMix,
                    kAudioServerPlugInIOOperationConvertMix, kAudioServerPlugInIOOperationWriteMix}) {
    Boolean will = 9, in_place = 0;
    EXPECT_EQ((*d_)->WillDoIOOperation(d_, feed_, 1, op, &will, &in_place), kOk);
    EXPECT_EQ(will != 0, op == kAudioServerPlugInIOOperationWriteMix);
    EXPECT_TRUE(in_place);
    EXPECT_EQ((*d_)->WillDoIOOperation(d_, mic, 1, op, &will, &in_place), kOk);
    EXPECT_EQ(will != 0, op == kAudioServerPlugInIOOperationReadInput);
  }
  Stop(feed_);
}

// The clock: 48000 samples a second of the computer's own time, the same for
// both devices, in steps of the period it promises.
TEST_F(Driver, TheClockIsTheComputers) {
  const AudioObjectID mic = PlugIn();
  const double period = Get(mic, kAudioDevicePropertyZeroTimeStampPeriod);
  mach_timebase_info_data_t base;
  mach_timebase_info(&base);
  const double ticks_per_sample = 1e9 * base.denom / base.numer / 48000.0;
  double last = -1, first = -1;
  UInt64 first_host = 0;
  int steps = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
  while (std::chrono::steady_clock::now() < until) {
    Float64 a = 0, b = 0;
    UInt64 host_a = 0, host_b = 0, seed_a = 0, seed_b = 0;
    ASSERT_EQ((*d_)->GetZeroTimeStamp(d_, feed_, 1, &a, &host_a, &seed_a), kOk);
    ASSERT_EQ((*d_)->GetZeroTimeStamp(d_, mic, 1, &b, &host_b, &seed_b), kOk);
    const UInt64 now = mach_absolute_time();
    EXPECT_EQ(seed_a, seed_b);
    EXPECT_EQ(std::fmod(a, period), 0.0);
    EXPECT_LE(host_a, now);  // the latest one, not one to come
    EXPECT_LT(static_cast<double>(now - host_a), (period + 480) * ticks_per_sample);
    if (first < 0) {
      first = a;
      first_host = host_a;
    } else {
      EXPECT_NEAR(static_cast<double>(host_a - first_host), (a - first) * ticks_per_sample, 1.0);
    }
    if (a == b) {
      EXPECT_EQ(host_a, host_b);
    }
    if (a != last) ++steps;
    last = a;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_GE(steps, 3);  // one every 341 ms
  Stop(feed_);
}

TEST_F(Driver, OnlyWhatItIsCanBeSet) {
  const AudioObjectID mic = PlugIn(), stream = Stream(mic);
  auto set = [&](AudioObjectID id, AudioObjectPropertySelector sel, const void* v, UInt32 n) {
    const Address a{sel, kGlobal, 0};
    return (*d_)->SetPropertyData(d_, id, 0, &a, 0, nullptr, n, v);
  };
  Float64 rate = 48000;
  EXPECT_EQ(set(mic, kAudioDevicePropertyNominalSampleRate, &rate, sizeof rate), kOk);
  rate = 44100;
  EXPECT_NE(set(mic, kAudioDevicePropertyNominalSampleRate, &rate, sizeof rate), kOk);
  auto f = Get<AudioStreamBasicDescription>(stream, kAudioStreamPropertyVirtualFormat);
  f.mReserved = 5;  // means nothing
  EXPECT_EQ(set(stream, kAudioStreamPropertyVirtualFormat, &f, sizeof f), kOk);
  EXPECT_EQ(set(stream, kAudioStreamPropertyPhysicalFormat, &f, sizeof f), kOk);
  f.mChannelsPerFrame = 2;
  EXPECT_EQ(set(stream, kAudioStreamPropertyVirtualFormat, &f, sizeof f), kAudioDeviceUnsupportedFormatError);
  EXPECT_EQ(set(stream, kAudioStreamPropertyVirtualFormat, &f, 4), kAudioHardwareBadPropertySizeError);
  UInt32 yes = 1;
  EXPECT_NE(set(feed_, kAudioDevicePropertyIsHidden, &yes, sizeof yes), kOk);
  EXPECT_NE(set(mic, kAudioDevicePropertyDeviceCanBeDefaultDevice, &yes, sizeof yes), kOk);
  Stop(feed_);
}

// The finished plug-in, found and started the way macOS does it: from the
// bundle's Info.plist to the factory. A second copy of the code, in this
// process; the sound service does not see it.
TEST(DriverBundle, MacOSFindsItsWayIn) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("rdm-microphone-test-" + std::to_string(getpid()));
  const fs::path bundle = dir / "RDMachine Microphone.driver";
  fs::create_directories(bundle / "Contents/MacOS");
  fs::copy_file(RDM_TEST_DRIVER_BINARY, bundle / "Contents/MacOS/RDMachineMicrophone", fs::copy_options::overwrite_existing);
  std::ifstream in(RDM_TEST_DRIVER_PLIST);
  std::string plist((std::istreambuf_iterator<char>(in)), {});
  ASSERT_FALSE(plist.empty());
  for (const auto& [from, to] : std::map<std::string, std::string>{{"@VERSION@", RDM_MICROPHONE_DRIVER_VERSION}, {"@MIN_MACOS@", "14.2"}}) {
    for (size_t p; (p = plist.find(from)) != std::string::npos;) plist.replace(p, from.size(), to);
  }
  std::ofstream(bundle / "Contents/Info.plist") << plist;

  CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(bundle.c_str()),
                                                         static_cast<CFIndex>(bundle.string().size()), true);
  CFPlugInRef plugin = CFPlugInCreate(nullptr, url);
  CFRelease(url);
  ASSERT_NE(plugin, nullptr);
  EXPECT_EQ(Text(CFBundleGetIdentifier(CFPlugInGetBundle(plugin))), RDM_MICROPHONE_BUNDLE_ID);
  CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugin);
  ASSERT_NE(factories, nullptr);
  ASSERT_EQ(CFArrayGetCount(factories), 1);
  auto d = static_cast<AudioServerPlugInDriverRef>(CFPlugInInstanceCreate(
      nullptr, static_cast<CFUUIDRef>(CFArrayGetValueAtIndex(factories, 0)), kAudioServerPlugInTypeUUID));
  ASSERT_NE(d, nullptr);
  static Host host;
  EXPECT_EQ((*d)->Initialize(d, &host.face), kOk);
  const Address list{kAudioPlugInPropertyDeviceList, kGlobal, 0};
  UInt32 size = 0;
  EXPECT_EQ((*d)->GetPropertyDataSize(d, kAudioObjectPlugInObject, 0, &list, 0, nullptr, &size), kOk);
  EXPECT_EQ(size, sizeof(AudioObjectID));  // the feed
  CFRelease(factories);
  fs::remove_all(dir);
}

}  // namespace
