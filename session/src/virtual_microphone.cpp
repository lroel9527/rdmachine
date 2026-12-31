#include "rdmachine/session/virtual_microphone.h"

#include <algorithm>
#include <vector>

namespace rdm {
namespace {

std::string Seconds(std::chrono::steady_clock::duration d) {
  return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(d).count()) + " s";
}

}  // namespace

VirtualMicrophone::VirtualMicrophone(MicrophoneDeviceFactory factory, std::function<void(const std::string&)> log,
                                     VirtualMicrophoneTiming timing)
    : factory_(std::move(factory)), log_(std::move(log)), timing_(timing) {
  thread_ = std::thread([this] { Loop(); });
}

VirtualMicrophone::~VirtualMicrophone() {
  {
    std::lock_guard lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

void VirtualMicrophone::Log(const std::string& line) {
  if (log_) log_("microphone: " + line);
}

void VirtualMicrophone::Poke() {
  {
    std::lock_guard lock(mu_);
    poked_ = true;
  }
  cv_.notify_all();
}

void VirtualMicrophone::Begin(Session session) {
  {
    std::lock_guard read(read_mu_);
    read_ = session.refused ? nullptr : session.read;
  }
  std::lock_guard lock(mu_);
  session_ = std::move(session);
  ++session_id_;
  offer_ = {};
  told_.reset();
  keep_until_ = std::min(keep_until_, Clock::now() + timing_.offer_within);
  poked_ = true;
  cv_.notify_all();
}

void VirtualMicrophone::Offer(const MicrophoneOffer& offer) {
  std::lock_guard lock(mu_);
  if (!session_ || session_->refused || offer_ == offer) return;
  if (offer.on != offer_.on) Log(offer.on ? "the client offers its own" : "the client offers it no more");
  if (offer.problem != offer_.problem && !offer.problem.empty()) Log("the client's gives no sound: " + offer.problem);
  offer_ = offer;
  keep_until_ = {};  // it has said what it wants
  poked_ = true;
  cv_.notify_all();
}

void VirtualMicrophone::End(std::chrono::milliseconds keep) {
  {
    std::lock_guard lock(mu_);
    if (!session_) return;
    // (still kept from the session before: it is no reason to keep it longer)
    keep_until_ = keep.count() > 0 && offer_.on ? Clock::now() + keep : keep.count() > 0 ? keep_until_ : Clock::time_point{};
    session_.reset();
    ++session_id_;
    offer_ = {};
    told_.reset();
    poked_ = true;
  }
  cv_.notify_all();
  { std::lock_guard tell(tell_mu_); }  // one under way finishes
  std::lock_guard read(read_mu_);
  read_ = nullptr;
}

void VirtualMicrophone::Release() {
  std::lock_guard lock(mu_);
  keep_until_ = {};
  poked_ = true;
  cv_.notify_all();
}

VirtualMicrophone::Status VirtualMicrophone::status() const {
  std::lock_guard lock(mu_);
  Status s;
  s.state = StateLocked();
  s.problem = offer_.problem;
  if (s.state == MicrophoneState::kRecording) s.recorders = recorders_;
  return s;
}

std::optional<MicrophoneState> VirtualMicrophone::StateLocked() const {
  if (!session_) return std::nullopt;
  if (session_->refused) return session_->refused;
  if (!present_) return MicrophoneState::kNoDriver;
  if (!offer_.on) return MicrophoneState::kAvailable;
  if (!fed_) return MicrophoneState::kNoDriver;  // it does not start; why is in the log
  return recording_ ? MicrophoneState::kRecording : MicrophoneState::kReady;
}

// The device's thread.
void VirtualMicrophone::Read(float* mono, size_t frames) {
  bool first = false;
  {
    std::lock_guard read(read_mu_);
    if (!read_) std::fill_n(mono, frames, 0.0f);
    else first = read_(mono, frames) > 0 && heard_.load() == Clock::time_point{};
  }
  if (!first) return;
  heard_ = Clock::now();
  Poke();
}

void VirtualMicrophone::Follow(bool want, bool offered, Clock::time_point now) {
  if (!device_ && factory_) {
    MicrophoneDevice::Callbacks cb;
    cb.read = [this](float* mono, size_t frames) { Read(mono, frames); };
    cb.changed = [this] { Poke(); };
    device_ = factory_(std::move(cb));
  }
  bool fed = fed_, recording = recording_;
  std::string recorders = recorders_;
  if (fed && !(want && device_->Running())) {
    device_->Stop();
    fed = false;
    Log(want ? "macOS's sound service let go of it" : "\"RDMachine 麦克风\" is gone");
  }
  const bool present = device_ && device_->Present();
  if (want && !fed && present && now >= retry_at_) {
    std::string why;
    fed = device_->Start(&why);
    if (fed) Log("\"RDMachine 麦克风\" is there");
    else if (why != said_) Log("it does not start: " + why);
    said_ = why;
    if (!fed) retry_at_ = now + timing_.retry;
  } else if (want && !present && said_.empty()) {
    said_ = "no driver";
    Log("its driver is not installed, or macOS has not loaded it");
  }
  if (!want) said_.clear();

  if (fed && device_->Recording()) {
    quiet_since_ = {};
    if (!recording) {
      recording = true;
      recording_since_ = now;
      said_use_ = said_heard_ = false;
      // What still came after the last recording is not the start of this one.
      std::vector<float> old(480);
      std::lock_guard read(read_mu_);
      for (int i = 0; read_ && i < 500 && read_(old.data(), old.size()) > 0; ++i) {
      }
      heard_ = Clock::time_point{};
    }
    if (const auto heard = heard_.load(); !said_heard_ && heard != Clock::time_point{}) {
      said_heard_ = true;
      Log("the client is heard, " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(heard - recording_since_).count()) +
          " ms after the recording began");
    }
    recorders = device_->Recorders();
    if (!said_use_ && (!recorders.empty() || now - recording_since_ >= timing_.look)) {
      said_use_ = true;
      Log("in use by " + (recorders.empty() ? std::string("an application macOS does not name") : recorders));
    }
  } else if (recording) {
    if (quiet_since_ == Clock::time_point{}) quiet_since_ = now;
    if (!fed || now - quiet_since_ >= timing_.stop_after) {
      recording = false;
      Log("not in use any more, after " + Seconds(quiet_since_ - recording_since_));
    }
  }
  if (device_) device_->Sound(recording && offered);

  std::lock_guard lock(mu_);
  present_ = present;
  fed_ = fed;
  recording_ = recording;
  recorders_ = std::move(recorders);
}

void VirtualMicrophone::Tell(MicrophoneState state, uint64_t session) {
  std::lock_guard telling(tell_mu_);  // End() waits for it
  std::function<bool(MicrophoneState)> tell;
  {
    std::lock_guard lock(mu_);
    if (session_ && session_id_ == session) tell = session_->tell;
  }
  const bool heard = tell && tell(state);
  std::lock_guard lock(mu_);
  if (heard && session_id_ == session) told_ = state;
}

void VirtualMicrophone::Loop() {
  std::unique_lock lock(mu_);
  while (!stop_) {
    poked_ = false;
    auto now = Clock::now();
    const bool offered = session_ && !session_->refused && offer_.on;
    if (session_ && session_->refused) keep_until_ = {};
    const bool want = offered || now < keep_until_;
    // Idle without a session: nobody to tell, nothing to feed.
    if (session_ || want || fed_) {
      lock.unlock();
      Follow(want, offered, now);
      lock.lock();
      const auto state = StateLocked();
      if (state && told_ != state) {
        const uint64_t id = session_id_;
        lock.unlock();
        Tell(*state, id);
        lock.lock();
      }
    }
    if (stop_ || poked_) continue;
    if (!session_ && !fed_) {
      cv_.wait(lock, [this] { return stop_ || poked_; });
      continue;
    }
    now = Clock::now();
    auto next = now + timing_.look;
    if (keep_until_ > now) next = std::min(next, keep_until_);
    if (recording_ && quiet_since_ != Clock::time_point{}) next = std::min(next, quiet_since_ + timing_.stop_after);
    if (recording_ && !said_use_) next = std::min(next, now + timing_.look / 10);  // the name follows a little later
    if (const auto state = StateLocked(); state && told_ != state) next = std::min(next, now + timing_.tell);
    cv_.wait_until(lock, next, [this] { return stop_ || poked_; });
  }
  lock.unlock();
  if (device_ && fed_) device_->Stop();
  device_.reset();
}

}  // namespace rdm
