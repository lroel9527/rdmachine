#pragma once
// Client side: this computer's microphone, one for all sessions of the
// process (docs/microphone.md, 6). Open while an application on at least one
// of the servers records, and closed altogether otherwise: nothing is kept
// open or prepared in between.
//
// Opening and closing take a while and have a thread of their own; whoever
// listens or leaves waits for neither.
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <rdaccel/rdaccel.h>

namespace rdm {

class SharedMicrophone {
 public:
  // 48 kHz, one channel; on the microphone's thread (not a real-time one).
  using SoundFn = std::function<void(const float* mono, size_t frames, uint64_t capture_time_us)>;

  // test_signal: a computed signal instead of the microphone, which is never
  // opened (the command-line client; also with RDACCEL_AUDIO_NULL_INPUT=1).
  explicit SharedMicrophone(std::function<void(const std::string&)> log, bool test_signal = false);
  ~SharedMicrophone();
  SharedMicrophone(const SharedMicrophone&) = delete;
  SharedMicrophone& operator=(const SharedMicrophone&) = delete;

  // `who` hears it from now on; the first one opens it.
  void Listen(const void* who, SoundFn sound);
  // ... and no more once this returns; the last one closes it.
  void Leave(const void* who);
  // Takes what this computer plays out of it (on at first). Opens it anew.
  void SetCancelEcho(bool on);
  // state 0: it is closed.
  rda_microphone_status status() const;

 private:
  void Loop();
  static void OnSound(void* user, const float* mono, size_t frames, uint64_t capture_time_us);

  const std::function<void(const std::string&)> log_;
  const bool test_signal_;

  std::mutex mu_;  // held while a listener runs; guards the fields below
  std::condition_variable cv_;
  std::map<const void*, SoundFn> listeners_;
  bool cancel_echo_ = true, stop_ = false;

  mutable std::mutex open_mu_;  // guards open_ against its being closed
  rda_microphone* open_ = nullptr;

  std::thread thread_;
};

// The microphone's numbers in words, for the log: how long until its first
// sound, the levels, whether the echo is taken out.
std::string DescribeMicrophone(const rda_microphone_status& s);

}  // namespace rdm
