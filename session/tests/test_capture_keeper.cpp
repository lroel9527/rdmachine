// Which captures are started again, and when (session/capture_keeper.h),
// with captures that only count.
#include <gtest/gtest.h>

#include <chrono>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "rdmachine/session/capture_keeper.h"

using namespace rdm;
using namespace std::chrono_literals;
using Steady = std::chrono::steady_clock;

namespace {

constexpr auto kRetry = 150ms;

// Captures that start when the test lets them.
struct Captures {
  struct Try {
    size_t i;
    int failures;
    Steady::time_point at;
  };
  std::mutex mu;
  std::vector<Try> tries;
  std::map<size_t, int> fail;  // how many more starts of each fail
  std::function<void()> meanwhile;  // runs in the next restart

  CaptureKeeper keeper{[this](size_t i, int failures) {
                         std::function<void()> f;
                         bool ok;
                         {
                           std::lock_guard l(mu);
                           tries.push_back({i, failures, Steady::now()});
                           ok = fail[i] <= 0;
                           --fail[i];
                           std::swap(f, meanwhile);
                         }
                         if (f) f();
                         return ok;
                       },
                       kRetry};

  std::vector<Try> Tries() {
    std::lock_guard l(mu);
    return tries;
  }
  std::vector<size_t> Which() {
    std::vector<size_t> out;
    for (const Try& t : Tries()) out.push_back(t.i);
    return out;
  }
  bool WaitForTries(size_t n) {
    for (int i = 0; i < 1000 && Tries().size() < n; ++i) std::this_thread::sleep_for(5ms);
    return Tries().size() >= n;
  }
};

}  // namespace

TEST(CaptureKeeper, StartsWhatStoppedAgainAtOnce) {
  Captures c;
  c.keeper.Start();
  std::this_thread::sleep_for(50ms);
  EXPECT_TRUE(c.Tries().empty());
  const auto t0 = Steady::now();
  c.keeper.Down(0);
  ASSERT_TRUE(c.WaitForTries(1));
  EXPECT_LT(c.Tries()[0].at - t0, 100ms);
  std::this_thread::sleep_for(2 * kRetry);
  EXPECT_EQ(c.Which(), std::vector<size_t>{0});  // it runs: once is enough
}

TEST(CaptureKeeper, TriesUntilItRunsAndLeavesTheOthersAlone) {
  // An extra display's capture does not come up for a while. The main one
  // runs, and a restart would stop its picture for nothing.
  Captures c;
  c.fail[1] = 3;
  c.keeper.Start();
  c.keeper.Down(1);
  ASSERT_TRUE(c.WaitForTries(4));
  std::this_thread::sleep_for(2 * kRetry);
  EXPECT_EQ(c.Which(), (std::vector<size_t>{1, 1, 1, 1}));
  const auto tries = c.Tries();
  for (size_t k = 1; k < tries.size(); ++k) {
    EXPECT_EQ(tries[k].failures, static_cast<int>(k));
    EXPECT_GE(tries[k].at - tries[k - 1].at, kRetry);
  }
  // The count starts over once it ran.
  c.keeper.Down(1);
  ASSERT_TRUE(c.WaitForTries(5));
  EXPECT_EQ(c.Tries().back().failures, 0);
}

TEST(CaptureKeeper, OneThatStopsDoesNotWaitForAnothersNextTry) {
  Captures c;
  c.fail[1] = 1000;
  c.keeper.Start();
  c.keeper.Down(1);
  ASSERT_TRUE(c.WaitForTries(1));
  const auto t0 = Steady::now();
  c.keeper.Down(0);
  ASSERT_TRUE(c.WaitForTries(2));
  EXPECT_EQ(c.Which()[1], 0u);
  EXPECT_LT(c.Tries()[1].at - t0, kRetry / 2);
}

TEST(CaptureKeeper, AStopWhileItIsBeingStartedCounts) {
  Captures c;
  c.meanwhile = [&] { c.keeper.Down(0); };
  c.keeper.Start();
  c.keeper.Down(0);
  ASSERT_TRUE(c.WaitForTries(2));
  std::this_thread::sleep_for(2 * kRetry);
  EXPECT_EQ(c.Which(), (std::vector<size_t>{0, 0}));
}

TEST(CaptureKeeper, OneThatWasStartedMeanwhileIsNotStartedAgain) {
  Captures c;
  c.fail[0] = 1;
  c.keeper.Start();
  c.keeper.Down(0);
  ASSERT_TRUE(c.WaitForTries(1));
  c.keeper.Up(0);  // the desktop was resized, and its capture came up
  std::this_thread::sleep_for(2 * kRetry);
  EXPECT_EQ(c.Tries().size(), 1u);
}

TEST(CaptureKeeper, StopsAtOnceAndGoesOnAfterwards) {
  Captures c;
  c.fail[0] = 1000;
  CaptureKeeper slow([](size_t, int) { return false; }, 60s);
  slow.Start();
  slow.Down(0);
  std::this_thread::sleep_for(50ms);
  const auto t0 = Steady::now();
  slow.Stop();
  EXPECT_LT(Steady::now() - t0, 1s);
  // What goes down before it starts is not lost, unless it is cleared.
  c.fail[0] = 0;
  c.keeper.Down(0);
  c.keeper.Down(1);
  c.keeper.Start();
  EXPECT_TRUE(c.WaitForTries(2));
  c.keeper.Stop();
  c.keeper.Down(0);
  c.keeper.Clear();
  c.keeper.Start();
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(c.Tries().size(), 2u);
}
