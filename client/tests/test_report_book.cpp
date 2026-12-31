// When there is something to report of a session, and what (report_book.h).
#include <gtest/gtest.h>

#include "report_book.h"

using rdmclient::ReportBook;
using Counts = ReportBook::Counts;

namespace {
constexpr int64_t kMinute = ReportBook::kEveryMs;
}

TEST(ReportBook, SaysAMinuteAtATime) {
  ReportBook b;
  b.Start(1'000, {.came = 100, .keyframes = 1});  // what was counted before is not this session's
  b.Shown(4);
  b.Shown(10);
  b.Enlarged(0.8);
  b.Enlarged(1.5);
  b.Enlarged(1.0);
  b.Answered(200);
  b.Answered(300);
  EXPECT_FALSE(b.Take(1'000 + kMinute - 1, {.came = 103, .keyframes = 1}));
  const auto r = b.Take(1'000 + kMinute, {.came = 103, .keyframes = 1});
  ASSERT_TRUE(r);
  EXPECT_EQ(*r, (rdm::ClientReport::Seen{.seconds = 60, .came = 3, .shown = 2, .late = 7, .latest = 10, .enlarging = 1.5,
                                         .answers = 2, .answer = 250, .slowest = 300}));
  // The next one starts from nothing.
  b.Shown(5);
  const auto next = b.Take(1'000 + 2 * kMinute, {.came = 104, .keyframes = 1});
  ASSERT_TRUE(next);
  EXPECT_EQ(*next, (rdm::ClientReport::Seen{.seconds = 60, .came = 1, .shown = 1, .late = 5, .latest = 5}));
}

TEST(ReportBook, SaysNothingWhileNothingHappens) {
  ReportBook b;
  b.Start(0, {});
  for (int64_t t = 0; t <= 10 * kMinute; t += 1000) EXPECT_FALSE(b.Take(t, {})) << t;
  // ... and what comes after that is told with the time it took, not with the hours before.
  b.Shown(3);
  const auto r = b.Take(11 * kMinute, {.came = 1});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->seconds, 60);
}

TEST(ReportBook, SaysSoonWhatWentWrong) {
  ReportBook b;
  b.Start(0, {});
  b.Silent(true, 14'000, 4'000);  // noticed after 4 s
  EXPECT_FALSE(b.Take(15'000, {}));  // (it could not get there)
  b.Silent(false, 16'500);
  const auto r = b.Take(17'000, {});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->silences, 1u);
  EXPECT_EQ(r->silent_s, 6.5);
  EXPECT_EQ(r->seconds, 17);
  // At most every ten seconds, however much goes wrong.
  EXPECT_FALSE(b.Take(18'000, {.decode_errors = 5}));
  const auto errors = b.Take(27'000, {.came = 9, .decode_errors = 7});
  ASSERT_TRUE(errors);
  EXPECT_EQ(errors->decode_errors, 7u);
  // A silence that lasts over a report counts in the one after it, whole.
  b.Silent(true, 80'000, 4'000);
  EXPECT_TRUE(b.Take(27'000 + kMinute, {.came = 10, .decode_errors = 7}));
  b.Silent(false, 90'000);
  const auto after = b.Take(100'000, {.came = 10, .decode_errors = 7});
  ASSERT_TRUE(after);
  EXPECT_EQ(after->silent_s, 14);
}

TEST(ReportBook, SaysTheRestWhenTheSessionEnds) {
  ReportBook b;
  b.Start(0, {});
  b.Shown(4);
  const auto r = b.Take(2'000, {.came = 1}, /*last=*/true);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->seconds, 2);
  EXPECT_FALSE(b.Take(3'000, {.came = 1}, /*last=*/true));  // nothing since
}

TEST(ReportBook, ACountThatStartsOverIsCountedFromThere) {
  ReportBook b;
  b.Start(0, {.came = 500, .decode_errors = 3, .keyframes = 9});
  // The session moved: the new connection counts its errors from nothing.
  const auto r = b.Take(kMinute, {.came = 510, .decode_errors = 1, .keyframes = 2});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->came, 10u);
  EXPECT_EQ(r->decode_errors, 1u);
  EXPECT_EQ(r->keyframes, 2u);
}
