// What the remote window does with the trackpad and with clicks, and when it
// says that nobody can see its picture, and what it reports to the server's
// log. The window is never put on screen, no event is posted, and
// nothing connects anywhere: the controller only records.
#import <AppKit/AppKit.h>
#include <gtest/gtest.h>

#include <initializer_list>
#include <iterator>
#include <vector>

#include "rdmachine/client_report.h"
#include "remote_window.h"

@interface RemoteWindowController (UnderTest)
- (void)checkPictureSeen;
- (void)setPicturePaused:(BOOL)paused;
- (void)report:(const rdm::ClientReport&)r;
- (void)reportWho;
- (void)reportSeen:(BOOL)last;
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
  std::vector<rdm::ClientReport> reports;
}
@property(nonatomic) BOOL outside;  // the pointer is beside the picture
@property(nonatomic) BOOL old;      // the server is one before 7.5
@end
@implementation RecordingController
- (void)send:(const rda_input_event&)ev {
  [self sendGesture:ev];
}
- (BOOL)sendGesture:(const rda_input_event&)ev {
  if (self.old && ev.kind > RDA_INPUT_MAGNIFY) return NO;
  sent.push_back(ev);
  return YES;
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
- (void)report:(const rdm::ClientReport&)r {
  reports.push_back(r);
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
constexpr int64_t kBegan = 1, kChanged = 2, kEnded = 4, kCancelled = 8, kMayBegin = 128;

// Scrolling with a trackpad: points up and left, the phase of the fingers or
// of the momentum.
NSEvent* Scroll(int up, int left, int64_t fingers, int64_t momentum = 0) {
  CGEventRef e = CGEventCreateScrollWheelEvent2(nullptr, kCGScrollEventUnitPixel, 2, up, left, 0);
  CGEventSetIntegerValueField(e, kCGScrollWheelEventScrollPhase, fingers);
  CGEventSetIntegerValueField(e, kCGScrollWheelEventMomentumPhase, momentum);
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}
NSEvent* Wheel(int lines) {
  CGEventRef e = CGEventCreateScrollWheelEvent2(nullptr, kCGScrollEventUnitLine, 2, lines, 0, 0);
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}
NSEvent* Turn(int64_t phase, double degrees) {
  CGEventRef e = CGEventCreate(nullptr);
  CGEventSetType(e, static_cast<CGEventType>(29));
  CGEventSetIntegerValueField(e, static_cast<CGEventField>(110), 5);
  CGEventSetIntegerValueField(e, static_cast<CGEventField>(132), phase);
  CGEventSetDoubleValueField(e, static_cast<CGEventField>(113), degrees);
  NSEvent* n = [NSEvent eventWithCGEvent:e];
  CFRelease(e);
  return n;
}
NSEvent* Click(NSEventType type, NSInteger count) {
  return [NSEvent mouseEventWithType:type
                            location:NSMakePoint(10, 10)
                       modifierFlags:0
                           timestamp:0
                        windowNumber:0
                             context:nil
                         eventNumber:0
                          clickCount:count
                            pressure:1];
}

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

TEST(WindowScroll, ATrackpadsScrollingGoesOverAsItIs) {
  @autoreleasepool {
    Rig r;
    [r.view scrollWheel:Scroll(0, 0, kMayBegin)];
    [r.view scrollWheel:Scroll(-1, 0, kBegan)];
    [r.view scrollWheel:Scroll(-12, 3, kChanged)];
    [r.view scrollWheel:Scroll(0, 0, kChanged)];  // nothing moved: nothing goes
    [r.view scrollWheel:Scroll(0, 0, kEnded)];
    [r.view scrollWheel:Scroll(-9, 0, 0, 1)];
    r.c.outside = YES;  // the momentum goes on wherever the pointer is by then
    [r.view scrollWheel:Scroll(-5, 0, 0, 2)];
    [r.view scrollWheel:Scroll(0, 0, 0, 3)];
    const struct {
      int32_t x, y;
      uint32_t code;
    } want[] = {{0, 0, RDA_SCROLL_CODE(RDA_GESTURE_MAY_BEGIN, 0)}, {0, -1, RDA_SCROLL_CODE(RDA_GESTURE_BEGAN, 0)},
                {-3, -12, RDA_SCROLL_CODE(RDA_GESTURE_CHANGED, 0)}, {0, 0, RDA_SCROLL_CODE(RDA_GESTURE_ENDED, 0)},
                {0, -9, RDA_SCROLL_CODE(0, RDA_GESTURE_BEGAN)}, {0, -5, RDA_SCROLL_CODE(0, RDA_GESTURE_CHANGED)},
                {0, 0, RDA_SCROLL_CODE(0, RDA_GESTURE_ENDED)}};
    ASSERT_EQ(r.c->sent.size(), std::size(want));
    for (size_t i = 0; i < std::size(want); ++i) {
      SCOPED_TRACE(i);
      EXPECT_EQ(r.c->sent[i].kind, RDA_INPUT_PRECISE_SCROLL);
      EXPECT_EQ(r.c->sent[i].delta_x, want[i].x);
      EXPECT_EQ(r.c->sent[i].delta_y, want[i].y);
      EXPECT_EQ(r.c->sent[i].code, want[i].code);
    }
    // Begun beside the picture: this Mac's own, to its end.
    r.c->sent.clear();
    [r.view scrollWheel:Scroll(-1, 0, kBegan)];
    r.c.outside = NO;
    [r.view scrollWheel:Scroll(-12, 0, kChanged)];
    [r.view scrollWheel:Scroll(0, 0, kEnded)];
    [r.view scrollWheel:Scroll(-9, 0, 0, 1)];
    EXPECT_TRUE(r.c->sent.empty());
  }
}

TEST(WindowScroll, AWheelTurnsInLines) {
  @autoreleasepool {
    Rig r;
    [r.view scrollWheel:Wheel(-2)];
    ASSERT_EQ(r.c->sent.size(), 1u);
    EXPECT_EQ(r.c->sent[0].kind, RDA_INPUT_SCROLL);
    EXPECT_EQ(r.c->sent[0].delta_y, -2);
  }
}

TEST(WindowScroll, AnOlderServerGetsLinesAsBefore) {
  @autoreleasepool {
    Rig r;
    r.c.old = YES;
    [r.view scrollWheel:Scroll(0, 0, kMayBegin)];
    [r.view scrollWheel:Scroll(-1, 0, kBegan)];
    for (int i = 0; i < 10; ++i) [r.view scrollWheel:Scroll(-12, 0, kChanged)];
    int32_t lines = 0;
    for (const auto& ev : r.c->sent) {
      EXPECT_EQ(ev.kind, RDA_INPUT_SCROLL);
      lines += ev.delta_y;
    }
    EXPECT_EQ(lines, -12);  // 121 points
    // Upgraded meanwhile and connected again: the next gesture finds out.
    r.c->sent.clear();
    r.c.old = NO;
    [r.view newSession];
    [r.view scrollWheel:Scroll(-3, 0, kBegan)];
    ASSERT_EQ(r.c->sent.size(), 1u);
    EXPECT_EQ(r.c->sent[0].kind, RDA_INPUT_PRECISE_SCROLL);
  }
}

TEST(WindowGestures, TurningAndTheTaps) {
  @autoreleasepool {
    Rig r;
    [r.view rotateWithEvent:Turn(kBegan, 0)];
    [r.view rotateWithEvent:Turn(kChanged, 2.5)];
    [r.view rotateWithEvent:Turn(kEnded, 0)];
    ASSERT_EQ(r.c->sent.size(), 3u);
    EXPECT_EQ(r.c->sent[1].kind, RDA_INPUT_ROTATE);
    EXPECT_NEAR(r.c->sent[1].delta_y, 2.5 * RDA_ROTATE_ONE, 1);
    r.c->sent.clear();
    [r.view smartMagnifyWithEvent:Pinch(0, 0)];
    ASSERT_EQ(r.c->sent.size(), 1u);
    EXPECT_EQ(r.c->sent[0].kind, RDA_INPUT_SMART_MAGNIFY);
    // Three fingers: the pointer first, then ⌃⌘D, down and up.
    r.c->sent.clear();
    [r.view quickLookWithEvent:Pinch(0, 0)];
    ASSERT_EQ(r.c->sent.size(), 3u);
    EXPECT_EQ(r.c->sent[0].kind, RDA_INPUT_MOUSE_MOVE);
    EXPECT_EQ(r.c->sent[1].kind, RDA_INPUT_KEY_DOWN);
    EXPECT_EQ(r.c->sent[2].kind, RDA_INPUT_KEY_UP);
    for (int i : {1, 2}) {
      EXPECT_EQ(r.c->sent[i].code, 0x07u);  // D
      EXPECT_EQ(r.c->sent[i].modifiers, static_cast<uint32_t>(RDA_MOD_CTRL | RDA_MOD_META));
    }
    r.c->sent.clear();
    r.c.outside = YES;
    [r.view quickLookWithEvent:Pinch(0, 0)];
    [r.view smartMagnifyWithEvent:Pinch(0, 0)];
    EXPECT_TRUE(r.c->sent.empty());
  }
}

TEST(WindowClicks, SayWhichInARowTheyAre) {
  @autoreleasepool {
    Rig r;
    [r.view mouseDown:Click(NSEventTypeLeftMouseDown, 1)];
    [r.view mouseUp:Click(NSEventTypeLeftMouseUp, 1)];
    [r.view mouseDown:Click(NSEventTypeLeftMouseDown, 2)];
    [r.view mouseUp:Click(NSEventTypeLeftMouseUp, 2)];
    [r.view mouseMoved:Click(NSEventTypeMouseMoved, 0)];
    ASSERT_EQ(r.c->sent.size(), 5u);
    EXPECT_EQ(r.c->sent[0].delta_x, 1);
    EXPECT_EQ(r.c->sent[1].delta_x, 1);
    EXPECT_EQ(r.c->sent[2].delta_x, 2);
    EXPECT_EQ(r.c->sent[3].delta_x, 2);
    EXPECT_EQ(r.c->sent[4].delta_x, 0);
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

TEST(WindowReport, SaysWhoItIsAndWhatCameAndWasShown) {
  @autoreleasepool {
    RecordingController* c = [[RecordingController alloc] initWithTitle:@"test"];
    [c reportWho];
    ASSERT_EQ(c->reports.size(), 1u);
    ASSERT_TRUE(c->reports[0].who);
    const rdm::ClientReport::Who who = *c->reports[0].who;
    EXPECT_EQ(who.version, rdm::VersionString());
    EXPECT_FALSE(who.system.empty());
    EXPECT_EQ(who.width, static_cast<int32_t>(c.window.contentView.bounds.size.width));
    EXPECT_EQ(who.scale, c.window.backingScaleFactor);
    EXPECT_FALSE(who.full_screen);
    EXPECT_EQ(who.lost, "");
    // After a lost connection it says so, once.
    [c lostBecause:@"connection_lost"];
    [c reportWho];
    [c reportWho];
    EXPECT_EQ(c->reports[1].who->lost, "connection_lost");
    EXPECT_LT(c->reports[1].who->away_s, 5);
    EXPECT_EQ(c->reports[2].who->lost, "");
    // Pictures: all that came count, and those that got to the screen.
    c->reports.clear();
    std::vector<uint8_t> px(64 * 64 * 4, 0x80);
    rda_image img{};
    img.data = px.data();
    img.width = img.height = 64;
    img.stride = 64 * 4;
    for (int i = 0; i < 3; ++i) {
      px[0] = static_cast<uint8_t>(i);
      [c frame:&img changed:nullptr count:0];
      LetPass(0.05);
    }
    [c serverSilent:YES];
    [c serverSilent:NO];
    [c reportSeen:YES];
    ASSERT_EQ(c->reports.size(), 1u);
    ASSERT_TRUE(c->reports[0].seen);
    const rdm::ClientReport::Seen seen = *c->reports[0].seen;
    EXPECT_EQ(seen.came, 3u);
    EXPECT_EQ(seen.shown, 3u);
    EXPECT_GT(seen.latest, 0);
    EXPECT_LT(seen.latest, 1000);
    EXPECT_EQ(seen.silences, 1u);
    EXPECT_GE(seen.silent_s, 4);  // it is noticed after four seconds
    [c reportSeen:YES];
    EXPECT_EQ(c->reports.size(), 1u);  // nothing since
    [c endSession];
  }
}
