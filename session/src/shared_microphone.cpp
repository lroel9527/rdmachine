#include "rdmachine/session/shared_microphone.h"

#include <chrono>
#include <cstdio>
#include <utility>

namespace rdm {

SharedMicrophone::SharedMicrophone(std::function<void(const std::string&)> log, bool test_signal)
    : log_(std::move(log)), test_signal_(test_signal) {
  thread_ = std::thread([this] { Loop(); });
}

SharedMicrophone::~SharedMicrophone() {
  {
    std::lock_guard lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

void SharedMicrophone::Listen(const void* who, SoundFn sound) {
  std::lock_guard lock(mu_);
  listeners_[who] = std::move(sound);
  cv_.notify_all();
}

void SharedMicrophone::Leave(const void* who) {
  std::lock_guard lock(mu_);
  if (listeners_.erase(who)) cv_.notify_all();
}

void SharedMicrophone::SetCancelEcho(bool on) {
  std::lock_guard lock(mu_);
  cancel_echo_ = on;
  cv_.notify_all();
}

rda_microphone_status SharedMicrophone::status() const {
  rda_microphone_status s{};
  s.struct_size = sizeof(s);
  std::lock_guard lock(open_mu_);
  if (open_ && rda_microphone_get_status(open_, &s) != RDA_OK) s = rda_microphone_status{};
  return s;
}

void SharedMicrophone::OnSound(void* user, const float* mono, size_t frames, uint64_t capture_time_us) {
  auto* m = static_cast<SharedMicrophone*>(user);
  std::lock_guard lock(m->mu_);  // Leave() waits for it
  for (const auto& [who, sound] : m->listeners_) sound(mono, frames, capture_time_us);
}

void SharedMicrophone::Loop() {
  const auto log = [this](const std::string& line) {
    if (log_) log_("microphone: " + line);
  };
  bool cancels = false;  // what it was opened with
  std::unique_lock lock(mu_);
  for (;;) {
    const bool wanted = !stop_ && !listeners_.empty();
    const bool cancel = cancel_echo_;
    if (open_ && (!wanted || cancels != cancel)) {
      lock.unlock();
      const std::string how = DescribeMicrophone(status());
      rda_microphone* old;
      {
        std::lock_guard open(open_mu_);
        old = std::exchange(open_, nullptr);
      }
      rda_microphone_close(old);
      log("closed (" + how + ")");
      lock.lock();
    } else if (!open_ && wanted) {
      lock.unlock();
      rda_microphone_config c;
      rda_microphone_config_default(&c);
      c.source = test_signal_ ? RDA_MICROPHONE_TEST : RDA_MICROPHONE_DEVICE;
      c.cancel_echo = cancel ? 1 : 0;
      c.user = this;
      c.on_sound = &SharedMicrophone::OnSound;
      rda_microphone* m = nullptr;
      const rda_status st = rda_microphone_open(&c, &m);
      const std::string why = st == RDA_OK ? "" : rda_last_error();
      {
        std::lock_guard open(open_mu_);
        open_ = m;
      }
      cancels = cancel;
      log(st == RDA_OK ? "open, an application over there records" : "cannot be opened: " + why);
      lock.lock();
      if (st != RDA_OK) cv_.wait_for(lock, std::chrono::seconds(2), [this] { return stop_ || listeners_.empty(); });
    } else if (stop_) {
      return;
    } else {
      cv_.wait(lock, [&] {
        return stop_ || (open_ != nullptr) != !listeners_.empty() || (open_ && cancels != cancel_echo_);
      });
    }
  }
}

std::string DescribeMicrophone(const rda_microphone_status& s) {
  if (s.start_ms < 0) {
    return std::string("no sound came") + (s.message[0] ? std::string(": ") + s.message : std::string());
  }
  char b[240];
  std::snprintf(b, sizeof b, "first sound after %d ms, %.0f dBFS in the first 5 s", s.start_ms, s.first_level_db);
  std::string out = b;
  if (s.level_db > -120) {  // (it was open for longer than that)
    std::snprintf(b, sizeof b, ", %.0f after", s.level_db);
    out += b;
  }
  out += "; ";
  if (s.cancels_echo) out += "echo cancelled since " + std::to_string(s.cancel_start_ms) + " ms";
  else out += std::string("echo not cancelled") + (s.message[0] ? std::string(": ") + s.message : std::string());
  return out;
}

}  // namespace rdm
