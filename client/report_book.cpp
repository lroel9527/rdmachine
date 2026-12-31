#include "report_book.h"

#include <algorithm>

namespace rdmclient {

void ReportBook::Start(int64_t now_ms, const Counts& counts) {
  *this = ReportBook();
  since_ms_ = now_ms;
  said_ = counts;
}

void ReportBook::Shown(double late) {
  ++shown_;
  late_sum_ += late;
  latest_ = std::max(latest_, late);
}

void ReportBook::Enlarged(double ms) { enlarging_ = std::max(enlarging_, ms); }

void ReportBook::Answered(double ms) {
  ++answers_;
  answer_sum_ += ms;
  slowest_ = std::max(slowest_, ms);
}

void ReportBook::Silent(bool on, int64_t now_ms, int64_t already_ms) {
  if (on) {
    silent_since_ms_ = now_ms - already_ms;
  } else if (silent_since_ms_) {
    ++silences_;
    silent_s_ = std::max(silent_s_, static_cast<double>(now_ms - *silent_since_ms_) / 1000.0);
    silent_since_ms_.reset();
  }
}

std::optional<rdm::ClientReport::Seen> ReportBook::Take(int64_t now_ms, const Counts& counts, bool last) {
  auto more = [](uint64_t now, uint64_t said) { return now >= said ? now - said : now; };
  rdm::ClientReport::Seen r;
  r.came = more(counts.came, said_.came);
  r.decode_errors = more(counts.decode_errors, said_.decode_errors);
  r.keyframes = more(counts.keyframes, said_.keyframes);
  const int64_t passed = now_ms - since_ms_;
  const bool trouble = silences_ > 0 || r.decode_errors > 0;
  if (!last && passed < (trouble ? kSoonMs : kEveryMs)) return std::nullopt;
  r.seconds = static_cast<double>(passed) / 1000.0;
  r.shown = shown_;
  r.late = shown_ ? late_sum_ / static_cast<double>(shown_) : 0;
  r.latest = latest_;
  r.enlarging = enlarging_;
  r.answers = answers_;
  r.answer = answers_ ? answer_sum_ / static_cast<double>(answers_) : 0;
  r.slowest = slowest_;
  r.silences = silences_;
  r.silent_s = silent_s_;
  // The next one starts here, also after a minute in which nothing happened:
  // it says how long that took which it tells of.
  const auto still_silent = silent_since_ms_;
  Start(now_ms, counts);
  silent_since_ms_ = still_silent;
  if (r.came == 0 && r.shown == 0 && r.answers == 0 && r.keyframes == 0 && !trouble) return std::nullopt;
  return r;
}

}  // namespace rdmclient
