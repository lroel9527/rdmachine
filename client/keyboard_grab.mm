#include "keyboard_grab.h"

#include "remote_window.h"

namespace rdmclient {

namespace {

constexpr NSEventModifierFlags kFour = NSEventModifierFlagCommand | NSEventModifierFlagControl |
                                       NSEventModifierFlagOption | NSEventModifierFlagShift;

NSEventModifierFlags FromCarbon(int m) {
  return (m & cmdKey ? NSEventModifierFlagCommand : 0) | (m & controlKey ? NSEventModifierFlagControl : 0) |
         (m & optionKey ? NSEventModifierFlagOption : 0) | (m & shiftKey ? NSEventModifierFlagShift : 0);
}

// F1 to F12, by key code. (F13 and up are brightness keys on some keyboards.)
bool IsFunctionKey(int key) {
  static const std::set<int> keys = {kVK_F1, kVK_F2, kVK_F3, kVK_F4,  kVK_F5,  kVK_F6,
                                     kVK_F7, kVK_F8, kVK_F9, kVK_F10, kVK_F11, kVK_F12};
  return keys.count(key) != 0;
}

bool IsArrow(int key) {
  return key == kVK_LeftArrow || key == kVK_RightArrow || key == kVK_UpArrow || key == kVK_DownArrow;
}

// What the user set for "select the previous / next input source"
// (AppleSymbolicHotKeys 60 and 61: character, key code, modifiers).
std::vector<Shortcut> InputSourceShortcuts() {
  std::vector<Shortcut> out;
  NSUserDefaults* d = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.symbolichotkeys"];
  NSDictionary* all = [d dictionaryForKey:@"AppleSymbolicHotKeys"];
  for (NSString* id_ in @[ @"60", @"61" ]) {
    NSDictionary* entry = all[id_];
    NSArray* p = [entry isKindOfClass:NSDictionary.class] ? [entry valueForKeyPath:@"value.parameters"] : nil;
    if ([p isKindOfClass:NSArray.class] && p.count == 3) {
      out.push_back({static_cast<uint16_t>([p[1] intValue]),
                     static_cast<NSEventModifierFlags>([p[2] unsignedLongValue]) & kFour});
    } else {  // as macOS ships them
      out.push_back({kVK_Space, NSEventModifierFlagControl |
                                    ([id_ isEqualToString:@"61"] ? NSEventModifierFlagOption : 0)});
    }
  }
  return out;
}

}  // namespace

std::vector<Shortcut> ShortcutsForRemote(NSArray* listed, const std::vector<Shortcut>& input_source) {
  std::vector<Shortcut> stay = {
      {kVK_Space, NSEventModifierFlagControl | NSEventModifierFlagCommand},  // emoji and symbols
      {kVK_Escape, NSEventModifierFlagOption | NSEventModifierFlagCommand},  // Force Quit
      {kVK_Escape, NSEventModifierFlagOption | NSEventModifierFlagCommand | NSEventModifierFlagShift},
      {kVK_Escape, NSEventModifierFlagOption},                           // speak the selection
      {kVK_F5, NSEventModifierFlagCommand},                              // VoiceOver
      {kVK_F5, NSEventModifierFlagCommand | NSEventModifierFlagOption},  // accessibility shortcuts
  };
  stay.insert(stay.end(), input_source.begin(), input_source.end());
  std::vector<Shortcut> out;
  for (NSDictionary* d in listed) {
    if (![d[(__bridge NSString*)kHISymbolicHotKeyEnabled] boolValue]) continue;
    const int key = [d[(__bridge NSString*)kHISymbolicHotKeyCode] intValue];
    const int carbon = [d[(__bridge NSString*)kHISymbolicHotKeyModifiers] intValue];
    if (key < 0 || key > 127 || rda_keycode_from_mac(static_cast<uint32_t>(key)) == 0) continue;
    const Shortcut s{static_cast<uint16_t>(key), FromCarbon(carbon)};
    const bool fn = (carbon & kEventKeyModifierFnMask) != 0;  // arrows and function keys always have it
    if (fn && !IsArrow(key) && !IsFunctionKey(key)) continue;  // with 🌐
    // A bare key is the system's only if it is a function key (F11).
    const bool held = (s.mods & ~NSEventModifierFlagShift) != 0;
    if (!held && !IsFunctionKey(key)) continue;
    if (std::find(stay.begin(), stay.end(), s) != stay.end()) continue;
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  }
  return out;
}

bool ShortcutTaker::Takes(bool down, uint16_t key, NSEventModifierFlags mods, bool in_front) {
  if (!down) return down_.erase(key) != 0;
  if (!in_front || std::find(shortcuts_.begin(), shortcuts_.end(), Shortcut{key, mods & kFour}) == shortcuts_.end()) {
    down_.erase(key);  // (its last key-up may have come while there was no tap)
    return false;
  }
  down_.insert(key);
  return true;
}

NSString* const kGrabShortcutsKey = @"GrabShortcutsInFullScreen";

bool GrabShortcuts() { return [NSUserDefaults.standardUserDefaults boolForKey:kGrabShortcutsKey]; }

bool GrabShortcutsWorks() { return GrabShortcuts() && AXIsProcessTrusted(); }

}  // namespace rdmclient

using namespace rdmclient;

@implementation KeyboardGrab {
  RemoteWindowController* (^_target)(void);
  ShortcutTaker _taker;
  CFMachPortRef _tap;
  CFRunLoopSourceRef _source;
}

- (instancetype)initWithTarget:(RemoteWindowController* (^)(void))target {
  if (!(self = [super init])) return nil;
  _target = [target copy];
  NSNotificationCenter* c = NSNotificationCenter.defaultCenter;
  [c addObserver:self selector:@selector(update) name:NSApplicationDidBecomeActiveNotification object:nil];
  [c addObserver:self selector:@selector(update) name:NSApplicationDidResignActiveNotification object:nil];
  [self update];
  return self;
}

- (void)dealloc {
  [self removeTap];
}

- (void)removeTap {
  _taker.Forget();
  if (!_tap) return;
  CGEventTapEnable(_tap, false);
  CFRunLoopRemoveSource(CFRunLoopGetMain(), _source, kCFRunLoopCommonModes);
  CFRelease(_source);
  CFMachPortInvalidate(_tap);
  CFRelease(_tap);
  _source = nullptr;
  _tap = nullptr;
}

// Called by macOS on the main run loop before it does anything with the key
// itself. nullptr: the key is ours. (A client that hangs loses the tap after
// about a second, and one that ends loses it at once: the keys are this
// Mac's again.)
static CGEventRef OnKey(CGEventTapProxy, CGEventType type, CGEventRef event, void* user) {
  auto* me = (__bridge KeyboardGrab*)user;
  if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
    if (me->_tap) CGEventTapEnable(me->_tap, true);
    return event;
  }
  @autoreleasepool {
    RemoteWindowController* target = me->_target();
    const auto key = static_cast<uint16_t>(CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
    const auto mods = static_cast<NSEventModifierFlags>(CGEventGetFlags(event));
    if (!me->_taker.Takes(type == kCGEventKeyDown, key, mods, target != nil)) return event;
    // Without a window in front any more it has let go of its keys itself
    // (releaseHeld).
    if (NSEvent* e = target ? [NSEvent eventWithCGEvent:event] : nil) [target key:e];
    return nullptr;
  }
}

- (void)update {
  if (!GrabShortcuts() || !NSApp.active || !AXIsProcessTrusted()) return [self removeTap];
  // As they are set now: the user may have changed them.
  CFArrayRef listed = nullptr;
  if (CopySymbolicHotKeys(&listed) == noErr && listed) {
    _taker.Set(ShortcutsForRemote((__bridge NSArray*)listed, InputSourceShortcuts()));
    CFRelease(listed);
  }
  if (_tap) return;
  const CGEventMask keys = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
  void* user = (__bridge void*)self;
  _tap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault, keys, &OnKey, user);
  if (!_tap) {
    NSLog(@"system shortcuts: macOS gave no event tap");
    return;
  }
  _source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, _tap, 0);
  CFRunLoopAddSource(CFRunLoopGetMain(), _source, kCFRunLoopCommonModes);
}

@end
