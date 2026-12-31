// What the remote window does with a pinch, and when it says that nobody can
// see its picture. The window is never put on screen, no event is posted, and
// nothing connects anywhere: the controller only records.
#import <AppKit/AppKit.h>
#include <gtest/gtest.h>

#include <initializer_list>
#include <vector>

#include "remote_window.h"

@interface RemoteWindowController (UnderTest)
- (void)checkPictureSeen;
- (void)setPicturePaused:(BOOL)paused;
@end

// Shown or hidden as the test says.
@interface PretendWindow : NSWindow
@property(nonatomic) BOOL seen;
@end
@implementation PretendWindow
- (NSWindowOcclusionState)occlusionState {
  return self.seen ? NSWindowOcclusionStateVisible : static_cast<NSWindowOcclusionState>(0);
}
@end

@interface RecordingController : RemoteWindowController {
 @public
  std::vector<rda_input_event> sent;
  std::vector<bool> paused;
}
@property(nonatomic) BOOL outside;  // the pointer is beside the picture
@end
@implementation RecordingController
- (void)send:(const rda_input_event&)ev {
  sent.push_back(ev);
}
- (BOOL)streamPoint:(NSPoint)p x:(int32_t*)x y:(int32_t*)y clamp:(BOOL)clamp {
  if (self.outside && !clamp) return NO;
  *x = 300;
  *y = 200;
  return YES;
}
- (void)setPicturePaused:(BOOL)p {
  paused.push_back(p);
}
@end

namespace {

// A pinch event as AppKit hands it to a view (rdaccel's inject_mac.mm makes
// the same ones on the other side).
NSEvent* Pinch(int64_t phase, double magnification, CGEventFlags flags = 0) {
  CGEventRef e = CGEventCreate(nullptr);
  CGEventSetType(e, static_cast<CGEventType>(29));
  CGEventSetIntegerValueField(e, static_cast<CGEventField>(110), 8);
  CGEventSetIntegerValueField(e, static_cast<CGEventField>(132), phase);
  CGEventSetDoubleValueField(e, static_cast<CGEventField>(113), magnification);
  CGEventSetFlags(e, flags);
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}
constexpr int64_t kBegan = 1, kChanged = 2, kEnded = 4, kCancelled = 8;

struct Rig {
  RecordingController* c = [[RecordingController alloc] initWithTitle:@"test"];
  RemoteView* view = [[RemoteView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
  Rig() { view.owner = c; }
};

void LetPass(double seconds) { [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]]; }

}  // namespace

TEST(WindowPinch, GoesOverWithItsPhasesAndAddsUp) {
  @autoreleasepool {
    Rig r;
    [r.view magnifyWithEvent:Pinch(kBegan, 0)];
    double total = 0;
    for (int i = 0; i < 100; ++i) {
      [r.view magnifyWithEvent:Pinch(kChanged, 0.0012345)];
      total += 0.0012345;
    }
    [r.view magnifyWithEvent:Pinch(kChanged, -0.02, kCGEventFlagMaskCommand)];
    total -= 0.02;
    [r.view magnifyWithEvent:Pinch(kEnded, 0)];
    ASSERT_EQ(r.c->sent.size(), 103u);
    int64_t sum = 0;
    for (const auto& ev : r.c->sent) {
      EXPECT_EQ(ev.kind, RDA_INPUT_MAGNIFY);
      EXPECT_EQ(ev.x, 300);
      EXPECT_EQ(ev.y, 200);
      sum += ev.delta_y;
    }
    EXPECT_EQ(r.c->sent.front().code, static_cast<uint32_t>(RDA_GESTURE_BEGAN));
    EXPECT_EQ(r.c->sent[1].code, static_cast<uint32_t>(RDA_GESTURE_CHANGED));
    EXPECT_EQ(r.c->sent.back().code, static_cast<uint32_t>(RDA_GESTURE_ENDED));
    EXPECT_EQ(r.c->sent[101].modifiers, static_cast<uint32_t>(RDA_MOD_META));
    EXPECT_NEAR(static_cast<double>(sum) / RDA_MAGNIFY_ONE, total, 2.0 / RDA_MAGNIFY_ONE);
  }
}

TEST(WindowPinch, OneThatBeganBesideThePictureStaysHere) {
  @autoreleasepool {
    Rig r;
    r.c.outside = YES;
    [r.view magnifyWithEvent:Pinch(kBegan, 0)];
    r.c.outside = NO;
    [r.view magnifyWithEvent:Pinch(kChanged, 0.1)];
    [r.view magnifyWithEvent:Pinch(kEnded, 0)];
    EXPECT_TRUE(r.c->sent.empty());
    // One that began in it goes on to its end wherever the pointer is.
    [r.view magnifyWithEvent:Pinch(kBegan, 0)];
    r.c.outside = YES;
    [r.view magnifyWithEvent:Pinch(kCancelled, 0)];
    ASSERT_EQ(r.c->sent.size(), 2u);
    EXPECT_EQ(r.c->sent[1].code, static_cast<uint32_t>(RDA_GESTURE_CANCELLED));
    // ... and is over then.
    [r.view magnifyWithEvent:Pinch(kChanged, 0.1)];
    EXPECT_EQ(r.c->sent.size(), 2u);
  }
}

TEST(WindowSeen, HiddenCountsAfterAWhileAndSeenAtOnce) {
  @autoreleasepool {
    Rig r;
    PretendWindow* w = [[PretendWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                                        styleMask:NSWindowStyleMaskBorderless
                                                          backing:NSBackingStoreBuffered
                                                            defer:YES];
    w.releasedWhenClosed = NO;
    r.c.window.delegate = nil;
    [r.c setValue:w forKey:@"window"];
    ASSERT_EQ(r.c.window, w);
    // A glance at another desktop: nothing is said but that it is seen.
    w.seen = NO;
    [r.c checkPictureSeen];
    LetPass(1.0);
    w.seen = YES;
    [r.c checkPictureSeen];
    EXPECT_EQ(r.c->paused, std::vector<bool>({false}));
    LetPass(1.5);
    EXPECT_EQ(r.c->paused.size(), 1u);
    // Gone for longer. Told again meanwhile that it is hidden: the time
    // starts again, and it is still said once.
    r.c->paused.clear();
    w.seen = NO;
    [r.c checkPictureSeen];
    LetPass(0.5);
    [r.c checkPictureSeen];
    LetPass(1.7);
    EXPECT_TRUE(r.c->paused.empty());
    LetPass(0.6);
    EXPECT_EQ(r.c->paused, std::vector<bool>({true}));
    w.seen = YES;
    [r.c checkPictureSeen];
    EXPECT_EQ(r.c->paused, std::vector<bool>({true, false}));
    // The screens go to sleep under a window that nothing covers. (Posted in
    // this process only.)
    r.c->paused.clear();
    NSNotificationCenter* workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace postNotificationName:NSWorkspaceScreensDidSleepNotification object:nil];
    LetPass(2.3);
    EXPECT_EQ(r.c->paused, std::vector<bool>({true}));
    [workspace postNotificationName:NSWorkspaceScreensDidWakeNotification object:nil];
    EXPECT_EQ(r.c->paused, std::vector<bool>({true, false}));
    [r.c endSession];
  }
}
