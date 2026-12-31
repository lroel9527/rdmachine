// The application's menu, made as at launch but never shown: every item of its
// own does something, and the microphone's say how things stand
// (docs/microphone.md, 2). The application itself is not started.
#import <AppKit/AppKit.h>
#include <gtest/gtest.h>

#import "app_delegate.h"
#include "client_support.h"

using namespace rdmclient;

@interface AppDelegate (Menu)
- (void)buildMenu;
- (void)shareMicrophone:(BOOL)on;
- (BOOL)validateMenuItem:(NSMenuItem*)item;
@end

namespace {

NSMenuItem* Find(NSMenu* menu, NSString* title) {
  for (NSMenuItem* i in menu.itemArray) {
    if ([i.title hasPrefix:title]) return i;
    if (NSMenuItem* in = i.submenu ? Find(i.submenu, title) : nil) return in;
  }
  return nil;
}

NSMenu* Named(NSMenu* bar, NSString* title) {
  for (NSMenuItem* i in bar.itemArray) {
    if ([i.submenu.title isEqualToString:title]) return i.submenu;
  }
  return nil;
}

int Lost(NSMenu* menu, id target) {
  int n = 0;
  for (NSMenuItem* i in menu.itemArray) {
    if (i.submenu) n += Lost(i.submenu, target);
    if (i.target == target && i.action && ![target respondsToSelector:i.action]) {
      ADD_FAILURE() << i.title.UTF8String << " does nothing";
      ++n;
    }
  }
  return n;
}

TEST(Menu, TheMicrophoneIsOffUntilTurnedOnAndSaysWhatIsMissing) {
  NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
  [d removeObjectForKey:kShareMicrophoneKey];
  [d removeObjectForKey:kCancelEchoKey];
  [NSApplication sharedApplication];
  AppDelegate* app = [[AppDelegate alloc] init];
  [app buildMenu];
  NSMenu* bar = NSApp.mainMenu;
  EXPECT_EQ(Lost(bar, app), 0);
  NSMenuItem* microphone = Find(bar, @"让远程电脑使用这台 Mac 的麦克风");
  NSMenuItem* echo = Find(bar, @"消除回声");
  ASSERT_TRUE(microphone && echo);
  // What has to do with sound has a menu of its own, and is nowhere else.
  for (NSString* title in @[ @"播放远程电脑的声音", @"让远程电脑使用这台 Mac 的麦克风", @"消除回声" ]) {
    EXPECT_TRUE([Find(bar, title).menu.title isEqualToString:@"声音"]) << title.UTF8String;
    EXPECT_FALSE(Find(Named(bar, @"显示"), title)) << title.UTF8String;
  }

  EXPECT_TRUE([app validateMenuItem:microphone]);
  EXPECT_EQ(microphone.state, NSControlStateValueOff);
  EXPECT_FALSE([app validateMenuItem:echo]);  // nothing to choose yet
  EXPECT_EQ(echo.state, NSControlStateValueOn);

  __block int told = 0;
  id seen = [NSNotificationCenter.defaultCenter addObserverForName:kMicrophoneChanged object:nil queue:nil
                                                        usingBlock:^(NSNotification*) { ++told; }];
  [app shareMicrophone:YES];  // (as after macOS's question, which no test asks)
  EXPECT_EQ(told, 1);         // the open windows hear of it
  EXPECT_TRUE([app validateMenuItem:microphone]);
  EXPECT_EQ(microphone.state, NSControlStateValueOn);
  EXPECT_EQ([microphone.title hasSuffix:@"（还没有麦克风权限）"], MicrophoneOfferNow().problem == "no_permission");
  EXPECT_TRUE([app validateMenuItem:echo]);
  [app shareMicrophone:NO];
  EXPECT_FALSE(ShareMicrophone());
  [NSNotificationCenter.defaultCenter removeObserver:seen];
  [d removeObjectForKey:kShareMicrophoneKey];
  NSApp.mainMenu = nil;
}

TEST(Menu, TheOverlayHasTheMicrophonesLine) {
  [NSApplication sharedApplication];
  AppDelegate* app = [[AppDelegate alloc] init];
  [app buildMenu];
  NSMenu* fields = Find(NSApp.mainMenu, @"统计信息").submenu;
  bool listed = false;
  for (NSMenuItem* i in fields.itemArray) listed |= [i.representedObject isEqual:@"microphone"] && [i.title isEqualToString:@"麦克风"];
  EXPECT_TRUE(listed);
  NSApp.mainMenu = nil;
}

}  // namespace
