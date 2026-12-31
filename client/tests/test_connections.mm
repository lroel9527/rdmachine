// Connections being made (connections.h): when one is over, what the list and
// the menu bar icon say, and whose login is saved. Windows are made but never
// put on screen, nothing connects anywhere, and the keychain is not asked.
#import <AppKit/AppKit.h>
#include <gtest/gtest.h>

#include "connections.h"
#include "remote_window.h"

using namespace rdmclient;

namespace {

RemoteWindowController* Window() { return [[RemoteWindowController alloc] initWithTitle:@"test"]; }

NSDictionary* const kMini = @{@"target" : @"mini.local", @"user" : @"me", @"name" : @"Mini"};

}  // namespace

// The window that was connecting again is closed: its attempt is over at
// once, and the next double click connects instead of waiting for it.
TEST(Connections, AnAttemptEndsWithItsWindow) {
  RemoteWindowController* w = Window();
  RemoteWindowController* another = Window();
  ConnectAttempt* a = [[ConnectAttempt alloc] initTo:@"mini.local" into:w];
  NSArray* all = @[ a ];
  EXPECT_EQ(AttemptInto(all, w), a);
  EXPECT_EQ(AttemptInto(all, another), nil);
  EXPECT_EQ(AttemptTo(all, @"mini.local"), a);
  EXPECT_EQ(AttemptTo(all, @"mini.local:4100"), a);  // the same computer
  EXPECT_EQ(AttemptTo(all, @"studio.local"), nil);
  EXPECT_EQ(AttemptTo(all, @""), nil);
  [another.window close];
  EXPECT_FALSE(a.cancelled);
  [w.window close];
  EXPECT_TRUE(a.cancelled);
  EXPECT_EQ(AttemptInto(all, w), nil);
  EXPECT_EQ(AttemptTo(all, @"mini.local"), nil);
}

// One that is given up does not log in any more, or it could take the session
// over from the connection made instead; nor does it ask the user about a
// fingerprint.
TEST(Connections, OneGivenUpNoLongerLogsIn) {
  ConnectAttempt* a = [[ConnectAttempt alloc] initTo:@"mini.local" into:Window()];
  int asked = 0;
  bool answer = true;
  ConnectAttempt* given_up_while_asking = nil;
  const auto trust = [a trusting:[&](const std::string& fingerprint) {
    EXPECT_EQ(fingerprint, "ab12");
    ++asked;
    [given_up_while_asking cancel];
    return answer;
  }];
  EXPECT_TRUE(trust("ab12"));
  answer = false;
  EXPECT_FALSE(trust("ab12"));
  EXPECT_EQ(asked, 2);
  answer = true;
  given_up_while_asking = a;
  EXPECT_FALSE(trust("ab12"));
  EXPECT_EQ(asked, 3);
  EXPECT_FALSE(trust("ab12"));
  EXPECT_EQ(asked, 3);
}

TEST(Connections, TheRowSaysThatOneIsBeingMade) {
  RemoteWindowController* w = Window();
  ConnectAttempt* a = [[ConnectAttempt alloc] initTo:@"mini.local" into:w];
  const MachineRow row = DescribeMachine(kMini, nil, a, @YES);
  EXPECT_STREQ(row.status.UTF8String, "正在连接…");
  EXPECT_STREQ(row.detail.UTF8String, "mini.local · me · 已等 1 秒");
  EXPECT_STREQ(row.action.UTF8String, "取消");
  // A window that connects again says that instead, and for how long.
  w.reconnectingSince = [NSDate dateWithTimeIntervalSinceNow:-5];
  const MachineRow again = DescribeMachine(kMini, w, a, nil);
  EXPECT_STREQ(again.status.UTF8String, "正在重连…");
  EXPECT_STREQ(again.detail.UTF8String, "mini.local · me · 断开 5 秒，最多重试 2 分钟");
  EXPECT_STREQ(again.action.UTF8String, "显示窗口");
}

TEST(Connections, SoDoTheMenuBarIconAndTheListsLastLine) {
  const auto says = [](ConnectionCounts c) { return std::string([DescribeCounts(c) componentsJoinedByString:@" · "].UTF8String); };
  EXPECT_EQ(says({}), "");
  EXPECT_EQ(says({.connecting = 1}), "正在连接 1 台");
  EXPECT_EQ(says({.live = 2, .connecting = 1, .retrying = 1}), "已连接 2 台 · 正在连接 1 台 · 正在重连 1 台");
  NSString* none = StatusSymbol({});
  NSString* connecting = StatusSymbol({.connecting = 1});
  EXPECT_STRNE(connecting.UTF8String, none.UTF8String);
  EXPECT_STREQ(StatusSymbol({.retrying = 1}).UTF8String, connecting.UTF8String);
  EXPECT_STREQ(StatusSymbol({.live = 1, .connecting = 1}).UTF8String, StatusSymbol({.live = 1}).UTF8String);
  for (NSString* symbol in @[ none, connecting, StatusSymbol({.live = 1}) ]) {
    EXPECT_NE([NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil], nil) << symbol.UTF8String;
  }
}

// A login from the keychain is not written there again: that would be to
// delete it first.
TEST(Connections, OnlyATypedLoginIsSaved) {
  ConnectAttempt* a = [[ConnectAttempt alloc] initTo:@"mini.local" into:Window()];
  EXPECT_FALSE(a.loginIsNew);  // (none at all)
  a->password = "secret";
  EXPECT_TRUE(a.loginIsNew);
  a.automatic = YES;
  EXPECT_FALSE(a.loginIsNew);
}
