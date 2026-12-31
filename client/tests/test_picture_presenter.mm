// How pictures get from the library's decode thread to the layer
// (picture_presenter.h), with pictures small enough to check every pixel of
// every one that is shown. No window: `show` puts them into a pretended layer.
#import <AppKit/AppKit.h>
#import <IOSurface/IOSurfaceObjC.h>
#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include <deque>
#include <map>
#include <random>
#include <thread>

#include "picture_presenter.h"

using namespace rdmclient;

namespace {

constexpr int kAsItCame = -1;
constexpr int kDoubled = static_cast<int>(Upscaler::kPixels);  // on the GPU, and exact

struct Pic {
  int w = 0, h = 0;
  std::vector<uint32_t> px;
};

uint64_t SumOf(const Pic& p) {
  uint64_t sum = 14695981039346656037ull ^ static_cast<uint64_t>(p.w * 65536 + p.h);
  for (uint32_t v : p.px) sum = (sum ^ v) * 1099511628211ull;
  return sum;
}

Pic Read(IOSurface* s) {
  Pic p{static_cast<int>(s.width), static_cast<int>(s.height), {}};
  p.px.resize(static_cast<size_t>(p.w) * p.h);
  [s lockWithOptions:kIOSurfaceLockReadOnly seed:nullptr];
  for (int y = 0; y < p.h; ++y) {
    std::memcpy(&p.px[static_cast<size_t>(y) * p.w], static_cast<const uint8_t*>(s.baseAddress) + y * s.bytesPerRow, p.w * 4);
  }
  [s unlockWithOptions:kIOSurfaceLockReadOnly seed:nullptr];
  return p;
}

// The picture that `p` is each pixel of twice as wide and high; nothing if it
// is not one.
std::optional<Pic> Halved(const Pic& p) {
  Pic half{p.w / 2, p.h / 2, std::vector<uint32_t>(static_cast<size_t>(p.w / 2) * (p.h / 2))};
  for (int y = 0; y < p.h; ++y) {
    for (int x = 0; x < p.w; ++x) {
      uint32_t& v = half.px[static_cast<size_t>(y / 2) * half.w + x / 2];
      const uint32_t here = p.px[static_cast<size_t>(y) * p.w + x];
      if (x % 2 == 0 && y % 2 == 0) v = here;
      else if (v != here) return std::nullopt;
    }
  }
  return half;
}

void Give(PicturePresenter* to, const Pic& p, const std::vector<rda_rect>& changed) {
  rda_image img{};
  img.width = p.w;
  img.height = p.h;
  img.stride = p.w * 4;
  img.data = reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(p.px.data()));
  [to frame:&img changed:changed.data() count:changed.size()];
}

// What has been fed, by its pixels; and the layer, which looks at everything
// put into it.
class Screen {
 public:
  // `hold`: for how many more pictures the window server keeps one in use
  // after the layer has the next. `ordered`: pictures come from one thread.
  explicit Screen(int hold = 0, bool ordered = true) : hold_(hold), ordered_(ordered) {}
  ~Screen() {
    while (!held_.empty()) LetGo();
  }

  // Any thread, before the picture is given.
  void Fed(const Pic& p) {
    std::lock_guard<std::mutex> lock(mu_);
    known_[SumOf(p)] = ++fed_;
  }

  // Main thread.
  void Show(IOSurface* s) {
    ++shows;
    const Pic now = Read(s);
    if (layer_) {
      EXPECT_NE(s, layer_) << "the layer does not look at a surface it already has again";
      EXPECT_EQ(SumOf(Read(layer_)), sum_) << "written into while it was in the layer";
      if (hold_) {
        IOSurfaceIncrementUseCount((__bridge IOSurfaceRef)layer_);
        held_.push_back({layer_, sum_});
        if (static_cast<int>(held_.size()) > hold_) LetGo();
      }
    }
    layer_ = s;
    sum_ = SumOf(now);
    const uint64_t before = number;
    how = kAsItCame;
    number = NumberOf(now);
    if (number == 0) {
      how = kDoubled;
      if (const std::optional<Pic> half = Halved(now)) number = NumberOf(*half);
    }
    EXPECT_NE(number, 0u) << "this is none of the pictures, but pieces of several";
    if (ordered_) EXPECT_GE(number, before) << "an older one after a newer one";
  }

  bool Has(const Pic& p, int as) {
    std::lock_guard<std::mutex> lock(mu_);
    return number != 0 && known_[SumOf(p)] == number && how == as;
  }

  uint64_t number = 0;  // which picture the layer has, as counted by Fed
  int how = kAsItCame;  // and whether doubled
  int shows = 0;

 private:
  uint64_t NumberOf(const Pic& p) {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = known_.find(SumOf(p));
    return it == known_.end() ? 0 : it->second;
  }
  void LetGo() {
    EXPECT_EQ(SumOf(Read(held_.front().surface)), held_.front().sum) << "written into while the window server still had it";
    IOSurfaceDecrementUseCount((__bridge IOSurfaceRef)held_.front().surface);
    held_.pop_front();
  }

  struct Held {
    IOSurface* surface;
    uint64_t sum;
  };
  const int hold_;
  const bool ordered_;
  std::deque<Held> held_;
  IOSurface* layer_ = nil;
  uint64_t sum_ = 0;
  std::mutex mu_;
  std::map<uint64_t, uint64_t> known_;
  uint64_t fed_ = 0;
};

class PicturePresenterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!MTLCreateSystemDefaultDevice()) GTEST_SKIP() << "no Metal device";
  }
  void Use(Screen& screen) {
    presenter_ = [[PicturePresenter alloc] initWithShow:^(IOSurfaceRef s, uint64_t) {
      screen_->Show((__bridge IOSurface*)s);
    }];
    screen_ = &screen;
  }
  static Pic Blank(int w, int h) { return {w, h, std::vector<uint32_t>(static_cast<size_t>(w) * h, 0xff000000u)}; }
  // The next picture after `p`: `areas` of it changed (none: all of it).
  void Feed(Pic& p, const std::vector<rda_rect>& areas, std::mt19937& dice) {
    const std::vector<rda_rect> all{rda_rect{0, 0, p.w, p.h}};
    for (const rda_rect& r : areas.empty() ? all : areas) {
      for (int y = r.y; y < r.y + r.h; ++y) {
        for (int x = r.x; x < r.x + r.w; ++x) p.px[static_cast<size_t>(y) * p.w + x] = static_cast<uint32_t>(dice()) | 0xff000000u;
      }
    }
    screen_->Fed(p);
    Give(presenter_, p, areas);
  }
  void Feed(const std::vector<rda_rect>& areas = {}) { Feed(pic_, areas, dice_); }
  static int Any(std::mt19937& dice, int n) { return static_cast<int>(dice() % static_cast<unsigned>(n)); }
  static rda_rect Somewhere(std::mt19937& dice, const Pic& p) {
    const int x = Any(dice, p.w), y = Any(dice, p.h);
    return {x, y, 1 + Any(dice, p.w - x), 1 + Any(dice, p.h - y)};
  }

  // Runs the main loop until the layer has the newest picture as wanted.
  bool Arrives(int how) {
    const auto t0 = std::chrono::steady_clock::now();
    while (!screen_->Has(pic_, how)) {
      if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) return false;
      @autoreleasepool {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
      }
    }
    return true;
  }
  // Where the GPU is waited for.
  dispatch_queue_t Gpu() { return [presenter_ valueForKey:@"enlarging"]; }
  static void Spin(double secs) { CFRunLoopRunInMode(kCFRunLoopDefaultMode, secs, false); }

  PicturePresenter* presenter_ = nil;
  Screen* screen_ = nullptr;
  Pic pic_;  // the last one fed
  std::mt19937 dice_{7};
};

// While the main thread is busy a hundred pictures come. The newest is shown,
// once, and nothing goes on after that.
TEST_F(PicturePresenterTest, TheNewestOfABurstIsShown) {
  for (const int how : {kAsItCame, kDoubled}) {
    SCOPED_TRACE(how);
    Screen screen;
    Use(screen);
    [presenter_ enlargeWith:how];
    pic_ = Blank(64, 40);
    Feed();
    ASSERT_TRUE(Arrives(how));
    for (int i = 0; i < 100; ++i) Feed({Somewhere(dice_, pic_)});
    screen.shows = 0;
    EXPECT_TRUE(Arrives(how));
    // Enlarged, the first of them may have been on its way.
    EXPECT_LE(screen.shows, how == kAsItCame ? 1 : 2);
    screen.shows = 0;
    Spin(0.1);
    EXPECT_EQ(screen.shows, 0);
  }
}

// Whatever is changed about them on the way: their size, how they are wanted,
// the session.
TEST_F(PicturePresenterTest, OtherSizesOtherWaysAndAnotherSession) {
  Screen screen;
  Use(screen);
  pic_ = Blank(64, 40);
  Feed();
  pic_ = Blank(48, 56);
  Feed();
  EXPECT_TRUE(Arrives(kAsItCame));
  [presenter_ enlargeWith:kDoubled];  // the one on screen
  EXPECT_TRUE(Arrives(kDoubled));
  Feed({rda_rect{3, 4, 20, 9}});
  [presenter_ enlargeWith:kAsItCame];
  Feed({rda_rect{30, 40, 10, 9}});
  EXPECT_TRUE(Arrives(kAsItCame));
  // To be enlarged after all: not shown as it came first.
  Feed({rda_rect{1, 1, 5, 5}});
  [presenter_ enlargeWith:kDoubled];
  screen.shows = 0;
  EXPECT_TRUE(Arrives(kDoubled));
  EXPECT_EQ(screen.shows, 1);
  Feed({rda_rect{20, 1, 5, 5}});
  pic_ = Blank(64, 40);
  Feed();
  Feed({rda_rect{0, 0, 9, 9}});
  EXPECT_TRUE(Arrives(kDoubled));
  // The session ends with one enlarged and waiting for the main thread: that
  // one is not shown.
  Feed({rda_rect{10, 10, 9, 9}});
  dispatch_sync(Gpu(), ^{
  });
  [presenter_ clear];
  screen.shows = 0;
  Spin(0.1);
  EXPECT_EQ(screen.shows, 0);
  EXPECT_EQ(presenter_.enlargedWith, -1);
  // The next one's pictures are the same size.
  Feed();
  Feed({rda_rect{5, 5, 9, 9}});
  EXPECT_TRUE(Arrives(kDoubled));
  EXPECT_EQ(presenter_.enlargedWith, kDoubled);
}

// The library's thread goes on while the GPU is at work, however long that
// takes, and so does the main thread.
TEST_F(PicturePresenterTest, NobodyWaitsForTheGpu) {
  Screen screen;
  Use(screen);
  [presenter_ enlargeWith:kDoubled];
  pic_ = Blank(64, 40);
  Feed();
  ASSERT_TRUE(Arrives(kDoubled));
  dispatch_suspend(Gpu());  // it takes until this is resumed
  for (int i = 0; i < 100; ++i) Feed({Somewhere(dice_, pic_)});
  [presenter_ enlargeWith:kAsItCame];
  [presenter_ enlargeWith:kDoubled];
  Spin(0.02);
  dispatch_resume(Gpu());
  EXPECT_TRUE(Arrives(kDoubled));
}

// The presenter goes with its window, and the picture on its way with it.
TEST_F(PicturePresenterTest, ItMayGoWithAPictureOnItsWay) {
  for (const int how : {kAsItCame, kDoubled}) {
    Screen screen;
    __weak PicturePresenter* gone;
    @autoreleasepool {
      Use(screen);
      [presenter_ enlargeWith:how];
      pic_ = Blank(64, 40);
      Feed();
      [presenter_ clear];
      gone = presenter_;
      presenter_ = nil;
    }
    for (int i = 0; i < 200 && gone; ++i) Spin(0.01);
    EXPECT_EQ(gone, nil);
    EXPECT_EQ(screen.shows, 0);
  }
}

// Everything at once: pictures at any distance; a main thread that is busy now
// and then; other sizes, other ways, sessions that end; a window server that
// lets go late; and in every fourth round two threads that deliver at the same
// time, as when the session moves. What is shown is one of the pictures fed,
// whole, and none older than the last; nothing is written into while the layer
// or the window server has it (Screen looks); and the newest gets there.
TEST_F(PicturePresenterTest, ItHoldsWhateverHappens) {
  for (int round = 0; round < 40 && !HasFailure(); ++round) {
    SCOPED_TRACE(round);
    const bool two = round % 4 == 3;
    Screen screen(round % 3, !two);
    Use(screen);
    std::atomic<int> feeding{two ? 2 : 1};
    std::vector<std::thread> threads;
    for (int t = feeding; t > 0; --t) {
      threads.emplace_back([&, t] {
        std::mt19937 dice(static_cast<unsigned>(round * 2 + t));
        const int gap = Any(dice, 3) * Any(dice, 400);  // microseconds
        Pic p = Blank(60, 40);
        for (int i = 0; i < 120; ++i) {
          const int what = Any(dice, 40);
          if (what == 0) p = Blank(40 + Any(dice, 60), 30 + Any(dice, 40));
          std::vector<rda_rect> areas;
          for (int n = two || what < 4 ? 0 : 1 + Any(dice, 3); n > 0; --n) areas.push_back(Somewhere(dice, p));
          Feed(p, areas, dice);
          if (gap > 0) std::this_thread::sleep_for(std::chrono::microseconds(Any(dice, gap)));
        }
        --feeding;
      });
    }
    std::mt19937 dice(static_cast<unsigned>(1000 + round));
    int how = kAsItCame;
    while (feeding > 0) {
      const int what = Any(dice, 100);
      if (what < 10) [presenter_ enlargeWith:how = (how == kAsItCame ? kDoubled : kAsItCame)];
      if (what == 10) [presenter_ clear];
      if (what > 10 && what < 20) std::this_thread::sleep_for(std::chrono::microseconds(Any(dice, 4000)));
      @autoreleasepool {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0005, true);
      }
    }
    for (std::thread& t : threads) t.join();
    pic_ = Blank(50, 50);
    Feed();
    for (int i = 0; i < 3; ++i) Feed({Somewhere(dice_, pic_)});
    EXPECT_TRUE(Arrives(how));
    [presenter_ clear];
    Spin(0.002);
  }
}

}  // namespace
