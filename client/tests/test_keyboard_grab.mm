// Which of the system's shortcuts go to the remote Mac (keyboard_grab.h). No
// event tap is made here: it would sit in front of this Mac's keyboard.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#include <gtest/gtest.h>

#include <algorithm>

#include "keyboard_grab.h"

using namespace rdmclient;

namespace {

// (Carbon names it in an enumeration of its own.)
constexpr int kFn = kEventKeyModifierFnMask;

constexpr NSEventModifierFlags kCmd = NSEventModifierFlagCommand, kCtrl = NSEventModifierFlagControl,
                               kOpt = NSEventModifierFlagOption, kShift = NSEventModifierFlagShift;

NSDictionary* Listed(int key, int carbon, BOOL on = YES) {
  return @{(__bridge NSString*)kHISymbolicHotKeyCode : @(key),
           (__bridge NSString*)kHISymbolicHotKeyModifiers : @(carbon),
           (__bridge NSString*)kHISymbolicHotKeyEnabled : @(on)};
}

bool Has(const std::vector<Shortcut>& all, uint16_t key, NSEventModifierFlags mods) {
  return std::find(all.begin(), all.end(), Shortcut{key, mods}) != all.end();
}

const std::vector<Shortcut> kInputSource = {{kVK_Space, kCtrl}, {kVK_Space, kCtrl | kOpt}};

}  // namespace

TEST(KeyboardGrab, TheSystemsShortcutsGoOver) {
  NSArray* listed = @[
    Listed(kVK_Tab, cmdKey), Listed(kVK_Tab, cmdKey | shiftKey), Listed(kVK_Space, cmdKey),
    Listed(kVK_LeftArrow, controlKey | kFn), Listed(kVK_UpArrow, controlKey | kFn),
    Listed(kVK_ANSI_4, cmdKey | shiftKey), Listed(kVK_ANSI_4, cmdKey | controlKey | shiftKey),
    Listed(kVK_F11, kFn), Listed(kVK_ANSI_Grave, cmdKey)
  ];
  const auto s = ShortcutsForRemote(listed, kInputSource);
  EXPECT_EQ(s.size(), listed.count);
  EXPECT_TRUE(Has(s, kVK_Tab, kCmd));
  EXPECT_TRUE(Has(s, kVK_Space, kCmd));
  EXPECT_TRUE(Has(s, kVK_LeftArrow, kCtrl));
  EXPECT_TRUE(Has(s, kVK_ANSI_4, kCmd | kShift));
  EXPECT_TRUE(Has(s, kVK_F11, 0));
}

TEST(KeyboardGrab, WhatBelongsToThisMacStays) {
  NSArray* listed = @[
    Listed(kVK_Space, controlKey), Listed(kVK_Space, controlKey | optionKey),  // the input source
    Listed(kVK_Space, controlKey | cmdKey),                                    // emoji
    Listed(kVK_Escape, cmdKey | optionKey),                                    // Force Quit
    Listed(kVK_F5, cmdKey | kFn),                          // VoiceOver
    Listed(kVK_ANSI_F, kFn),                               // with the globe key
    Listed(kVK_F14, kFn), Listed(kVK_F15, kFn),  // brightness
    Listed(160, kFn),  // the Mission Control key: no code on the wire
    Listed(65535, 0), Listed(kVK_ANSI_A, shiftKey),
    Listed(kVK_Tab, cmdKey, NO),  // turned off in System Settings: an ordinary key, which the window gets
  ];
  EXPECT_TRUE(ShortcutsForRemote(listed, kInputSource).empty());
  // The input source's as the user set them, not as shipped.
  const auto s = ShortcutsForRemote(@[ Listed(kVK_Space, controlKey), Listed(kVK_Space, cmdKey) ],
                                    {{kVK_Space, kCmd}});
  EXPECT_TRUE(Has(s, kVK_Space, kCtrl));
  EXPECT_FALSE(Has(s, kVK_Space, kCmd));
}

TEST(KeyboardGrab, ThisMacsOwnListIsUnderstood) {
  CFArrayRef list = nullptr;
  ASSERT_EQ(CopySymbolicHotKeys(&list), noErr);
  NSArray* listed = CFBridgingRelease(list);
  const auto s = ShortcutsForRemote(listed, kInputSource);
  for (const Shortcut& k : s) EXPECT_NE(rda_keycode_from_mac(k.key), 0u) << k.key;
  EXPECT_FALSE(Has(s, kVK_Escape, kCmd | kOpt));
  std::printf("%zu of %lu system shortcuts would go over\n", s.size(), static_cast<unsigned long>(listed.count));
}

TEST(KeyboardGrab, OnlyWithARemoteWindowInFrontAndToTheKeysEnd) {
  ShortcutTaker t;
  t.Set({{kVK_Tab, kCmd}});
  EXPECT_FALSE(t.Takes(true, kVK_Tab, kCmd, false));  // not full screen, or not in front
  EXPECT_FALSE(t.Takes(false, kVK_Tab, kCmd, false));
  EXPECT_FALSE(t.Takes(true, kVK_Tab, 0, true));  // a plain Tab takes the ordinary way
  EXPECT_FALSE(t.Takes(false, kVK_Tab, 0, true));
  // Other bits (caps lock, fn) do not count.
  EXPECT_TRUE(t.Takes(true, kVK_Tab, kCmd | NSEventModifierFlagCapsLock | NSEventModifierFlagFunction, true));
  EXPECT_TRUE(t.Takes(true, kVK_Tab, kCmd, true));  // repeating
  EXPECT_TRUE(t.Takes(false, kVK_Tab, 0, false));   // ⌘ let go first, the window gone: its end goes all the same
  EXPECT_FALSE(t.Takes(false, kVK_Tab, 0, true));   // once
}

TEST(KeyboardGrab, AKeyUpThatWasNeverSeenTakesNoLaterOne) {
  // ⌘Tab went over and the window left the front before Tab came up: no tap
  // was there to see it. The Tab pressed next is the application's own, and
  // so is its end.
  ShortcutTaker t;
  t.Set({{kVK_Tab, kCmd}});
  EXPECT_TRUE(t.Takes(true, kVK_Tab, kCmd, true));
  EXPECT_FALSE(t.Takes(true, kVK_Tab, 0, true));
  EXPECT_FALSE(t.Takes(false, kVK_Tab, 0, true));
  // The same when the tap went in between.
  EXPECT_TRUE(t.Takes(true, kVK_Tab, kCmd, true));
  t.Forget();
  EXPECT_FALSE(t.Takes(false, kVK_Tab, 0, true));
}
