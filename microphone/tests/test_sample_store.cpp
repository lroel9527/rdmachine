// The driver's memory (sample_store.h): positions in, the same positions out,
// silence wherever nobody wrote.
#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

#include "sample_store.h"

namespace rdm::microphone {
namespace {

constexpr int64_t kFrames = SampleStore::kFrames;

// A sample that says which position it belongs to; never 0.
float Mark(int64_t pos) { return static_cast<float>(pos % 1'000'003 + 1) / 1'000'004.0f; }

std::vector<float> Marks(int64_t at, uint32_t n) {
  std::vector<float> v(n);
  for (uint32_t i = 0; i < n; ++i) v[i] = Mark(at + i);
  return v;
}
std::vector<float> Read(const SampleStore& s, int64_t at, uint32_t n) {
  std::vector<float> v(n, 99.0f);
  s.Read(at, v.data(), n);
  return v;
}
const std::vector<float> kSilence(512, 0.0f);

TEST(SampleStore, WhatGoesInComesOutAtTheSamePosition) {
  auto s = std::make_unique<SampleStore>();
  for (int64_t at = 1000; at < 1000 + 512 * 400; at += 512) {  // around the ring three times
    s->Write(at, Marks(at, 512).data(), 512);
    ASSERT_EQ(Read(*s, at, 512), Marks(at, 512)) << at;
  }
}

TEST(SampleStore, NothingWrittenIsSilence) {
  auto s = std::make_unique<SampleStore>();
  EXPECT_EQ(Read(*s, 0, 512), kSilence);
  s->Write(5120, Marks(5120, 512).data(), 512);
  EXPECT_EQ(Read(*s, 5120 - 512, 512), kSilence);  // before it
  EXPECT_EQ(Read(*s, 5120 + 512, 512), kSilence);  // after it
  EXPECT_EQ(Read(*s, -600, 512), kSilence);
  // Half of it.
  auto half = Read(*s, 5120 + 256, 512);
  EXPECT_EQ(half[255], Mark(5120 + 511));
  EXPECT_EQ(half[256], 0.0f);
}

TEST(SampleStore, OldSoundNeverComesOutAgain) {
  auto s = std::make_unique<SampleStore>();
  for (int64_t at = 0; at < kFrames; at += 512) s->Write(at, Marks(at, 512).data(), 512);
  // Nobody writes any more; the reader goes on round the ring.
  for (int64_t at = kFrames; at < 3 * kFrames; at += 512) ASSERT_EQ(Read(*s, at, 512), kSilence) << at;
  // Writing goes on after a gap shorter than the ring, and after a longer one.
  for (int64_t gap : {int64_t{4096}, 5 * kFrames + 77}) {
    int64_t end = 3 * kFrames;
    s->Write(end, Marks(end, 512).data(), 512);
    end += 512;
    s->Write(end + gap, Marks(end + gap, 512).data(), 512);
    for (int64_t at = std::max(end, end + gap - kFrames + 512); at + 512 <= end + gap; at += 512) {
      ASSERT_EQ(Read(*s, at, 512), kSilence) << gap << " " << at;
    }
    EXPECT_EQ(Read(*s, end + gap, 512), Marks(end + gap, 512));
    s = std::make_unique<SampleStore>();
  }
}

TEST(SampleStore, FarBehindIsSilenceNotOtherSound) {
  auto s = std::make_unique<SampleStore>();
  for (int64_t at = 0; at < 2 * kFrames; at += 512) s->Write(at, Marks(at, 512).data(), 512);
  EXPECT_EQ(Read(*s, 0, 512), kSilence);
  EXPECT_EQ(Read(*s, kFrames - 512, 512), kSilence);
  EXPECT_EQ(Read(*s, kFrames, 512), Marks(kFrames, 512));
}

TEST(SampleStore, WrittenAgainCounts) {  // macOS's IO thread may start a cycle over
  auto s = std::make_unique<SampleStore>();
  s->Write(1024, Marks(1024, 512).data(), 512);
  const std::vector<float> other(512, 0.5f);
  s->Write(1024 + 256, other.data(), 512);
  auto got = Read(*s, 1024, 512);
  EXPECT_EQ(got[255], Mark(1024 + 255));
  EXPECT_EQ(got[256], 0.5f);
  s->Write(1024, Marks(1024, 128).data(), 128);  // wholly behind the end
  EXPECT_EQ(Read(*s, 1024 + 256, 512), other);
}

TEST(SampleStore, AMicrophoneStaysInRange) {
  auto s = std::make_unique<SampleStore>();
  const float in[] = {2.0f, -3.0f, 1.0f, -1.0f, std::numeric_limits<float>::infinity(),
                      -std::numeric_limits<float>::infinity(), std::nanf(""), 0.25f};
  s->Write(100, in, 8);
  EXPECT_EQ(Read(*s, 100, 8), (std::vector<float>{1, -1, 1, -1, 1, -1, 0, 0.25f}));
}

TEST(SampleStore, NonsenseChangesNothing) {
  auto s = std::make_unique<SampleStore>();
  s->Write(1000, Marks(1000, 512).data(), 512);
  s->Write(-5, Marks(0, 512).data(), 512);
  const std::vector<float> large(kFrames + 1, 0.5f);
  s->Write(2000, large.data(), kFrames + 1);
  EXPECT_EQ(Read(*s, 1000, 512), Marks(1000, 512));
  EXPECT_EQ(Read(*s, 2000, 512), kSilence);
}

// Two threads as fast as they can go, much faster than sound: whatever is
// read belongs to its position, or is silence.
TEST(SampleStore, AWriterAndAReaderAtOnce) {
  auto s = std::make_unique<SampleStore>();
  std::atomic<int64_t> written{0};
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (int64_t at = 0; !stop; at += 480) {
      s->Write(at, Marks(at, 480).data(), 480);
      written = at + 480;
    }
  });
  int64_t right = 0, silent = 0, wrong = 0;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  for (int round = 0; std::chrono::steady_clock::now() < until; ++round) {
    // Close behind, half the ring behind, and right at the edge that is being overwritten.
    const int64_t lag[] = {480, kFrames / 2, kFrames - 100};
    const int64_t at = std::max<int64_t>(0, written - lag[round % 3]);
    const auto got = Read(*s, at, 512);
    for (int i = 0; i < 512; ++i) {
      if (got[i] == Mark(at + i)) ++right;
      else if (got[i] == 0.0f) ++silent;
      else ++wrong;
    }
  }
  stop = true;
  writer.join();
  EXPECT_EQ(wrong, 0) << right << " right, " << silent << " silent";
  EXPECT_GT(right, 100'000);
}

}  // namespace
}  // namespace rdm::microphone
