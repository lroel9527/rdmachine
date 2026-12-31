// What this Mac sees of a session, gathered for the server's log
// (rdmachine/client_report.h, docs/protocol.md "客户端的情况"): the window says
// what happens and when, the book says when there is something to report. No
// clock and no AppKit of its own. Main thread.
#pragma once
#include <cstdint>
#include <optional>

#include "rdmachine/client_report.h"

namespace rdmclient {

class ReportBook {
 public:
  static constexpr int64_t kEveryMs = 60'000;
  // Sooner when something went wrong: whoever looks for it wants the time.
  static constexpr int64_t kSoonMs = 10'000;

  // What is counted elsewhere, from some start on. A count that goes back
  // started over (the session moved to another picture connection).
  struct Counts {
    uint64_t came = 0;  // pictures from the network
    uint64_t decode_errors = 0, keyframes = 0;
  };

  // A session starts.
  void Start(int64_t now_ms, const Counts& counts);
  // A picture is on the screen, `late` ms after it came.
  void Shown(double late);
  // ... and enlarging it took that long.
  void Enlarged(double ms);
  // A picture answered an input on a still screen, after that long.
  void Answered(double ms);
  // Nothing was heard from the server for `already_ms` (on), or it is heard
  // again (off).
  void Silent(bool on, int64_t now_ms, int64_t already_ms = 0);

  // Asked every second or so: what to report now, if it is time and there is
  // anything. `last`: the session ends, it is time.
  std::optional<rdm::ClientReport::Seen> Take(int64_t now_ms, const Counts& counts, bool last = false);

 private:
  int64_t since_ms_ = 0;
  Counts said_;  // up to the last report
  uint64_t shown_ = 0;
  double late_sum_ = 0, latest_ = 0, enlarging_ = 0;
  uint64_t answers_ = 0;
  double answer_sum_ = 0, slowest_ = 0;
  std::optional<int64_t> silent_since_ms_;
  uint64_t silences_ = 0;
  double silent_s_ = 0;
};

}  // namespace rdmclient
