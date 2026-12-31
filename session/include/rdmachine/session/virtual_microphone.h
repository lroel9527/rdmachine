#pragma once
// "RDMachine 麦克风", the microphone that applications on this Mac record the
// client's voice from (docs/microphone.md, 5). Like a USB microphone that is
// plugged in while a client offers its own and pulled out when it goes.
//
// One object for the life of the process, across sessions and changes of the
// settings (as ImeBridge). It has a thread of its own for everything that may
// take a while: whoever calls it from a session waits for nothing.
//
// On demand: the client is told when an application starts to record, and
// opens its microphone only then; when none records any more it is told so and
// closes it.
//
// Nothing here can come out of a speaker: the one device it starts is the
// driver's own hidden one (microphone/devices.h).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "rdmachine/microphone_wire.h"

namespace rdm {

// What the driver gives. All calls come from one thread (VirtualMicrophone's).
class MicrophoneDevice {
 public:
  struct Callbacks {
    // The sound that goes in next: fills `mono` (48 kHz) with exactly `frames`
    // samples. On a thread of the device's own, not a real-time one, and only
    // while Sound(true).
    std::function<void(float* mono, size_t frames)> read;
    // Something may be different: the driver, or who records. Any thread.
    std::function<void()> changed;
  };
  virtual ~MicrophoneDevice() = default;
  // The driver is installed and macOS has loaded it.
  virtual bool Present() = 0;
  // Starts to feed it: applications see the microphone. False with *why.
  virtual bool Start(std::string* why) = 0;
  // The microphone goes.
  virtual void Stop() = 0;
  // Started, and still going: false after macOS's sound service restarted.
  virtual bool Running() = 0;
  // An application records from it; which ones, as the user knows them
  // (empty: macOS does not say, or not yet).
  virtual bool Recording() = 0;
  virtual std::string Recorders() = 0;
  // What goes in: `read`'s sound, or silence (at first).
  virtual void Sound(bool on) = 0;
};

using MicrophoneDeviceFactory = std::function<std::unique_ptr<MicrophoneDevice>(MicrophoneDevice::Callbacks)>;

// macOS: the devices of RDMachine Microphone.driver.
MicrophoneDeviceFactory SystemMicrophoneDevice();

struct VirtualMicrophoneTiming {
  // An application that stops recording often starts again at once (it
  // changed a setting): the client's microphone stays open this long.
  std::chrono::milliseconds stop_after{1000};
  // The client that was cut off is back: this long for it to offer its
  // microphone again before the one that was kept goes.
  std::chrono::milliseconds offer_within{5000};
  std::chrono::milliseconds look{1000};   // for what macOS did not tell of
  std::chrono::milliseconds retry{2000};  // a device that does not start
  std::chrono::milliseconds tell{200};    // a client that is not connected yet
};

class VirtualMicrophone {
 public:
  // Without a factory this process has no microphone to give (the login
  // window): it only tells clients so.
  VirtualMicrophone(MicrophoneDeviceFactory factory, std::function<void(const std::string&)> log, VirtualMicrophoneTiming timing = {});
  ~VirtualMicrophone();  // the microphone goes
  VirtualMicrophone(const VirtualMicrophone&) = delete;
  VirtualMicrophone& operator=(const VirtualMicrophone&) = delete;

  struct Session {
    // This session's client gets none, and this is what it is told (kOff,
    // kLoginWindow).
    std::optional<MicrophoneState> refused;
    // The client's voice, exactly `frames` samples; how many were sound
    // (rda_host_read_voice).
    std::function<size_t(float* mono, size_t frames)> read;
    // Says the state to the client. False: it is not connected yet, and is
    // told again soon.
    std::function<bool(MicrophoneState)> tell;
  };
  void Begin(Session session);
  // From the client.
  void Offer(const MicrophoneOffer& offer);
  // The session ends; neither of its functions runs any more once this
  // returns. keep: the client was cut off and may be back: its microphone
  // stays for this long, silent, so that a meeting does not lose it.
  void End(std::chrono::milliseconds keep);
  // One that is kept goes now (someone at this computer wants it back).
  void Release();

  struct Status {
    std::optional<MicrophoneState> state;  // what the session's client is told; none without a session
    std::string problem;                   // MicrophoneOffer::problem
    std::string recorders;                 // while kRecording; may be empty
  };
  Status status() const;

 private:
  using Clock = std::chrono::steady_clock;

  void Loop();
  // One step of the device after what is wanted. Loop's thread, without mu_.
  void Follow(bool want, bool offered, Clock::time_point now);
  std::optional<MicrophoneState> StateLocked() const;
  void Tell(MicrophoneState state, uint64_t session);
  void Read(float* mono, size_t frames);
  void Poke();
  void Log(const std::string& line);

  const MicrophoneDeviceFactory factory_;
  const std::function<void(const std::string&)> log_;
  const VirtualMicrophoneTiming timing_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false, poked_ = false;
  std::optional<Session> session_;
  uint64_t session_id_ = 0;  // another one with every Begin and End
  MicrophoneOffer offer_;
  std::optional<MicrophoneState> told_;
  Clock::time_point keep_until_{};
  Status status_;
  // Written by the loop's thread, under mu_.
  bool present_ = false, fed_ = false, recording_ = false;
  std::string recorders_;

  std::mutex tell_mu_;  // held while Session::tell runs; taken before mu_
  std::mutex read_mu_;  // held while Session::read runs
  std::function<size_t(float*, size_t)> read_;
  std::atomic<Clock::time_point> heard_{};  // this recording's first sound from the client

  // The loop's thread only.
  std::unique_ptr<MicrophoneDevice> device_;
  Clock::time_point retry_at_{}, recording_since_{}, quiet_since_{};
  std::string said_;       // why it does not start, as logged last
  bool said_use_ = false, said_heard_ = false;  // who records, and since when the client is heard, is in the log
  std::thread thread_;
};

}  // namespace rdm
