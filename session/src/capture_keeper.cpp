#include "rdmachine/session/capture_keeper.h"

#include <algorithm>
#include <utility>

namespace rdm {

CaptureKeeper::CaptureKeeper(Restart restart, std::chrono::milliseconds retry)
    : restart_(std::move(restart)), retry_(retry) {}

CaptureKeeper::~CaptureKeeper() { Stop(); }

void CaptureKeeper::Start() {
  Stop();
  stop_ = false;
  thread_ = std::thread(&CaptureKeeper::Run, this);
}

void CaptureKeeper::Stop() {
  {
    std::lock_guard lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void CaptureKeeper::Clear() {
  std::lock_guard lock(mu_);
  down_.clear();
}

void CaptureKeeper::Down(size_t i) {
  {
    std::lock_guard lock(mu_);
    down_[i] = Clock::now();
  }
  cv_.notify_all();
}

void CaptureKeeper::Up(size_t i) {
  std::lock_guard lock(mu_);
  down_.erase(i);
}

void CaptureKeeper::Run() {
  std::map<size_t, int> failures;
  std::unique_lock lock(mu_);
  while (!stop_) {
    const auto next = std::min_element(down_.begin(), down_.end(),
                                       [](const auto& a, const auto& b) { return a.second < b.second; });
    if (next == down_.end()) {
      cv_.wait(lock);
      continue;
    }
    if (const auto at = next->second; at > Clock::now()) {
      cv_.wait_until(lock, at);
      continue;
    }
    const size_t i = next->first;
    down_.erase(next);  // a stop reported from here on counts again
    lock.unlock();
    const bool runs = restart_(i, failures[i]);
    failures[i] = runs ? 0 : failures[i] + 1;
    lock.lock();
    if (!runs) down_.emplace(i, Clock::now() + retry_);
  }
}

}  // namespace rdm
