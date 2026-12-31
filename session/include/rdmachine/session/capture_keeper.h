#pragma once
// Sees to it that the screen captures of a session run (MediaHost): one that
// the system stopped (the screen locked, the display went to sleep after a
// long idle), or that did not start, is started again, at once and then every
// 2 seconds until it runs. Until then its picture stands still while input
// still arrives. Each display's capture for itself: those that run are left
// alone.
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

namespace rdm {

class CaptureKeeper {
 public:
  // Stops capture `i` and starts it anew; whether it runs now. `failures`: how
  // often that has failed in a row. On the keeper's thread, one at a time.
  using Restart = std::function<bool(size_t i, int failures)>;

  explicit CaptureKeeper(Restart restart, std::chrono::milliseconds retry = std::chrono::seconds(2));
  ~CaptureKeeper();  // Stop()

  void Start();
  void Stop();   // returns once no restart is under way any more
  void Clear();  // forgets what is down: new captures, that is

  // From any thread, also while it is not started: capture `i` is down, or
  // runs after all (someone else has started it).
  void Down(size_t i);
  void Up(size_t i);

 private:
  using Clock = std::chrono::steady_clock;
  void Run();

  const Restart restart_;
  const std::chrono::milliseconds retry_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::map<size_t, Clock::time_point> down_;  // and when it is tried (again)
  bool stop_ = true;
  std::thread thread_;
};

}  // namespace rdm
