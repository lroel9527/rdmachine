// The app is installed again while it runs (app_update.h). The "app" here is a
// folder with an Info.plist; nothing is opened but a script of the test's.
#import <Foundation/Foundation.h>
#include <gtest/gtest.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app_update.h"

extern char** environ;

using namespace rdmclient;

namespace {

class AppUpdateTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "/tmp/rdm-app-update-XXXXXX";
    ASSERT_TRUE(mkdtemp(dir));
    dir_ = @(dir);
    app_ = [dir_ stringByAppendingPathComponent:@"Some App.app"];
    Clear();
  }
  void TearDown() override {
    [NSFileManager.defaultManager removeItemAtPath:dir_ error:nil];
    Clear();
  }
  static void Clear() {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:@"reopenAfterUpdate"];
    [NSUserDefaults.standardUserDefaults removeObjectForKey:@"toldToUpdateTo"];
  }
  // As the installer does: the old folder goes, another comes.
  void Install(NSString* version, NSString* build) {
    NSFileManager* fm = NSFileManager.defaultManager;
    [fm removeItemAtPath:app_ error:nil];
    [fm createDirectoryAtPath:[app_ stringByAppendingPathComponent:@"Contents/MacOS"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:nil];
    [@{@"CFBundleShortVersionString" : version, @"CFBundleVersion" : build}
        writeToFile:[app_ stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES];
  }
  NSString* dir_;
  NSString* app_;
};

constexpr int64_t kSettled = InstalledApp::kSettledMs;

}  // namespace

TEST_F(AppUpdateTest, AnotherBuildOnDiskIsNoticedOnceItIsWhole) {
  Install(@"7.6.1", @"213");
  InstalledApp app(app_, {"7.6.1", 213});
  EXPECT_FALSE(app.Other(0));
  EXPECT_FALSE(app.Other(kSettled));  // the one that runs
  EXPECT_FALSE(app.Other(60'000));
  Install(@"7.6.2", @"218");
  EXPECT_FALSE(app.Other(62'000));                 // it may still be at it
  EXPECT_FALSE(app.Other(62'000 + kSettled - 1));
  EXPECT_EQ(app.Other(62'000 + kSettled), (AppBuild{"7.6.2", 218}));
  EXPECT_EQ(app.Other(90'000), (AppBuild{"7.6.2", 218}));
  // It is written to again: not whole again until it is left alone.
  Install(@"7.6.2", @"219");
  EXPECT_FALSE(app.Other(91'000));
  EXPECT_EQ(app.Other(91'000 + kSettled), (AppBuild{"7.6.2", 219}));
  // Back to what runs: nothing to do any more.
  Install(@"7.6.1", @"213");
  EXPECT_FALSE(app.Other(100'000));
  EXPECT_FALSE(app.Other(100'000 + kSettled));
}

TEST_F(AppUpdateTest, AnotherBuildOfTheSameVersionAndAnOlderOneCountToo) {
  Install(@"7.6.2", @"218");
  InstalledApp same(app_, {"7.6.2", 214}), older(app_, {"7.7.0", 230});
  same.Other(0);
  older.Other(0);
  EXPECT_EQ(same.Other(kSettled), (AppBuild{"7.6.2", 218}));
  EXPECT_EQ(older.Other(kSettled), (AppBuild{"7.6.2", 218}));
}

TEST_F(AppUpdateTest, NoAppNoPlistNoBuildNothing) {
  InstalledApp gone(app_, {"7.6.1", 213});
  gone.Other(0);
  EXPECT_FALSE(gone.Other(kSettled));  // removed, or an installer is between two
  Install(@"7.6.2", @"");
  gone.Other(10'000);
  EXPECT_FALSE(gone.Other(10'000 + kSettled));
  // A program that is no app bundle (one being worked on) is never told.
  Install(@"7.6.2", @"218");
  InstalledApp loose(app_, {"", 0});
  loose.Other(0);
  EXPECT_FALSE(loose.Other(kSettled));
}

TEST_F(AppUpdateTest, ItOpensWhenTheOldOneIsGoneAndNotBefore) {
  // The opener writes down what it was asked, and whether the old one lived.
  NSString* said = [dir_ stringByAppendingPathComponent:@"said"];
  NSString* opener = [dir_ stringByAppendingPathComponent:@"opener"];
  const char* sleeper[] = {"/bin/sleep", "0.6", nullptr};
  for (const bool front : {true, false}) {
    [NSFileManager.defaultManager removeItemAtPath:said error:nil];
    pid_t old_one = 0;
    ASSERT_EQ(posix_spawn(&old_one, sleeper[0], nullptr, nullptr, const_cast<char* const*>(sleeper), environ), 0);
    NSString* script = [NSString stringWithFormat:@"#!/bin/sh\nkill -0 %d 2>/dev/null && echo early > '%@' || echo \"$*\" > '%@'\n",
                                                  old_one, said, said];
    [script writeToFile:opener atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [NSFileManager.defaultManager setAttributes:@{NSFilePosixPermissions : @0755} ofItemAtPath:opener error:nil];
    ASSERT_TRUE(OpenWhenGone(old_one, app_, front, opener));
    usleep(300'000);
    EXPECT_FALSE([NSFileManager.defaultManager fileExistsAtPath:said]);
    int status = 0;
    waitpid(old_one, &status, 0);
    NSString* text = nil;
    for (int i = 0; i < 100 && text.length == 0; ++i) {
      usleep(50'000);
      text = [NSString stringWithContentsOfFile:said encoding:NSUTF8StringEncoding error:nil];
    }
    NSString* want = front ? [app_ stringByAppendingString:@"\n"] : [NSString stringWithFormat:@"-g %@\n", app_];
    EXPECT_TRUE([text isEqualToString:want]) << (text ? text.UTF8String : "nothing");
  }
}

TEST_F(AppUpdateTest, ItTriesAgainWhenMacOSDoesNotKnowTheNewAppYet) {
  NSString* tries = [dir_ stringByAppendingPathComponent:@"tries"];
  NSString* opener = [dir_ stringByAppendingPathComponent:@"opener"];
  // Fails the first time.
  [[NSString stringWithFormat:@"#!/bin/sh\necho x >> '%@'\n[ $(wc -l < '%@') -ge 2 ]\n", tries, tries]
      writeToFile:opener
       atomically:YES
         encoding:NSUTF8StringEncoding
            error:nil];
  [NSFileManager.defaultManager setAttributes:@{NSFilePosixPermissions : @0755} ofItemAtPath:opener error:nil];
  ASSERT_TRUE(OpenWhenGone(999'999'9, app_, true, opener));  // (no such process: gone already)
  usleep(2'600'000);
  EXPECT_TRUE([[NSString stringWithContentsOfFile:tries encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"x\nx\n"]);
}

TEST_F(AppUpdateTest, WhatWasConnectedIsKnownOnceAndForTwoMinutes) {
  EXPECT_FALSE(TakeReopen());  // opened by the user
  SaveReopen({@[ @"10.0.0.2", @"mini.local:4101", @"10.0.0.2" ], true});
  const auto r = TakeReopen();
  ASSERT_TRUE(r);
  EXPECT_TRUE([r->targets isEqualToArray:(@[ @"10.0.0.2", @"mini.local:4101" ])]);
  EXPECT_TRUE(r->front);
  EXPECT_FALSE(TakeReopen());
  SaveReopen({@[], false});  // nothing was: it stays at the list
  const auto none = TakeReopen();
  ASSERT_TRUE(none);
  EXPECT_EQ(none->targets.count, 0u);
  EXPECT_FALSE(none->front);
  // It never came to be opened: tomorrow's start is one like any other.
  [NSUserDefaults.standardUserDefaults
      setObject:@{@"targets" : @[ @"10.0.0.2" ], @"front" : @YES, @"at" : @(NSDate.date.timeIntervalSince1970 - 121)}
         forKey:@"reopenAfterUpdate"];
  EXPECT_FALSE(TakeReopen());
  EXPECT_EQ([NSUserDefaults.standardUserDefaults objectForKey:@"reopenAfterUpdate"], nil);
}

TEST_F(AppUpdateTest, AnOldClientIsToldOnceForEveryVersion) {
  EXPECT_FALSE(TellToUpdate("7.6.2", "7.6.2"));
  EXPECT_FALSE(TellToUpdate("7.6.2", "7.6.0"));  // the last versions changed the server only
  EXPECT_FALSE(TellToUpdate("7.6.2", ""));       // an older server
  EXPECT_TRUE(TellToUpdate("7.6.2", "7.7.0"));
  EXPECT_FALSE(TellToUpdate("7.6.2", "7.7.0"));  // said
  EXPECT_TRUE(TellToUpdate("7.6.2", "7.8.0"));
}
