#pragma once
// RDMachine Microphone.driver as VirtualMicrophone sees it, without it: tests
// touch no sound device (docs/microphone.md, M5).
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rdmachine/session/virtual_microphone.h"

namespace rdm_test {

struct FakeDriver {
  std::atomic<bool> installed{true}, starts{true};
  std::atomic<bool> started{false}, sound{false}, recorded{false}, lost{false};
  std::atomic<int> start_count{0};
  std::string recorder = "Meeting";
  std::mutex mu;
  rdm::MicrophoneDevice::Callbacks cb;

  // An application starts to record, or stops; macOS says so.
  void Record(bool on) {
    recorded = on;
    Changed();
  }
  void Changed() {
    std::lock_guard l(mu);
    if (cb.changed) cb.changed();
  }
  // What the application hears in the next `frames` samples.
  std::vector<float> Hear(size_t frames) {
    std::vector<float> v(frames, 0.0f);
    std::lock_guard l(mu);
    if (started && sound && cb.read) cb.read(v.data(), frames);
    return v;
  }
  rdm::MicrophoneDeviceFactory Factory();
};

class FakeMicrophoneDevice final : public rdm::MicrophoneDevice {
 public:
  FakeMicrophoneDevice(FakeDriver& d, Callbacks cb) : d_(d) {
    std::lock_guard l(d_.mu);
    d_.cb = std::move(cb);
  }
  ~FakeMicrophoneDevice() override {
    std::lock_guard l(d_.mu);
    d_.cb = {};
    d_.started = false;
  }
  bool Present() override { return d_.installed; }
  bool Start(std::string* why) override {
    ++d_.start_count;
    d_.lost = false;
    if (!d_.starts) *why = "a test";
    d_.started = d_.starts.load();
    return d_.started;
  }
  void Stop() override { d_.started = false; }
  bool Running() override { return d_.started && d_.installed && !d_.lost; }
  bool Recording() override { return d_.started && d_.recorded; }
  std::string Recorders() override { return Recording() ? d_.recorder : ""; }
  void Sound(bool on) override { d_.sound = on; }

 private:
  FakeDriver& d_;
};

inline rdm::MicrophoneDeviceFactory FakeDriver::Factory() {
  return [this](rdm::MicrophoneDevice::Callbacks cb) { return std::make_unique<FakeMicrophoneDevice>(*this, std::move(cb)); };
}

}  // namespace rdm_test
