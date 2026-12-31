#pragma once
// The sound on its way through the driver (docs/microphone.md, 4.2): what is
// written for a position on the time line is what is read at that position.
// Both devices count positions on the same clock, so nothing has to be
// lined up between them.
//
// Wherever nobody wrote there is silence: before the first sample, in a gap,
// after the last one. Old sound never comes out a second time.
//
// One thread writes and one reads, both real-time threads of macOS's sound
// service: no locks, no allocation, nothing that waits.
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace rdm::microphone {

class SampleStore {
 public:
  static constexpr int64_t kFrames = 65536;  // 1.4 s at 48 kHz; a power of two

  void Write(int64_t at, const float* samples, uint32_t n) {
    if (at < 0 || n > kFrames) return;
    const int64_t before = end_.load(std::memory_order_relaxed);  // only this thread moves it
    const int64_t end = std::max(before, at + n);
    // Said before anything is overwritten, for a reader that is far behind.
    claimed_.store(end, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    for (int64_t i = std::max(before, end - kFrames); i < at; ++i) Put(i, 0.0f);  // nobody wrote here
    for (uint32_t i = 0; i < n; ++i) {
      if (at + i >= end - kFrames) Put(at + i, InRange(samples[i]));
    }
    end_.store(end, std::memory_order_release);
  }

  void Read(int64_t at, float* out, uint32_t n) const {
    const int64_t end = end_.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i) {
      const int64_t pos = at + i;
      const bool kept = pos >= 0 && pos < end && pos >= end - kFrames;
      out[i] = kept ? ring_[Slot(pos)].load(std::memory_order_relaxed) : 0.0f;
    }
    // What was overwritten while it was read is silence too, not a mixture.
    std::atomic_thread_fence(std::memory_order_acquire);
    const int64_t oldest = claimed_.load(std::memory_order_relaxed) - kFrames;
    if (at < oldest) std::fill_n(out, std::min<int64_t>(n, oldest - at), 0.0f);
  }

 private:
  static size_t Slot(int64_t pos) { return static_cast<size_t>(pos & (kFrames - 1)); }
  void Put(int64_t pos, float v) { ring_[Slot(pos)].store(v, std::memory_order_relaxed); }
  // A microphone gives samples within +-1, whatever was put in.
  static float InRange(float v) { return v >= -1.0f ? std::min(v, 1.0f) : v < -1.0f ? -1.0f : 0.0f; }

  std::atomic<float> ring_[kFrames] = {};
  std::atomic<int64_t> claimed_{0};  // written, or being written, up to here
  std::atomic<int64_t> end_{0};      // written up to here
};

}  // namespace rdm::microphone
