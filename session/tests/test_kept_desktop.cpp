// The desktop kept for a client that was cut off (KeptDesktop), on desktops
// that only count: no display is built or moved here.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rdmachine/session/kept_desktop.h"

using namespace rdm;
using namespace std::chrono_literals;

namespace {

struct Counts {
  std::atomic<int> removed{0}, let_sleep{0}, resized{0};
  std::atomic<int> remove_takes_ms{0};
  bool intact = true, can_resize = true;
  std::vector<std::string> order;  // of what went (under mu)
  std::mutex mu;
  void Went(const char* what) {
    std::lock_guard l(mu);
    order.push_back(what);
  }
};

class CountedDesktop final : public VirtualDesktop {
 public:
  CountedDesktop(Counts& c, const DesktopSpec& d) : c_(c), spec_(d) {}
  ~CountedDesktop() override {
    std::this_thread::sleep_for(std::chrono::milliseconds(c_.remove_takes_ms.load()));
    c_.Went("desktop");
    ++c_.removed;
  }
  DesktopSpec spec() const override { return spec_; }
  bool Resize(const DesktopSpec& d, std::string* error) override {
    if (!c_.can_resize) {
      *error = "too large";
      return false;
    }
    ++c_.resized;
    spec_ = d;
    return true;
  }
  bool Intact() const override { return c_.intact; }

 private:
  Counts& c_;
  DesktopSpec spec_;
};

class CountedAwake final : public DisplayAwake {
 public:
  explicit CountedAwake(Counts& c) : c_(c) {}
  ~CountedAwake() override {
    c_.Went("awake");
    ++c_.let_sleep;
  }

 private:
  Counts& c_;
};

const DesktopSpec kSize{1408, 880, 1.0};

KeptDesktop::Held Held(Counts& c, const DesktopSpec& d = kSize) {
  return {std::make_unique<CountedDesktop>(c, d), std::make_unique<CountedAwake>(c)};
}

template <class F>
bool WaitFor(F f, std::chrono::milliseconds limit = 5s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!f()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

}  // namespace

TEST(KeptDesktop, TheClientFindsTheDesktopItLeft) {
  Counts c;
  KeptDesktop kept({});
  EXPECT_FALSE(kept.holding());
  kept.Keep(Held(c), 1min);
  EXPECT_TRUE(kept.holding());
  auto back = kept.Take();
  ASSERT_TRUE(back.desktop);
  EXPECT_TRUE(back.awake);
  EXPECT_FALSE(kept.holding());
  auto desktop = kept.Reuse(std::move(back.desktop), kSize);
  ASSERT_TRUE(desktop);
  EXPECT_EQ(desktop->spec(), kSize);
  EXPECT_EQ(c.removed, 0);
  EXPECT_EQ(c.resized, 0);
  // Nothing left for a second one.
  EXPECT_FALSE(kept.Take().desktop);
}

TEST(KeptDesktop, GoesWhenTheClientDoesNotComeBack) {
  Counts c;
  std::mutex mu;
  std::vector<std::string> log;
  KeptDesktop kept([&](const std::string& line) {
    std::lock_guard l(mu);
    log.push_back(line);
  });
  kept.Keep(Held(c), 60ms);
  EXPECT_EQ(c.removed, 0);
  ASSERT_TRUE(WaitFor([&] { return c.let_sleep == 1; }));
  EXPECT_EQ(c.removed, 1);
  EXPECT_FALSE(kept.holding());
  EXPECT_FALSE(kept.Take().desktop);
  // The displays may sleep only once the desktop is gone.
  EXPECT_EQ(c.order, (std::vector<std::string>{"desktop", "awake"}));
  std::lock_guard l(mu);
  ASSERT_EQ(log.size(), 1u);
  EXPECT_EQ(log[0], "desktop removed: the client did not come back");
}

TEST(KeptDesktop, ATakeWaitsForARemovalUnderWay) {
  // A new desktop built while the old one is being removed would have its
  // displays put back in the middle.
  Counts c;
  c.remove_takes_ms = 200;
  KeptDesktop kept({});
  kept.Keep(Held(c), 1ms);
  ASSERT_TRUE(WaitFor([&] { return !kept.holding(); }));
  EXPECT_FALSE(kept.Take().desktop);
  EXPECT_EQ(c.removed, 1);
}

TEST(KeptDesktop, IsGivenBackAtOnceWhenSomeoneWantsTheScreen) {
  Counts c;
  KeptDesktop kept({});
  kept.Expire();  // nothing there: nothing happens
  kept.Keep(Held(c), 1min);
  kept.Expire();
  EXPECT_TRUE(WaitFor([&] { return c.removed == 1; }));
  kept.Keep(Held(c), 1min);  // and the next one has its own time
  std::this_thread::sleep_for(50ms);
  EXPECT_TRUE(kept.holding());
  kept.Remove();
  EXPECT_EQ(c.removed, 2);
}

TEST(KeptDesktop, FollowsAWindowOfAnotherSize) {
  Counts c;
  KeptDesktop kept({});
  kept.Keep(Held(c), 1min);
  const DesktopSpec other{2048, 1280, 1.0};
  auto desktop = kept.Reuse(kept.Take().desktop, other);
  ASSERT_TRUE(desktop);
  EXPECT_EQ(desktop->spec(), other);
  EXPECT_EQ(c.resized, 1);
  EXPECT_EQ(c.removed, 0);
}

TEST(KeptDesktop, OneThatCannotBeUsedIsRemovedBeforeAnotherIsBuilt) {
  Counts c;
  KeptDesktop kept({});
  c.can_resize = false;
  kept.Keep(Held(c), 1min);
  EXPECT_FALSE(kept.Reuse(kept.Take().desktop, DesktopSpec{2048, 1280, 1.0}));
  EXPECT_EQ(c.removed, 1);
  // Unplugged screens, another main display: not the desktop any more.
  c.intact = false;
  kept.Keep(Held(c), 1min);
  EXPECT_FALSE(kept.Reuse(kept.Take().desktop, kSize));
  EXPECT_EQ(c.removed, 2);
  EXPECT_FALSE(kept.Reuse(nullptr, kSize));
}

TEST(KeptDesktop, GoesWithTheServer) {
  Counts c;
  {
    KeptDesktop kept({});
    kept.Keep(Held(c), 1min);
  }
  EXPECT_EQ(c.removed, 1);
  EXPECT_EQ(c.let_sleep, 1);
}
