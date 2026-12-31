#pragma once
// The desktop of a session that was cut off (SessionEnd::kCutOff), kept for a
// while for the client to come back to (docs/decisions.md, "断线后接着用").
// Removing it at once and building it again on the next connection moves
// every window twice: onto the computer's own display, at that one's size,
// and back onto a new desktop, where macOS does not put them as they were.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "rdmachine/session/virtual_desktop.h"

namespace rdm {

// Keep, Take, Remove and Reuse: one at a time (the owner sees to it).
class KeptDesktop {
 public:
  explicit KeptDesktop(std::function<void(const std::string&)> log);  // may be empty
  ~KeptDesktop();                                                     // Remove()

  struct Held {
    std::unique_ptr<VirtualDesktop> desktop;
    std::unique_ptr<DisplayAwake> awake;  // goes after the desktop is in use again
  };
  // Holds `held` and removes the desktop after `how_long`, unless Take()
  // comes first. Whatever it held before goes.
  void Keep(Held held, std::chrono::milliseconds how_long);
  // Hands over what it holds (empty when nothing). A removal under way is
  // waited for: a new desktop must not be built meanwhile.
  Held Take();
  // Removes the desktop now, if there is one; returns once it is gone.
  void Remove();
  // Its time is up now: removed in the background. From any thread.
  void Expire();
  bool holding();  // from any thread

  // For a session that wants `planned`: `kept` if it still is the desktop,
  // resized when its size differs; null (and `kept` removed) if it cannot
  // be used, for the caller to build one.
  std::unique_ptr<VirtualDesktop> Reuse(std::unique_ptr<VirtualDesktop> kept, const DesktopSpec& planned);

 private:
  void Wait();  // the thread: removes the desktop when its time is up
  void Log(const std::string& line);

  const std::function<void(const std::string&)> log_;
  std::mutex mu_;
  std::condition_variable cv_;
  Held held_;  // guarded by mu_
  std::chrono::steady_clock::time_point until_{};
  bool stop_ = false;
  std::thread thread_;  // while something is held; started and joined by the owner's calls
};

}  // namespace rdm
