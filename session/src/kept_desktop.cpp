#include "rdmachine/session/kept_desktop.h"

#include <utility>

namespace rdm {

KeptDesktop::KeptDesktop(std::function<void(const std::string&)> log) : log_(std::move(log)) {}

KeptDesktop::~KeptDesktop() { Remove(); }

void KeptDesktop::Log(const std::string& line) {
  if (log_) log_(line);
}

void KeptDesktop::Keep(Held held, std::chrono::milliseconds how_long) {
  Remove();
  if (!held.desktop) return;
  std::lock_guard lock(mu_);
  held_ = std::move(held);
  until_ = std::chrono::steady_clock::now() + how_long;
  stop_ = false;
  thread_ = std::thread(&KeptDesktop::Wait, this);
}

void KeptDesktop::Wait() {
  Held gone;
  {
    std::unique_lock lock(mu_);
    while (!stop_ && std::chrono::steady_clock::now() < until_) cv_.wait_until(lock, until_);
    if (stop_) return;
    gone = std::move(held_);
    held_ = Held{};
  }
  // Not under mu_: it takes seconds, and holding() must not wait for it.
  // Take() waits for this thread instead.
  gone.desktop.reset();
  gone.awake.reset();
  Log("desktop removed: the client did not come back");
}

KeptDesktop::Held KeptDesktop::Take() {
  {
    std::lock_guard lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
  std::lock_guard lock(mu_);
  return std::exchange(held_, Held{});
}

void KeptDesktop::Remove() {
  Held held = Take();
  if (!held.desktop) return;
  held.desktop.reset();
  Log("desktop removed");
}

void KeptDesktop::Expire() {
  {
    std::lock_guard lock(mu_);
    until_ = std::chrono::steady_clock::now();
  }
  cv_.notify_all();
}

bool KeptDesktop::holding() {
  std::lock_guard lock(mu_);
  return held_.desktop != nullptr;
}

std::unique_ptr<VirtualDesktop> KeptDesktop::Reuse(std::unique_ptr<VirtualDesktop> kept, const DesktopSpec& planned) {
  if (!kept) return nullptr;
  if (!kept->Intact()) {
    Log("the desktop kept for the client is not this computer's desktop any more; building it again");
    kept.reset();
    return nullptr;
  }
  if (kept->spec() == planned) {
    Log("desktop as the client left it: " + FormatDesktopSpec(planned));
    return kept;
  }
  std::string why;
  if (!kept->Resize(planned, &why)) {
    Log("the desktop kept for the client could not become " + FormatDesktopSpec(planned) + ": " + why +
        "; building it again");
    kept.reset();
    return nullptr;
  }
  Log("desktop as the client left it, now " + FormatDesktopSpec(planned));
  return kept;
}

}  // namespace rdm
