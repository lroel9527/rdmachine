// View > 统计信息: which lines the overlay shows (client_support.mm). The picks
// go to this test binary's own defaults, cleared around each test.
#import <Foundation/Foundation.h>
#include <gtest/gtest.h>

#include "client_support.h"

using namespace rdmclient;

namespace {

class StatsFieldsTest : public ::testing::Test {
 protected:
  void SetUp() override { Clear(); }
  void TearDown() override { Clear(); }
  static void Clear() {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:kStatsFieldsKey];
    [NSUserDefaults.standardUserDefaults removeObjectForKey:kStatsFieldsKnownKey];
  }
  // As the menu item does.
  static void Toggle(NSString* key) {
    NSMutableSet* on = [StatsFieldsOn() mutableCopy];
    if ([on containsObject:key]) {
      [on removeObject:key];
    } else {
      [on addObject:key];
    }
    SetStatsFieldsOn(on);
  }
  static bool On(NSArray* keys) { return [StatsFieldsOn() isEqualToSet:[NSSet setWithArray:keys]]; }
};

// 7.2.4: the way the 1x picture is enlarged is a field like the others, on
// unless turned off (until then the line showed whatever the pick).
TEST_F(StatsFieldsTest, TheUpscalerLineIsAFieldOnByDefault) {
  bool listed = false;
  for (const auto& f : kStatsFields) listed |= [f.key isEqualToString:@"upscale"];
  EXPECT_TRUE(listed);
  EXPECT_TRUE([StatsFieldsOn() containsObject:@"upscale"]);
  Toggle(@"upscale");
  EXPECT_FALSE([StatsFieldsOn() containsObject:@"upscale"]);
  Toggle(@"upscale");
  EXPECT_TRUE([StatsFieldsOn() containsObject:@"upscale"]);
}

// Nothing picked yet: the first field turned off stays off, the traffic total
// too (until 7.2.4 it came straight back on).
TEST_F(StatsFieldsTest, TheFirstPickSticks) {
  for (NSString* key in @[ @"traffic", @"upscale", @"microphone", @"fps" ]) {
    Clear();
    Toggle(key);
    EXPECT_FALSE([StatsFieldsOn() containsObject:key]) << key.UTF8String;
  }
}

// A pick made by 6.0 to 7.2.3: the upscaler line stays on once, and so does
// the microphone's (7.7.0), the rest of the pick is kept, and turning the
// lines off then sticks.
TEST_F(StatsFieldsTest, AnOlderPickGetsTheLaterLinesOnce) {
  NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
  [d setObject:@[ @"fps", @"bitrate" ] forKey:kStatsFieldsKey];
  [d setObject:@[ @"traffic" ] forKey:kStatsFieldsKnownKey];
  EXPECT_TRUE(On(@[ @"fps", @"bitrate", @"upscale", @"microphone" ]));
  Toggle(@"upscale");
  Toggle(@"microphone");
  EXPECT_TRUE(On(@[ @"fps", @"bitrate" ]));
}

// A pick from before 6.0 (nothing known): all later fields come on once.
TEST_F(StatsFieldsTest, APickFromBefore6GetsAllLaterFieldsOnce) {
  [NSUserDefaults.standardUserDefaults setObject:@[ @"latency" ] forKey:kStatsFieldsKey];
  EXPECT_TRUE(On(@[ @"latency", @"traffic", @"upscale", @"microphone" ]));
  Toggle(@"traffic");
  Toggle(@"upscale");
  Toggle(@"microphone");
  EXPECT_TRUE(On(@[ @"latency" ]));
}

// The microphone (docs/microphone.md): nothing is offered to a server unless
// the user turned it on, and what is remembered is the user's choice.
TEST(MicrophoneSettings, OffUnlessTurnedOnAndTheEchoIsTakenOut) {
  NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
  [d removeObjectForKey:kShareMicrophoneKey];
  [d removeObjectForKey:kCancelEchoKey];
  EXPECT_FALSE(ShareMicrophone());
  EXPECT_TRUE(CancelEcho());
  EXPECT_EQ(MicrophoneOfferNow(), rdm::MicrophoneOffer{});
  [d setBool:YES forKey:kShareMicrophoneKey];
  EXPECT_TRUE(MicrophoneOfferNow().on);  // with "no_permission" where macOS gives none
  EXPECT_EQ(TheMicrophone()->status().state, 0);  // to be on offer opens nothing
  [d removeObjectForKey:kShareMicrophoneKey];
}

}  // namespace
