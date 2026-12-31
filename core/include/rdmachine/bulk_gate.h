#pragma once
// How much this side hands to rdaccel's bulk channel at a time (docs/protocol.md, "节奏").
//
// The channel lies below the picture and rdaccel's congestion control sets its speed; whatever has been
// handed over is on its way for good. So only what it drains in about a tenth of a second waits there: enough
// to keep it busy between two looks, and a cancelled paste is off the path at once, also on a slow one.
#include <algorithm>
#include <cstdint>

namespace rdm {

class BulkGate {
 public:
  static constexpr int64_t kLeast = 64 * 1024, kMost = 1 << 20;
  static constexpr uint64_t kLookUs = 10'000;  // how often to look while there is something to send

  // At the start of a round: `queued` bytes wait in the transport (-1: it does not say; then what is not
  // acknowledged stands for it).
  void Look(uint64_t now_us, int64_t queued, uint64_t unacked) {
    queued_ = queued >= 0 ? queued : static_cast<int64_t>(unacked);
    if (queued >= 0 && left_ > 0 && now_us > looked_us_) {
      const double drained = static_cast<double>(std::max<int64_t>(0, left_ - queued_));
      const double dt = static_cast<double>(std::min<uint64_t>(now_us - looked_us_, 1'000'000));
      rate_ += std::min(1.0, dt / 100'000) * (drained / dt - rate_);
      // Run dry: it could have taken more than was there, how much more is not known.
      target_ = queued_ == 0 ? std::min(2 * target_, kMost)
                             : std::clamp(static_cast<int64_t>(rate_ * 100'000), kLeast, kMost);
    } else if (queued < 0) {
      target_ = kMost;
    }
    looked_us_ = now_us;
    left_ = queued_;
  }
  bool Open() const { return queued_ < target_; }
  void Sent(size_t bytes) { left_ = queued_ += static_cast<int64_t>(bytes); }
  int64_t queued() const { return queued_; }

 private:
  int64_t queued_ = 0, left_ = 0;  // now; when it was last looked at, with what was sent then
  int64_t target_ = 256 * 1024;
  double rate_ = 0;  // bytes per microsecond
  uint64_t looked_us_ = 0;
};

}  // namespace rdm
