// The shortcuts this Mac would take for itself before any application sees
// them (⌘Tab, Spotlight, Mission Control, screenshots), for the remote Mac
// instead, while its window is full screen and in front (显示 > 全屏时系统快捷键
// 发给对方; docs/decisions.md). It is an event tap ahead of the system, as
// virtual machines do it, and needs the Accessibility permission.
#pragma once
#include "client_support.h"

@class RemoteWindowController;

namespace rdmclient {

// A key with ⌘, ⌃, ⌥ and ⇧ (other modifier bits do not count).
struct Shortcut {
  uint16_t key = 0;
  NSEventModifierFlags mods = 0;
  bool operator==(const Shortcut&) const = default;
};

// Which of the system's shortcuts go to the remote Mac. `listed`: what
// CopySymbolicHotKeys gives. These stay here: switching the input source
// (`input_source`) and the emoji picker, as typing is done with this Mac's
// input method; Force Quit, for getting out of anything; accessibility,
// which is this user's; and the keys that have no code on the wire (🌐, the
// brightness and Mission Control keys).
std::vector<Shortcut> ShortcutsForRemote(NSArray* listed, const std::vector<Shortcut>& input_source);

// Decides key by key which events go over.
class ShortcutTaker {
 public:
  void Set(std::vector<Shortcut> shortcuts) { shortcuts_ = std::move(shortcuts); }
  // `in_front`: a remote window is full screen and in front now. The key-up
  // of a key that went over goes over too, whatever is held or in front by
  // then: the remote Mac would keep it down.
  bool Takes(bool down, uint16_t key, NSEventModifierFlags mods, bool in_front);
  // No more key-ups will be seen (the tap goes): the window that had the keys
  // lets go of them itself, or gets their end the ordinary way.
  void Forget() { down_.clear(); }

 private:
  std::vector<Shortcut> shortcuts_;
  std::set<uint16_t> down_;
};

// 显示 > 全屏时系统快捷键发给对方 (off until the user turns it on).
extern NSString* const kGrabShortcutsKey;
bool GrabShortcuts();
// On, and allowed by macOS (the Accessibility permission).
bool GrabShortcutsWorks();

}  // namespace rdmclient

@interface KeyboardGrab : NSObject
// `target`: the remote window that is full screen and in front now, or nil.
// Main thread, as everything here.
- (instancetype)initWithTarget:(RemoteWindowController* (^)(void))target;
// Turns the tap on or off by the setting, the permission and whether this
// application is active. By itself when the application comes to the front or
// leaves it; to be called when the setting changes.
- (void)update;
@end
