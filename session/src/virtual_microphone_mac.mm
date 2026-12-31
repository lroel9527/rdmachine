// The devices of RDMachine Microphone.driver for VirtualMicrophone
// (docs/microphone.md, 5).
//
// The device asks for its next samples on a real-time thread. There the voice
// is only copied: taking it out of the jitter buffer and decoding it is work
// for a thread of its own, which keeps a little more than one cycle ready.
#import <AppKit/AppKit.h>
#include <CoreAudio/CoreAudio.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/semaphore.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "devices.h"
#include "microphone_ids.h"
#include "rdmachine/session/virtual_microphone.h"

namespace rdm {
namespace {

using microphone::Device;

constexpr size_t kSpare = 480;   // 10 ms more than one cycle: for a thread that wakes late
constexpr double kStalledS = 2;  // the device asked for nothing this long: it is dead

double UptimeSeconds() {
  static const mach_timebase_info_data_t t = [] {
    mach_timebase_info_data_t b;
    mach_timebase_info(&b);
    return b;
  }();
  return static_cast<double>(mach_absolute_time()) * t.numer / t.denom / 1e9;
}

class DriverMicrophone final : public MicrophoneDevice {
 public:
  explicit DriverMicrophone(Callbacks cb) : cb_(std::move(cb)) {
    semaphore_create(mach_task_self(), &wake_, SYNC_POLICY_FIFO, 0);
    queue_ = dispatch_queue_create("org.rdmachine.microphone.changes", DISPATCH_QUEUE_SERIAL);
    changed_ = ^(UInt32, const AudioObjectPropertyAddress*) { cb_.changed(); };
    Listen(kAudioObjectSystemObject, kAudioHardwarePropertyDevices, true);
    Listen(kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted, true);
    reader_ = std::thread([this] { Reader(); });
  }
  ~DriverMicrophone() override {
    Stop();
    Watch(kAudioObjectUnknown);
    Listen(kAudioObjectSystemObject, kAudioHardwarePropertyDevices, false);
    Listen(kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted, false);
    dispatch_sync(queue_, ^{});  // one under way finishes
    done_ = true;
    semaphore_signal(wake_);
    reader_.join();
    semaphore_destroy(mach_task_self(), wake_);
  }

  bool Present() override { return microphone::Find(Device::kFeed) != kAudioObjectUnknown; }

  bool Start(std::string* why) override {
    asked_ = UptimeSeconds();
    feed_ = microphone::StartOurs(Device::kFeed, &Feed, this, &proc_, why);
    return feed_ != kAudioObjectUnknown;
  }
  void Stop() override {
    if (feed_ == kAudioObjectUnknown) return;
    microphone::StopOurs(feed_, proc_);
    feed_ = kAudioObjectUnknown;
    proc_ = nullptr;
  }
  bool Running() override {
    return feed_ != kAudioObjectUnknown && microphone::Find(Device::kFeed) == feed_ && UptimeSeconds() - asked_ < kStalledS;
  }

  bool Recording() override {
    Watch(microphone::Find(Device::kMicrophone));
    return microphone::IsRecorded(microphone_);
  }
  std::string Recorders() override {
    std::string who;
    @autoreleasepool {
      for (const auto& r : microphone::Recorders(microphone_)) {
        NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:r.pid];
        const std::string name = app.localizedName.length ? app.localizedName.UTF8String
                                 : r.bundle_id.empty()    ? "process " + std::to_string(r.pid)
                                                          : r.bundle_id;
        if (who.find(name) == std::string::npos) who += (who.empty() ? "" : ", ") + name;
      }
    }
    return who;
  }

  void Sound(bool on) override {
    if (on && !sound_.load(std::memory_order_relaxed)) recordings_.fetch_add(1, std::memory_order_relaxed);
    sound_.store(on, std::memory_order_release);
  }

 private:
  // Real time.
  static OSStatus Feed(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*, const AudioTimeStamp*, AudioBufferList* out,
                       const AudioTimeStamp*, void* user) {
    auto* m = static_cast<DriverMicrophone*>(user);
    m->asked_.store(UptimeSeconds(), std::memory_order_relaxed);
    if (!out || out->mNumberBuffers < 1) return noErr;
    auto* p = static_cast<float*>(out->mBuffers[0].mData);
    const size_t n = out->mBuffers[0].mDataByteSize / sizeof(float);
    const size_t w = m->written_.load(std::memory_order_acquire);
    size_t r = m->taken_.load(std::memory_order_relaxed), i = 0;
    if (m->sound_.load(std::memory_order_acquire)) {
      for (; i < n && r != w; ++i, ++r) p[i] = m->ring_[r % kRing];
      m->cycle_.store(n, std::memory_order_relaxed);
      semaphore_signal(m->wake_);
    } else {
      r = w;  // what is left of the last recording
    }
    m->taken_.store(r, std::memory_order_release);
    std::memset(p + i, 0, (n - i) * sizeof(float));
    return noErr;
  }

  void Reader() {
    pthread_setname_np("rdmachine microphone");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    std::vector<float> piece(kRing, 0.0f);
    uint32_t recording = 0;
    for (;;) {
      semaphore_wait(wake_);
      if (done_) return;
      if (!sound_.load(std::memory_order_acquire)) continue;
      if (const uint32_t now = recordings_.load(std::memory_order_relaxed); now != recording) {
        recording = now;  // the spare is silence at first: it is not taken from the client's sound
        std::fill_n(piece.begin(), kSpare, 0.0f);
        Put(piece.data(), kSpare);
      }
      // A cycle's worth in one go, which is what the jitter buffer reckons with.
      const size_t wanted = std::min(cycle_.load(std::memory_order_relaxed) + kSpare, kRing);
      const size_t ready = written_.load(std::memory_order_relaxed) - taken_.load(std::memory_order_acquire);
      if (ready >= wanted) continue;
      cb_.read(piece.data(), wanted - ready);
      Put(piece.data(), wanted - ready);
    }
  }
  // The reader thread; there is room.
  void Put(const float* p, size_t n) {
    const size_t w = written_.load(std::memory_order_relaxed);
    n = std::min(n, kRing - (w - taken_.load(std::memory_order_acquire)));
    for (size_t i = 0; i < n; ++i) ring_[(w + i) % kRing] = p[i];
    written_.store(w + n, std::memory_order_release);
  }

  void Listen(AudioObjectID id, AudioObjectPropertySelector what, bool on) {
    const AudioObjectPropertyAddress a{what, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (on) AudioObjectAddPropertyListenerBlock(id, &a, queue_, changed_);
    else AudioObjectRemovePropertyListenerBlock(id, &a, queue_, changed_);
  }
  // The microphone comes and goes, each time as another object.
  void Watch(AudioObjectID microphone) {
    if (microphone == microphone_) return;
    if (microphone_ != kAudioObjectUnknown) Listen(microphone_, kAudioDevicePropertyDeviceIsRunningSomewhere, false);
    microphone_ = microphone;
    if (microphone_ != kAudioObjectUnknown) Listen(microphone_, kAudioDevicePropertyDeviceIsRunningSomewhere, true);
  }

  const Callbacks cb_;
  dispatch_queue_t queue_;
  AudioObjectPropertyListenerBlock changed_;
  AudioObjectID feed_ = kAudioObjectUnknown, microphone_ = kAudioObjectUnknown;
  AudioDeviceIOProcID proc_ = nullptr;
  std::atomic<double> asked_{0};  // when the device last asked for sound

  // One writer (the reader thread), one reader (the device). 171 ms.
  static constexpr size_t kRing = 8192;
  std::vector<float> ring_ = std::vector<float>(kRing);
  std::atomic<size_t> written_{0}, taken_{0}, cycle_{512};
  std::atomic<bool> sound_{false}, done_{false};
  std::atomic<uint32_t> recordings_{0};
  semaphore_t wake_ = 0;
  std::thread reader_;
};

}  // namespace

MicrophoneDeviceFactory SystemMicrophoneDevice() {
  return [](MicrophoneDevice::Callbacks cb) { return std::make_unique<DriverMicrophone>(std::move(cb)); };
}

}  // namespace rdm
