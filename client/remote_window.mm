#include "remote_window.h"

#include "app_update.h"
#include "ime_typist.h"
#include "keyboard_grab.h"
#include "picture_presenter.h"
#include "report_book.h"

#include <map>
#include <utility>

using namespace rdmclient;

// What ImeOutlets (below) calls.
@interface RemoteWindowController (InputMethod)
- (NSTextInputContext*)imeContextOf:(int)window;
- (void)imeSend:(const rdm::ImeInput&)m;
- (void)imeSendKey:(const rdm::ImeKeyEvent&)e;
- (void)imeModeChanged:(BOOL)on;
- (void)keyGoes:(const rdm::ImeKeyEvent&)e from:(int)window;
@end

namespace {

int64_t NowMs() { return static_cast<int64_t>(rda_now_us() / 1000); }

// This Mac's input source icons by input source id, drawn once in this
// process: fingerprint and PNG (empty: it has none). Main thread.
std::map<std::string, std::pair<std::string, std::vector<uint8_t>>>& ImeIcons() {
  static auto* icons = new std::map<std::string, std::pair<std::string, std::vector<uint8_t>>>();
  return *icons;
}

// What ImeTypist says to the server and to this Mac's input method, for the
// main window's controller (which owns both).
class ImeOutlets final : public ImeTypist::Wire, public ImeTypist::Local {
 public:
  explicit ImeOutlets(RemoteWindowController* w) : w_(w) {}
  void Send(const rdm::ImeInput& m) override { [w_ imeSend:m]; }
  void SendKey(const rdm::ImeKeyEvent& e) override { [w_ imeSendKey:e]; }
  bool Handle(const ImeTypist::Key& k) override {
    return [[w_ imeContextOf:k.window] handleEvent:(__bridge NSEvent*)k.event.get()];
  }
  void Drop(int window) override { [[w_ imeContextOf:window] discardMarkedText]; }
  void Moved(int window) override { [[w_ imeContextOf:window] invalidateCharacterCoordinates]; }
  void OffersChanged() override {
    // AppKit asks -inputContext again at the end of the event loop's pass;
    // this makes sure there is one without an event here.
    [NSApp setWindowsNeedUpdate:YES];
    [NSApp updateWindows];
  }
  void ModeChanged(bool on) override { [w_ imeModeChanged:on]; }
  void KeyGoes(int window, const rdm::ImeKeyEvent& e) override { [w_ keyGoes:e from:window]; }
  double Width(const std::string& text) override {
    return [NS(text) sizeWithAttributes:@{NSFontAttributeName : [NSFont systemFontOfSize:100]}].width;
  }
  std::string Source(std::string* icon) override {
    const std::string id = CurrentInputSourceId();
    if (id.empty()) return id;
    auto it = ImeIcons().find(id);
    if (it == ImeIcons().end()) {
      std::vector<uint8_t> png = InputSourceIconPng(id);
      std::string fp = png.empty() ? std::string() : rdm::ImeIconFingerprint(png);
      it = ImeIcons().emplace(id, std::make_pair(std::move(fp), std::move(png))).first;
    }
    *icon = it->second.first;
    return id;
  }
  bool Icon(const std::string& icon, std::string* source, std::vector<uint8_t>* png) override {
    for (const auto& [id, i] : ImeIcons()) {
      if (i.first != icon || i.second.empty()) continue;
      *source = id;
      *png = i.second;
      return true;
    }
    return false;
  }

 private:
  __unsafe_unretained RemoteWindowController* w_;  // it owns this
};

ImeTypist::Key KeyOf(NSEvent* e, int window) {
  ImeTypist::Key k;
  using Kind = ImeTypist::Key::Kind;
  k.kind = e.type == NSEventTypeKeyDown ? Kind::kDown : e.type == NSEventTypeKeyUp ? Kind::kUp : Kind::kModifier;
  k.key = e.keyCode;
  k.code = rda_keycode_from_mac(e.keyCode);
  k.modifiers = Modifiers(e.modifierFlags);
  k.shortcut = (e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0;
  if (k.kind == Kind::kModifier) {
    const NSEventModifierFlags flag = FlagOfModifierKey(e.keyCode);
    if (flag == 0) k.code = 0;
    k.caps = flag == NSEventModifierFlagCapsLock;
    k.on = (e.modifierFlags & flag) != 0;
  }
  k.window = window;
  k.event = std::shared_ptr<const void>(CFBridgingRetain(e), [](const void* p) { CFRelease(p); });
  return k;
}

}  // namespace

@implementation ExtraDisplayWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

namespace rdmclient {

void OnStreamInfo(void* user, int32_t w, int32_t h) {
  [(__bridge RemoteWindowController*)user streamInfo:w height:h];
}
void OnFrame(void* user, const rda_image* img, const rda_rect* changed, size_t n, const rda_frame_info*) {
  [(__bridge RemoteWindowController*)user frame:img changed:changed count:n];
}
void OnCursor(void* user, const rda_cursor_state* c) { [(__bridge RemoteWindowController*)user cursor:c]; }
void OnMessage(void* user, uint32_t type, const uint8_t* payload, size_t n) {
  if (type == rdm::kImeStateMessageType) {
    if (auto s = rdm::DecodeImeState(std::string(reinterpret_cast<const char*>(payload), n))) {
      [(__bridge RemoteWindowController*)user imeStateReport:*s];
    }
    return;
  }
  if (type != rdm::kSessionStatsMessageType) return;
  if (auto r = rdm::DecodeSessionStats(std::string(reinterpret_cast<const char*>(payload), n))) {
    [(__bridge RemoteWindowController*)user statsReport:*r];
  }
}

}  // namespace rdmclient

@implementation RemoteView {
  NSTrackingArea* _tracking;
  double _scrollX, _scrollY;  // fractions of a line not sent yet
  double _pointsX, _pointsY;  // ... of a point, scrolling with a trackpad
  BOOL _scrolling;            // two fingers began to scroll in the picture and go on (or their momentum does)
  BOOL _lines;                // the server takes wheel lines only, as the last try showed
  BOOL _gesturing;            // a pinch or a turn that began in the picture is under way
  double _gestured;           // what of it is not sent yet, in the wire's unit
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }

// A text field for macOS only while one over there takes text: as on that Mac,
// where nothing takes text no input method is active and no input source
// indicator shows (scrolling Claude's conversation moved its focus off the
// text field, and the indicator kept popping up here). AppKit asks again at
// the end of each pass of the event loop.
- (NSTextInputContext*)inputContext {
  return [self.owner imeOffersText] ? [super inputContext] : nil;
}

- (NSTextInputContext*)imeContext {
  return [super inputContext];
}

// A new session: nothing of the last one goes on, and its server may take more.
- (void)newSession {
  _scrolling = _gesturing = _lines = NO;
}

- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  if (_tracking) [self removeTrackingArea:_tracking];
  _tracking = [[NSTrackingArea alloc]
      initWithRect:self.bounds
           options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved |
                   (self.trackAlways ? NSTrackingActiveAlways : NSTrackingActiveInKeyWindow) | NSTrackingInVisibleRect
             owner:self
          userInfo:nil];
  [self addTrackingArea:_tracking];
}

- (void)resetCursorRects {
  NSCursor* c = [self.owner remoteCursor];
  [self addCursorRect:self.bounds cursor:c ?: NSCursor.arrowCursor];
}

- (void)mouseEntered:(NSEvent*)e {
  self.pointerInside = YES;
  [self.owner placeCursor];
}
- (void)mouseExited:(NSEvent*)e {
  self.pointerInside = NO;
  [self.owner placeCursor];
}

- (void)pointer:(NSEvent*)e kind:(rda_input_kind)kind {
  rda_input_event ev = Event(kind);
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  // A drag that leaves the picture (past the window's edge, into the bars
  // beside it) goes on along its edge, and the button is let go there: the
  // server must see the release, or it keeps dragging.
  const BOOL dragging = kind != RDA_INPUT_MOUSE_DOWN && [self.owner buttonHeld];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:dragging]) return;
  if (kind != RDA_INPUT_MOUSE_MOVE) {
    ev.code = ButtonOf(e);
    if (ev.code == 0) return;
    // Which click in a row it is, as this Mac counted (by its double-click
    // speed): the network may change the time between two of them.
    ev.delta_x = static_cast<int32_t>(e.clickCount);
  }
  ev.modifiers = Modifiers(e.modifierFlags);
  [self.owner send:ev];
}

- (void)mouseMoved:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_MOVE]; }
- (void)mouseDragged:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_MOVE]; }
- (void)rightMouseDragged:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_MOVE]; }
- (void)otherMouseDragged:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_MOVE]; }
- (void)mouseDown:(NSEvent*)e {
  [self.owner imeMouseDown];
  [self pointer:e kind:RDA_INPUT_MOUSE_DOWN];
}
- (void)mouseUp:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_UP]; }
- (void)rightMouseDown:(NSEvent*)e {
  [self.owner imeMouseDown];
  [self pointer:e kind:RDA_INPUT_MOUSE_DOWN];
}
- (void)rightMouseUp:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_UP]; }
- (void)otherMouseDown:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_DOWN]; }
- (void)otherMouseUp:(NSEvent*)e { [self pointer:e kind:RDA_INPUT_MOUSE_UP]; }

static uint32_t GesturePhase(NSEventPhase p) {
  switch (p) {
    case NSEventPhaseBegan: return RDA_GESTURE_BEGAN;
    case NSEventPhaseChanged: return RDA_GESTURE_CHANGED;
    case NSEventPhaseEnded: return RDA_GESTURE_ENDED;
    case NSEventPhaseCancelled: return RDA_GESTURE_CANCELLED;
    case NSEventPhaseMayBegin: return RDA_GESTURE_MAY_BEGIN;
    default: return 0;
  }
}

// A trackpad's scrolling goes over as it is (7.5.0): points, where in the
// movement it is, and the momentum it goes on with, so the page over there
// moves as one here does, and two fingers sideways turn its pages. NO: the
// server does not take it (older than 7.5.0).
- (BOOL)preciseScroll:(NSEvent*)e {
  rda_input_event ev = Event(RDA_INPUT_PRECISE_SCROLL);
  const uint32_t fingers = GesturePhase(e.phase), momentum = GesturePhase(e.momentumPhase);
  if (fingers == RDA_GESTURE_BEGAN || fingers == RDA_GESTURE_MAY_BEGIN) _lines = NO;  // try again with each gesture
  if (_lines) return NO;
  const BOOL changed = fingers == RDA_GESTURE_CHANGED || momentum == RDA_GESTURE_CHANGED;
  // One that began in the picture goes on to its end wherever the pointer is.
  const BOOL goesOn = _scrolling && (momentum != 0 || (fingers != 0 && fingers != RDA_GESTURE_BEGAN &&
                                                       fingers != RDA_GESTURE_MAY_BEGIN));
  if ((fingers || momentum) && !goesOn && fingers != RDA_GESTURE_BEGAN && fingers != RDA_GESTURE_MAY_BEGIN) return YES;
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:goesOn]) return YES;
  if (!goesOn && (fingers || momentum)) _pointsX = _pointsY = 0;
  _pointsX += -e.scrollingDeltaX;  // AppKit: x > 0 is left
  _pointsY += e.scrollingDeltaY;
  ev.delta_x = static_cast<int32_t>(std::trunc(_pointsX));
  ev.delta_y = static_cast<int32_t>(std::trunc(_pointsY));
  ev.code = RDA_SCROLL_CODE(fingers, momentum);
  ev.modifiers = Modifiers(e.modifierFlags);
  // (The momentum may follow the end of the fingers' part: only its own end ends it all.)
  _scrolling = (fingers || momentum) && fingers != RDA_GESTURE_CANCELLED && momentum != RDA_GESTURE_ENDED;
  if (ev.delta_x == 0 && ev.delta_y == 0 && (changed || (!fingers && !momentum))) return YES;
  if (![self.owner sendGesture:ev]) {
    _lines = YES;
    _scrolling = NO;
    return NO;
  }
  _pointsX -= ev.delta_x;
  _pointsY -= ev.delta_y;
  return YES;
}

// A wheel, and any scrolling to an older server: whole lines (wheel
// notches), y > 0 up. A trackpad gives points; about 10 points make a line.
// Fractions are carried over.
- (void)scrollWheel:(NSEvent*)e {
  if (e.hasPreciseScrollingDeltas && [self preciseScroll:e]) return;
  rda_input_event ev = Event(RDA_INPUT_SCROLL);
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:NO]) return;
  const double per_line = e.hasPreciseScrollingDeltas ? 10.0 : 1.0;
  _scrollX += -e.scrollingDeltaX / per_line;  // AppKit: x > 0 is left
  _scrollY += e.scrollingDeltaY / per_line;
  ev.delta_x = static_cast<int32_t>(std::trunc(_scrollX));
  ev.delta_y = static_cast<int32_t>(std::trunc(_scrollY));
  _scrollX -= ev.delta_x;
  _scrollY -= ev.delta_y;
  if (e.phase == NSEventPhaseEnded || e.momentumPhase == NSEventPhaseEnded) _scrollX = _scrollY = 0;
  if (ev.delta_x == 0 && ev.delta_y == 0) return;
  ev.modifiers = Modifiers(e.modifierFlags);
  [self.owner send:ev];
}

// A pinch or a turn goes over as the trackpad gives it: how much changes with
// each event (what rounding leaves is carried over), and where in the gesture
// it is. One that began in the picture goes on to its end.
- (void)gesture:(NSEvent*)e kind:(rda_input_kind)kind amount:(double)amount {
  rda_input_event ev = Event(kind);
  ev.code = GesturePhase(e.phase);
  if (ev.code == 0 || ev.code == RDA_GESTURE_MAY_BEGIN) return;
  const BOOL begins = ev.code == RDA_GESTURE_BEGAN;
  if (!begins && !_gesturing) return;
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:!begins]) return;
  if (begins) _gestured = 0;
  _gesturing = begins || ev.code == RDA_GESTURE_CHANGED;
  _gestured += amount;
  ev.delta_y = static_cast<int32_t>(std::trunc(_gestured));
  _gestured -= ev.delta_y;
  if (ev.code == RDA_GESTURE_CHANGED && ev.delta_y == 0) return;
  ev.modifiers = Modifiers(e.modifierFlags);
  [self.owner send:ev];
}

- (void)magnifyWithEvent:(NSEvent*)e {
  [self gesture:e kind:RDA_INPUT_MAGNIFY amount:e.magnification * RDA_MAGNIFY_ONE];
}

- (void)rotateWithEvent:(NSEvent*)e {
  [self gesture:e kind:RDA_INPUT_ROTATE amount:static_cast<double>(e.rotation) * RDA_ROTATE_ONE];
}

// A double tap with two fingers: zoom to what is under the pointer.
- (void)smartMagnifyWithEvent:(NSEvent*)e {
  rda_input_event ev = Event(RDA_INPUT_SMART_MAGNIFY);
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:NO]) return;
  ev.modifiers = Modifiers(e.modifierFlags);
  [self.owner send:ev];
}

// A tap with three fingers, or a firm press: look up what is under the
// pointer. Over there it is macOS's shortcut for the same, ⌃⌘D.
- (void)quickLookWithEvent:(NSEvent*)e {
  rda_input_event ev = Event(RDA_INPUT_MOUSE_MOVE);
  const NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
  if (![self.owner streamPoint:p x:&ev.x y:&ev.y clamp:NO]) return;
  [self.owner send:ev];  // where the pointer is
  for (rda_input_kind kind : {RDA_INPUT_KEY_DOWN, RDA_INPUT_KEY_UP}) {
    rda_input_event key = Event(kind);
    key.code = rda_keycode_from_mac(kVK_ANSI_D);
    key.modifiers = RDA_MOD_CTRL | RDA_MOD_META;
    [self.owner send:key];
  }
}

// ---- NSTextInputClient: this Mac's input method (docs/ime.md) ----
// Only the composition is kept here; the text itself is the remote app's.

static NSString* PlainString(id s) { return [s isKindOfClass:NSAttributedString.class] ? [s string] : (NSString*)s; }

- (void)insertText:(id)string replacementRange:(NSRange)range {
  [self.owner imeInsert:PlainString(string) ?: @""];
}
- (void)setMarkedText:(id)string selectedRange:(NSRange)sel replacementRange:(NSRange)range {
  [self.owner imeMark:PlainString(string) ?: @"" selected:sel];
}
- (void)unmarkText {
  [self.owner imeUnmark];
}
- (void)doCommandBySelector:(SEL)selector {
  [self.owner imeCommand];
}
- (BOOL)hasMarkedText {
  return [self.owner imeHasMarked];
}
- (NSRange)markedRange {
  return [self.owner imeMarkedRange];
}
- (NSRange)selectedRange {
  const NSRange m = [self.owner imeMarkedRange];
  return m.location == NSNotFound ? NSMakeRange(0, 0) : NSMakeRange(NSMaxRange(m), 0);
}
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText {
  return @[];
}
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actual {
  return nil;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point {
  return NSNotFound;
}
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actual {
  if (actual) *actual = range;
  return [self.owner imeCaretRect];
}

@end

@implementation RemoteWindowController {
  RemoteView* _view;
  CALayer* _layer;
  CALayer* _cursorLayer;
  CGImageRef _cursorImage;  // owned, main thread
  NSCursor* _nsCursor;
  int32_t _cursorX, _cursorY, _cursorVisible;
  // The pointer's picture, in the stream's pixels. On a 1x desktop its image
  // is twice as fine (rda_viewer_config.sharp_cursor), so halves occur.
  double _cursorW, _cursorH, _hotX, _hotY;
  int32_t _streamW, _streamH;  // main thread
  id _keyMonitor;
  std::string _sentInputSource;  // id last sent to the server; main thread
  // The server built a desktop for this window (docs/protocol.md, "请求桌面"):
  // the picture is the window's own pixels, and when the window changes the
  // server is asked for a desktop of the new size. Main thread.
  BOOL _desktopBuilt;
  pid_t _secureInputHolder;  // who blocks input methods (0 = nobody), as last seen
  std::optional<rdm::DesktopSpec> _desktopWanted;  // last asked for
  CALayer* _statsLayer;          // the statistics overlay's background; main thread
  CATextLayer* _statsText;       // its text
  std::optional<rdm::SessionStatsReport> _stats;
  std::chrono::steady_clock::time_point _connectedAt;
  // Input to screen: from a key, click or scroll sent on a still screen to
  // the next picture (what a user feels; rdaccel's remote_mac measures it so).
  std::atomic<uint64_t> _lastFrameUs;  // decode thread writes
  uint64_t _inputPendingUs;            // 0 = none waiting; main thread
  double _responseMs;                  // last measurement; < 0 = none yet; main thread
  // What the server's log hears of this session (report_book.h). The extra
  // displays' pictures count with the main window's. Main thread, but for _came.
  ReportBook _book;
  // The voice sent up to the overlay's last line, when that was, and how much
  // went out until then.
  uint64_t _voiceBytes;
  int64_t _voiceAt;
  double _voiceKbps;
  std::shared_ptr<std::atomic<uint64_t>> _came;  // pictures from the network; decode threads count
  uint64_t _cameBefore;                          // ... in this window's earlier sessions
  uint64_t _shownCame;                           // when the one on screen came
  std::string _lostWhy;                          // this window's last session was lost; empty: it was not
  uint64_t _lostAtUs;

  std::unique_ptr<rdm::RemoteSession> _session;  // main thread
  rda_viewer* _viewer;                           // _session's, while attached
  std::set<uint32_t> _heldButtons;               // main thread
  BOOL _releasing;       // releaseHeld is sending: goes out even in observe mode
  uint64_t _trafficBase;  // received by this window's earlier sessions (it reconnects in place)
  int32_t _lastX, _lastY;

  PicturePresenter* _picture;  // from the decode thread to _layer
  // View > 1 倍画面放大 (docs/upscaler.md): a 1x picture shown at exactly 2x
  // is enlarged on the GPU, with this Upscaler; -1: shown as it came.
  int _upscaleWanted;
  NSView* _statusDim;               // darkens the frozen picture behind the card
  NSVisualEffectView* _statusView;  // the card
  NSImageView* _statusIcon;
  NSTextField* _statusTitle;
  NSTextField* _statusDetail;
  NSTextField* _statusCountdown;
  NSProgressIndicator* _statusSpinner;
  NSButton* _statusRetry;
  NSDate* _statusDeadline;
  NSTimer* _statusTimer;
  BOOL _enteringFullScreen;
  // Extended desktop. In the main window: the extra displays' windows and
  // their connections under way. In an extra display's window: which one it
  // is (-1 in the main window), whose session it uses, and whether its
  // picture is connected.
  NSMutableArray<RemoteWindowController*>* _extras;
  dispatch_group_t _extraConnects;
  NSInteger _extraIndex;
  __weak RemoteWindowController* _parent;
  BOOL _extraLive;
  BOOL _picturePaused;  // the server was told that this window cannot be seen
  BOOL _screensOff;     // this Mac's screens sleep (the occlusion state does not always say so)
  // The client's input method (docs/ime.md): its state and every decision are
  // ImeTypist's, the main window's for all of the session's windows. Main
  // thread.
  std::unique_ptr<ImeOutlets> _imeOutlets;
  std::unique_ptr<ImeTypist> _ime;
}

- (instancetype)initWithTitle:(NSString*)title {
  if (!(self = [super init])) return nil;
  _imeOutlets = std::make_unique<ImeOutlets>(self);
  _ime = std::make_unique<ImeTypist>(*_imeOutlets, *_imeOutlets,
                                     [] { return static_cast<int64_t>(rda_now_us() / 1000); });
  _upscaleWanted = -1;
  _came = std::make_shared<std::atomic<uint64_t>>(0);
  __weak RemoteWindowController* weakSelf = self;
  _picture = [[PicturePresenter alloc] initWithShow:^(IOSurfaceRef picture, uint64_t came) {
    [weakSelf show:picture came:came];
  }];
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(updatePictureFilter)
                                             name:kUpscalerChanged
                                           object:nil];
  NSNotificationCenter* workspace = NSWorkspace.sharedWorkspace.notificationCenter;
  [workspace addObserver:self selector:@selector(screensWentOff:) name:NSWorkspaceScreensDidSleepNotification object:nil];
  [workspace addObserver:self selector:@selector(screensCameOn:) name:NSWorkspaceScreensDidWakeNotification object:nil];
  _extraIndex = -1;
  _extras = [NSMutableArray array];
  _extraConnects = dispatch_group_create();
  _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 1280, 800)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                  NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
  _window.title = title;
  _window.releasedWhenClosed = NO;
  _window.animationBehavior = NSWindowAnimationBehaviorNone;  // as the connect window
  _window.delegate = self;
  _window.acceptsMouseMovedEvents = YES;
  _view = [[RemoteView alloc] initWithFrame:_window.contentView.bounds];
  _view.owner = self;
  _view.wantsLayer = YES;
  _window.contentView = _view;
  _layer = _view.layer;
  _layer.backgroundColor = NSColor.blackColor.CGColor;
  _layer.contentsGravity = kCAGravityResizeAspect;
  // A layer, not a window or view: it takes no mouse events, so clicks reach
  // the remote screen under it.
  _lastFrameUs = 0;
  _inputPendingUs = 0;
  _responseMs = -1;
  _statsLayer = [CALayer layer];
  _statsLayer.hidden = YES;
  _statsLayer.zPosition = 20;
  _statsLayer.cornerRadius = 6;
  _statsText = [CATextLayer layer];
  _statsText.wrapped = NO;
  [_statsLayer addSublayer:_statsText];
  _cursorLayer = [CALayer layer];
  _cursorLayer.anchorPoint = CGPointZero;
  _cursorLayer.hidden = YES;
  [_layer addSublayer:_cursorLayer];
  [_layer addSublayer:_statsLayer];
  return self;
}

- (instancetype)initExtraFor:(RemoteWindowController*)parent index:(NSUInteger)index screen:(NSScreen*)screen {
  if (!(self = [self initWithTitle:@""])) return nil;
  _extraIndex = static_cast<NSInteger>(index);
  _parent = parent;
  _came = parent->_came;
  // The whole screen, its menu bar included, above everything of this Mac;
  // out of the way while another application is in front.
  ExtraDisplayWindow* w = [[ExtraDisplayWindow alloc] initWithContentRect:screen.frame
                                                                styleMask:NSWindowStyleMaskBorderless
                                                                  backing:NSBackingStoreBuffered
                                                                    defer:NO];
  w.releasedWhenClosed = NO;
  w.animationBehavior = NSWindowAnimationBehaviorNone;
  w.level = NSMainMenuWindowLevel + 1;
  w.hidesOnDeactivate = YES;
  w.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorMoveToActiveSpace;
  w.backgroundColor = NSColor.blackColor;
  w.acceptsMouseMovedEvents = YES;
  w.delegate = self;
  [_window setDelegate:nil];
  _view.trackAlways = YES;
  _view.frame = NSMakeRect(0, 0, screen.frame.size.width, screen.frame.size.height);
  w.contentView = _view;
  [w setFrame:screen.frame display:NO];
  _window = w;
  // Keys typed while this window is the key one go to the server through it.
  __weak RemoteWindowController* weakSelf = self;
  _keyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskKeyUp |
                                                              NSEventMaskFlagsChanged
                                                      handler:^NSEvent*(NSEvent* e) {
                                                        RemoteWindowController* me = weakSelf;
                                                        if (!me || e.window != me.window) return e;
                                                        if ([me localShortcut:e]) return nil;
                                                        if (!gObserveOnly) {
                                                          [me key:e];
                                                          return nil;
                                                        }
                                                        // Observing: nothing goes to the server; ⌘ shortcuts
                                                        // work in this app's own menus instead.
                                                        return (e.modifierFlags & NSEventModifierFlagCommand) ? e : nil;
                                                      }];
  return self;
}

- (BOOL)wantsFullScreen {
  return (_window.styleMask & NSWindowStyleMaskFullScreen) != 0 || _enteringFullScreen;
}

- (NSScreen*)homeScreen {
  return _window.screen ?: NSScreen.mainScreen;
}

- (rda_status)sendExtra:(NSUInteger)index event:(const rda_input_event&)ev {
  return _session ? _session->SendExtraInput(index, ev) : RDA_ERR_CLOSED;
}

- (BOOL)takesSystemShortcuts {
  if (gObserveOnly) return NO;
  if (_extraIndex >= 0) return _extraLive;  // (its window is there in full screen only)
  return _session && (_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
}

- (void)extraConnected {
  _extraLive = YES;
  [self imeRoot]->_ime->SetLive([self number]);
  [self checkPictureSeen];
}

- (void)pauseExtra:(NSUInteger)index paused:(BOOL)paused {
  if (_session) _session->SetExtraPicturePaused(index, paused);
}

// The server sends no picture while nobody can see it: the window is
// minimized, on another desktop, wholly covered, or this Mac's screen is
// locked or off (docs/protocol.md, "看不见时不发画面"). Going away counts
// after a while only: a glance at something else (switching desktops back and
// forth, Mission Control) comes back to a live picture. Coming back counts
// at once.
static constexpr NSTimeInterval kHiddenFor = 2;

- (void)windowDidChangeOcclusionState:(NSNotification*)note {
  [self checkPictureSeen];
}

- (void)screensWentOff:(NSNotification*)note {
  _screensOff = YES;
  [self checkPictureSeen];
}

- (void)screensCameOn:(NSNotification*)note {
  _screensOff = NO;
  [self checkPictureSeen];
}

- (void)checkPictureSeen {
  [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(pausePicture) object:nil];
  if (!_screensOff && (_window.occlusionState & NSWindowOcclusionStateVisible)) {
    [self setPicturePaused:NO];
  } else {
    [self performSelector:@selector(pausePicture) withObject:nil afterDelay:kHiddenFor];
  }
}

- (void)pausePicture {
  [self setPicturePaused:YES];
}

- (void)setPicturePaused:(BOOL)paused {
  if (paused == _picturePaused || (_extraIndex >= 0 ? !_extraLive : !_session)) return;
  _picturePaused = paused;
  if (_extraIndex >= 0) {
    [_parent pauseExtra:static_cast<NSUInteger>(_extraIndex) paused:paused];
  } else {
    _session->SetPicturePaused(paused);
  }
}

- (void)toggleFullScreenFromExtra {
  [self releaseHeld];
  [_window toggleFullScreen:nil];
}

// Main window: a window for each extra display the server built, on the
// screen it stands for, and its picture connection (in the background).
- (void)startExtras {
  if (_extraIndex >= 0 || !_session) return;
  const rdm::SessionReady ready = _session->session();
  NSScreen* home = [self homeScreen];
  rdm::RemoteSession* session = _session.get();  // outlives the connects: endSession waits for them
  for (size_t i = 0; i < ready.extra_displays.size(); ++i) {
    const rdm::ExtraDisplay& x = ready.extra_displays[i];
    NSScreen* screen = ScreenAt(home, x.x, x.y);
    if (!screen) {
      NSLog(@"extra display %zu: no screen here at %d,%d any more", i + 2, x.x, x.y);
      continue;
    }
    RemoteWindowController* w = [[RemoteWindowController alloc] initExtraFor:self index:i screen:screen];
    [w.window orderFront:nil];
    [_extras addObject:w];
    dispatch_group_async(_extraConnects, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      rda_viewer_config c;
      rda_viewer_config_default(&c);
      c.user = (__bridge void*)w;  // w is kept by this block and _extras until the viewer is gone
      c.on_stream_info = &OnStreamInfo;
      c.on_frame = &OnFrame;
      c.on_cursor = &OnCursor;
      c.sharp_cursor = 1;
      std::string error;
      const bool ok = session->ConnectExtra(i, c, &error);
      dispatch_async(dispatch_get_main_queue(), ^{
        if (ok) {
          [w extraConnected];
        } else {
          NSLog(@"extra display %zu: %s", i + 2, error.c_str());
        }
      });
    });
  }
  if (_extras.count > 0) _view.trackAlways = YES;
  [_view updateTrackingAreas];
}

// Main window: the extra displays' windows go (their pictures are closed
// already: by the session's Close or a move).
- (void)closeExtras {
  for (RemoteWindowController* w in _extras) {
    [w endSession];
    w.window.delegate = nil;
    [w.window orderOut:nil];
  }
  [_extras removeAllObjects];
  _view.trackAlways = NO;
  [_view updateTrackingAreas];
}

// Full screen entered or left, or the setting changed: connect again if the
// layout of displays should change.
- (void)checkDisplays {
  if (_extraIndex >= 0 || !_session) return;
  const BOOL wanted = UseAllDisplays() && [self wantsFullScreen] && NSScreen.screens.count > 1;
  if (wanted != self.extrasRequested && self.onDisplaysChanged) self.onDisplaysChanged();
}

// The window as it was left last time: the whole screen if it was full
// screen, else its last size (within the screen), else 85% of the screen.
// The window is then sized to the stream (streamSizeChanged).
- (rdm::DesktopSpec)initialDesktop {
  NSScreen* screen = _window.screen ?: NSScreen.mainScreen;
  const NSSize room = screen.visibleFrame.size;
  const double scale = DesktopScale(screen.backingScaleFactor);
  NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
  NSSize want = NSMakeSize(room.width * 0.85, room.height * 0.85);
  if ([defaults boolForKey:kRemoteFullScreenKey]) {
    want = screen.frame.size;  // full screen hides this Mac's menu bar and Dock
  } else if (NSString* saved = [defaults stringForKey:kRemoteSizeKey]) {
    const NSSize s = NSSizeFromString(saved);
    if (s.width >= rdm::kMinDesktopPoints && s.height >= rdm::kMinDesktopPoints) {
      want = NSMakeSize(std::min(s.width, room.width), std::min(s.height, room.height));
    }
  }
  rdm::DesktopSpec d;
  d.width = static_cast<int32_t>(std::floor(want.width) * scale);
  d.height = static_cast<int32_t>(std::floor(want.height) * scale);
  d.scale = scale;
  return d;
}

- (BOOL)isLive {
  return _session != nullptr;
}

- (NSString*)liveDetail {
  const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - _connectedAt).count();
  NSMutableArray* parts = [NSMutableArray arrayWithObject:[@"已连接 " stringByAppendingString:DurationText(secs)]];
  if (_stats) {
    if (_stats->rtt_ms > 0) [parts addObject:[NSString stringWithFormat:@"%.0f ms", _stats->rtt_ms]];
    if (_stats->width > 0 && _stats->height > 0) {
      [parts addObject:[NSString stringWithFormat:@"%d×%d", _stats->width, _stats->height]];
    }
  }
  return [parts componentsJoinedByString:@" · "];
}

// A card over the picture while it is not live: what happened, what it is
// doing about it (and until when), and the way out.
- (void)showStatus:(NSString*)title
            detail:(NSString*)detail
            symbol:(NSString*)symbol
             until:(NSDate*)deadline
          canRetry:(BOOL)canRetry {
  if (_closed) return;  // a late callback of a session that has ended
  if (!_statusView) {
    _statusDim = [[NSView alloc] initWithFrame:_view.bounds];
    _statusDim.wantsLayer = YES;
    _statusDim.layer.backgroundColor = [NSColor colorWithWhite:0 alpha:0.45].CGColor;
    _statusDim.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    _statusView = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 420, 148)];
    _statusView.material = NSVisualEffectMaterialHUDWindow;
    _statusView.blendingMode = NSVisualEffectBlendingModeWithinWindow;
    _statusView.state = NSVisualEffectStateActive;
    _statusView.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    _statusView.wantsLayer = YES;
    _statusView.layer.cornerRadius = 14;
    _statusView.layer.borderWidth = 0.5;
    _statusView.layer.borderColor = [NSColor colorWithWhite:1 alpha:0.12].CGColor;
    _statusView.autoresizingMask = NSViewMinXMargin | NSViewMaxXMargin | NSViewMinYMargin | NSViewMaxYMargin;

    _statusIcon = [[NSImageView alloc] initWithFrame:NSMakeRect(22, 86, 36, 36)];
    _statusIcon.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:26 weight:NSFontWeightMedium];
    _statusIcon.contentTintColor = NSColor.systemOrangeColor;
    [_statusView addSubview:_statusIcon];
    _statusTitle = [NSTextField labelWithString:@""];
    _statusTitle.font = [NSFont systemFontOfSize:15 weight:NSFontWeightSemibold];
    _statusTitle.textColor = NSColor.labelColor;
    _statusTitle.frame = NSMakeRect(72, 102, 330, 20);
    _statusTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [_statusView addSubview:_statusTitle];
    _statusDetail = [NSTextField wrappingLabelWithString:@""];
    _statusDetail.font = [NSFont systemFontOfSize:12];
    _statusDetail.textColor = NSColor.secondaryLabelColor;
    _statusDetail.frame = NSMakeRect(72, 64, 330, 34);
    [_statusView addSubview:_statusDetail];

    _statusSpinner = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(22, 20, 16, 16)];
    _statusSpinner.style = NSProgressIndicatorStyleSpinning;
    _statusSpinner.controlSize = NSControlSizeSmall;
    _statusSpinner.displayedWhenStopped = NO;
    [_statusView addSubview:_statusSpinner];
    _statusCountdown = [NSTextField labelWithString:@""];
    _statusCountdown.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular];
    _statusCountdown.textColor = NSColor.tertiaryLabelColor;
    _statusCountdown.frame = NSMakeRect(44, 20, 160, 16);
    [_statusView addSubview:_statusCountdown];

    NSButton* stop = [NSButton buttonWithTitle:@"断开" target:_window action:@selector(performClose:)];
    stop.frame = NSMakeRect(318, 12, 88, 30);
    [_statusView addSubview:stop];
    _statusRetry = [NSButton buttonWithTitle:@"立即重试" target:self action:@selector(retryNow:)];
    _statusRetry.frame = NSMakeRect(222, 12, 92, 30);
    [_statusView addSubview:_statusRetry];
  }
  _statusIcon.image = [NSImage imageWithSystemSymbolName:symbol ?: @"wifi.exclamationmark" accessibilityDescription:nil];
  _statusTitle.stringValue = title ?: @"";
  _statusDetail.stringValue = detail ?: @"";
  _statusDeadline = deadline;
  _statusRetry.hidden = !canRetry;
  [_statusSpinner startAnimation:nil];
  [self updateStatusCountdown];
  [_statusTimer invalidate];
  // Weak: a repeating timer with a target keeps the target, and with it the
  // window and its last picture, alive for as long as it runs.
  __weak RemoteWindowController* weakSelf = self;
  _statusTimer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer* t) {
    RemoteWindowController* me = weakSelf;
    if (me) [me updateStatusCountdown];
    else [t invalidate];
  }];
  const NSSize b = _view.bounds.size;
  _statusDim.frame = _view.bounds;
  [_statusView setFrameOrigin:NSMakePoint(std::round((b.width - 420) / 2), std::round((b.height - 148) / 2))];
  if (!_statusDim.superview) [_view addSubview:_statusDim];
  if (!_statusView.superview) [_view addSubview:_statusView];
}

- (void)updateStatusCountdown {
  if (!_statusDeadline) {
    _statusCountdown.stringValue = @"等待中…";
    return;
  }
  const long left = std::lround(std::max(0.0, _statusDeadline.timeIntervalSinceNow));
  _statusCountdown.stringValue = left > 0 ? [NSString stringWithFormat:@"最多再等 %ld 秒", left] : @"马上放弃…";
}

- (void)retryNow:(id)sender {
  if (self.onRetry) self.onRetry();
}

- (void)hideStatus {
  [_statusTimer invalidate];
  _statusTimer = nil;
  [_statusSpinner stopAnimation:nil];
  [_statusView removeFromSuperview];
  [_statusDim removeFromSuperview];
}

- (void)saveWindowMode {
  NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
  const BOOL full = (_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
  [defaults setBool:full forKey:kRemoteFullScreenKey];
  if (!full) [defaults setObject:NSStringFromSize(_view.bounds.size) forKey:kRemoteSizeKey];
}

// The picture area in pixels, as a desktop request.
- (rdm::DesktopSpec)viewDesktop {
  const double scale = DesktopScale(_window.backingScaleFactor);
  const NSSize b = _view.bounds.size;
  rdm::DesktopSpec d;
  d.width = static_cast<int32_t>(std::lround(b.width * scale));
  d.height = static_cast<int32_t>(std::lround(b.height * scale));
  d.scale = scale;
  return d;
}

// Main thread. The window's size or screen changed: once it has settled,
// ask the server for a desktop of the new size. Nothing is sent while the
// window is being dragged (every step would rebuild the server's display).
- (void)desktopNeedsUpdate {
  [self updatePictureFilter];
  if (!_desktopBuilt) return;
  [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(requestDesktop) object:nil];
  [self performSelector:@selector(requestDesktop) withObject:nil afterDelay:0.25];
}

// Main thread. A picture shown at a whole multiple of its size (a 1x
// desktop on a Retina screen: text mode) gets every pixel repeated, which
// keeps the text's edges as the server drew them; smoothing a 2x
// enlargement blurs every glyph. Any other ratio is smoothed as before.
// At exactly 2x the GPU enlarges it instead, as View > 1 倍画面放大 says
// (docs/upscaler.md), unless that says pixels repeated.
- (void)updatePictureFilter {
  const double backing = _window.backingScaleFactor > 0 ? _window.backingScaleFactor : 1;
  const double ratio = _streamW > 0 ? _view.bounds.size.width * backing / _streamW : 1;
  const bool whole = ratio > 1.5 && std::abs(ratio - std::round(ratio)) < 0.01;
  CALayerContentsFilter filter = whole ? kCAFilterNearest : kCAFilterLinear;
  if (![_layer.magnificationFilter isEqualToString:filter]) {
    _layer.magnificationFilter = filter;
    NSLog(@"picture %dx%d in a view of %.0fx%.0f points at %.0fx: %@", _streamW, _streamH, _view.bounds.size.width,
          _view.bounds.size.height, backing, whole ? @"pixels repeated" : @"smoothed");
  }
  const Upscaler how = CurrentUpscaler();
  const int wanted = std::abs(ratio - 2) < 0.01 && how != Upscaler::kPixels ? static_cast<int>(how) : -1;
  if (wanted != _upscaleWanted) {
    _upscaleWanted = wanted;
    NSLog(@"picture at 2x enlarged with: %@", wanted < 0 ? @"nothing (as it came)" : UpscalerName(wanted));
    [_picture enlargeWith:wanted];  // the one on screen too, without waiting for the next
  }
}

- (void)requestDesktop {
  if (!_desktopBuilt || !_viewer || _window.inLiveResize) return;
  const std::optional<rdm::DesktopSpec> wanted = rdm::PlanDesktop([self viewDesktop]);
  if (!wanted || wanted == _desktopWanted) return;
  const std::string payload = rdm::EncodeDesktopSpec(*wanted);
  if (_session->SendMessage(rdm::kDesktopRequestMessageType,
                              reinterpret_cast<const uint8_t*>(payload.data()), payload.size()) == RDA_OK) {
    _desktopWanted = wanted;
  }
}

- (void)attachSession:(std::unique_ptr<rdm::RemoteSession>)session activate:(BOOL)activate {
  if (_session) [self endSession];  // never two at once: monitors and observers are per session
  [self hideStatus];
  _session = std::move(session);
  [_view newSession];
  _viewer = _session->viewer();
  _desktopWanted = _session->session().desktop;
  _desktopBuilt = _desktopWanted.has_value();
  if (_desktopBuilt) {
    // Any shape goes: the desktop follows the window. (Without a desktop the
    // window keeps the server display's proportions, see streamSizeChanged.)
    _window.contentResizeIncrements = NSMakeSize(1, 1);
    _window.contentMinSize = NSMakeSize(rdm::kMinDesktopPoints, rdm::kMinDesktopPoints);
    [self desktopNeedsUpdate];  // the window may not be the size that was asked for
  }
  if (activate) [_window makeKeyAndOrderFront:nil];
  [_window makeFirstResponder:_view];
  // Input source sync: whatever switches it here (Caps Lock, ⌃Space, the
  // menu) posts this distributed notification.
  [NSDistributedNotificationCenter.defaultCenter addObserver:self
                                                    selector:@selector(inputSourceChanged:)
                                                        name:(__bridge NSString*)kTISNotifySelectedKeyboardInputSourceChanged
                                                      object:nil
                                          suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(syncSettingChanged:)
                                             name:kSyncKeyboardLanguageChanged
                                           object:nil];
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(imeUpdateMode)
                                             name:kUseLocalInputMethodChanged
                                           object:nil];
  _ime->Attach([self imeFacts]);
  _ime->Reset();  // a new session: the server says again whether it offers it
  _session->DeliverMessages();  // (as it may have done by now: those waited)
  ReportBook::Counts from = [self counts];
  from.came = _cameBefore;  // the first pictures came while it was connecting
  _book.Start(NowMs(), from);
  [self reportWho];
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(sendPictureMode)
                                             name:kTextModeChanged
                                           object:nil];
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(playSoundChanged)
                                             name:kPlaySoundChanged
                                           object:nil];
  if (!PlaySound()) _session->SetAudioPaused(true);  // turned off while connecting
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(microphoneChanged)
                                             name:kMicrophoneChanged
                                           object:nil];
  _voiceBytes = 0;
  _voiceKbps = 0;
  [self microphoneChanged];
  [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(observeChanged) name:kObserveChanged object:nil];
  [self sendInputSource:YES];
  // A server older than 6.2.0 never says whether it takes this Mac's input
  // method: typing with it then follows the keyboard language, as before.
  {
    __weak RemoteWindowController* weakSelf = self;
    const uint64_t gen = _ime->session();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
      RemoteWindowController* me = weakSelf;
      if (!me || me->_ime->session() != gen || !me->_session || me->_ime->heard()) return;
      me->_ime->OnSilence();
      [me sendInputSource:YES];
    });
  }
  [NSNotificationCenter.defaultCenter addObserver:self
                                         selector:@selector(checkDisplays)
                                             name:kUseAllDisplaysChanged
                                           object:nil];
  [self startExtras];
  [self checkPictureSeen];  // it may have connected again behind other windows
  _connectedAt = std::chrono::steady_clock::now();
  [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(renderStats) name:kStatsChanged object:nil];
  // Keys go through a local monitor rather than keyDown: it also sees
  // Command shortcuts (and their key-up, which AppKit otherwise swallows).
  __weak RemoteWindowController* weakSelf = self;
  _keyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskKeyUp |
                                                              NSEventMaskFlagsChanged
                                                      handler:^NSEvent*(NSEvent* e) {
                                                        RemoteWindowController* me = weakSelf;
                                                        if (!me || e.window != me.window) return e;
                                                        if ([me localShortcut:e]) return nil;
                                                        if (!gObserveOnly) {
                                                          [me key:e];
                                                          return nil;
                                                        }
                                                        // Observing: nothing goes to the server; ⌘ shortcuts
                                                        // work in this app's own menus instead.
                                                        return (e.modifierFlags & NSEventModifierFlagCommand) ? e : nil;
                                                      }];
}

// Main thread. The server moved the session to another graphical session of
// that Mac (someone logged in at its login window, say): a new picture
// connection, which has to hear again what this window wants.
- (void)sessionMoved:(const rdm::SessionReady&)ready {
  if (!_session) return;
  _viewer = _session->viewer();  // (none if this window got the session while it moved)
  [self hideStatus];
  [self releaseHeld];  // the new session never saw those keys go down
  _ime->Reset();       // nor the composition; its server says again what it offers
  _desktopWanted = ready.desktop;
  _desktopBuilt = ready.desktop.has_value();
  if (_desktopBuilt) {
    _window.contentResizeIncrements = NSMakeSize(1, 1);
    _window.contentMinSize = NSMakeSize(rdm::kMinDesktopPoints, rdm::kMinDesktopPoints);
    [self desktopNeedsUpdate];
  }
  [self sendInputSource:YES];
  [self sendPictureMode];
  [self reportWho];    // that is another log now
  [self closeExtras];  // the old desktop's displays are gone; the new one's:
  [self startExtras];
}

// Main thread. Lets go of held keys, says bye, frees everything. No viewer
// callback runs after it returns.
- (void)endSession {
  [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(requestDesktop) object:nil];
  [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(pausePicture) object:nil];
  _picturePaused = NO;  // (a new session starts unpaused)
  _desktopBuilt = NO;
  [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kSyncKeyboardLanguageChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kTextModeChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kPlaySoundChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kMicrophoneChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kObserveChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kUseLocalInputMethodChanged object:nil];
  if (_extraIndex < 0) _ime->Reset();
  [NSNotificationCenter.defaultCenter removeObserver:self name:kStatsChanged object:nil];
  [NSNotificationCenter.defaultCenter removeObserver:self name:kUseAllDisplaysChanged object:nil];
  if (_keyMonitor) {
    [NSEvent removeMonitor:_keyMonitor];
    _keyMonitor = nil;
  }
  [self releaseHeld];
  _viewer = nullptr;
  _extraLive = NO;
  _extraIndex < 0 ? _ime->Detach() : [self imeRoot]->_ime->Close([self number]);
  if (_session) {
    [self reportSeen:YES];
    _session->Close(self.comingBack);  // closes the extra displays' pictures too
    _trafficBase += _session->BytesReceived();
    // Connects of extra displays still under way end at once (Close stops
    // them); wait for them before the session goes.
    dispatch_group_wait(_extraConnects, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    _session.reset();
    _cameBefore = *_came;
  }
  if (_extraIndex < 0) [self closeExtras];
  if (_cursorImage) CGImageRelease(_cursorImage);
  _cursorImage = nullptr;
  [_picture clear];
}

- (void)dealloc {
  [_statusTimer invalidate];
  [self endSession];
}

- (void)windowWillClose:(NSNotification*)note {
  _closed = YES;
  [self saveWindowMode];
  [self hideStatus];  // and its timer
  [self endSession];
  if (self.onClose) self.onClose();
}

// ⌃⌥⌘F stays on this Mac and toggles full screen, ⌃⌥⌘O switches between
// observing and controlling; every other key goes to the server. Full screen hides this Mac's menu bar and Dock completely, so
// this is the way out.
- (BOOL)localShortcut:(NSEvent*)e {
  if (e.type != NSEventTypeKeyDown && e.type != NSEventTypeKeyUp) return NO;
  const NSEventModifierFlags want = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagCommand;
  const NSEventModifierFlags mods =
      e.modifierFlags & (want | NSEventModifierFlagShift);
  if (mods != want || (e.keyCode != 3 /* kVK_ANSI_F */ && e.keyCode != 31 /* kVK_ANSI_O */)) return NO;
  if (e.keyCode == 31) {
    // ⌃⌥⌘O: observe only, or control again (the app delegate's menu item).
    if (e.type == NSEventTypeKeyDown && !e.isARepeat) [NSApp sendAction:@selector(toggleObserveOnly:) to:nil from:nil];
    return YES;
  }
  if (e.type == NSEventTypeKeyDown && !e.isARepeat) {
    [self releaseHeld];  // the server saw ⌃⌥⌘ go down; let them go there
    if (_extraIndex >= 0) {
      [_parent toggleFullScreenFromExtra];
    } else {
      [_window toggleFullScreen:nil];
    }
  }
  return YES;
}

// Full screen: hide this Mac's menu bar and Dock outright instead of letting
// them slide in at the screen's edges, where they would cover the server's
// menu bar and Dock and take the clicks meant for them.
- (NSApplicationPresentationOptions)window:(NSWindow*)window
      willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)proposed {
  proposed &= ~(NSApplicationPresentationAutoHideMenuBar | NSApplicationPresentationAutoHideDock);
  return proposed | NSApplicationPresentationFullScreen | NSApplicationPresentationHideDock |
         NSApplicationPresentationHideMenuBar;
}

- (void)enterFullScreen {
  if (_window.styleMask & NSWindowStyleMaskFullScreen) return;
  _enteringFullScreen = YES;  // from now: the first picture must not size the window
  [_window toggleFullScreen:nil];
}

- (void)windowWillEnterFullScreen:(NSNotification*)note {
  _enteringFullScreen = YES;
}

- (void)windowDidFailToEnterFullScreen:(NSWindow*)window {
  _enteringFullScreen = NO;
}

- (void)windowDidEnterFullScreen:(NSNotification*)note {
  _enteringFullScreen = NO;
  [self releaseHeld];
  [self desktopNeedsUpdate];
  [self checkDisplays];
  CATextLayer* hint = [CATextLayer layer];
  const bool grab = GrabShortcutsWorks() && !gObserveOnly;
  hint.string = grab                ? @"⌘Tab、⌘空格等也发给对方 · 按 ⌃⌥⌘F 退出全屏"
                : GrabShortcuts() ? @"按 ⌃⌥⌘F 退出全屏 · 系统快捷键还没有辅助功能权限"
                                  : @"按 ⌃⌥⌘F 退出全屏";
  hint.font = (__bridge CFTypeRef)[NSFont systemFontOfSize:15 weight:NSFontWeightMedium];
  hint.fontSize = 15;
  hint.alignmentMode = kCAAlignmentCenter;
  hint.foregroundColor = NSColor.whiteColor.CGColor;
  hint.backgroundColor = [NSColor colorWithWhite:0 alpha:0.7].CGColor;
  hint.cornerRadius = 8;
  hint.contentsScale = _window.backingScaleFactor;
  const CGSize size = CGSizeMake(GrabShortcuts() ? 460 : 300, 34);
  const CGRect b = _layer.bounds;
  hint.frame = CGRectMake((b.size.width - size.width) / 2, b.size.height - size.height - 40, size.width, size.height);
  hint.zPosition = 10;
  [_layer addSublayer:hint];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
    [CATransaction begin];
    [CATransaction setCompletionBlock:^{
      [hint removeFromSuperlayer];
    }];
    hint.opacity = 0;
    [CATransaction commit];
  });
}

- (void)windowDidExitFullScreen:(NSNotification*)note {
  [self releaseHeld];
  [self desktopNeedsUpdate];
  [self checkDisplays];
}

- (void)windowDidEndLiveResize:(NSNotification*)note {
  [self desktopNeedsUpdate];
}

// Moved to a screen of another scale (Retina to an external 1x display):
// the same window is now another number of pixels.
- (void)windowDidChangeBackingProperties:(NSNotification*)note {
  [self desktopNeedsUpdate];
}

// ---- the client's input method (docs/ime.md) ------------------------------
// What happens goes to the main window's ImeTypist; what it says is done here.

- (RemoteWindowController*)imeRoot {
  return _extraIndex >= 0 && _parent ? _parent : self;
}

// This window for ImeTypist: 0 the main one, 1 and up the extra displays.
- (int)number {
  return static_cast<int>(_extraIndex) + 1;
}

- (RemoteWindowController*)windowNumbered:(int)n {
  if (n == 0) return self;
  return n > 0 && static_cast<NSUInteger>(n) <= _extras.count ? _extras[static_cast<NSUInteger>(n) - 1] : nil;
}

- (NSTextInputContext*)imeContextOf:(int)window {
  RemoteWindowController* w = [self windowNumbered:window];
  return w ? [w->_view imeContext] : nil;
}

- (ImeTypist::Facts)imeFacts {
  rda_input_source_info cur{};
  cur.struct_size = sizeof(cur);
  return {.local = UseLocalInputMethod(),
          .composes = rda_current_input_source(&cur) == RDA_OK && cur.input_method != 0,
          .observing = gObserveOnly};
}

- (void)imeUpdateMode {
  if (_extraIndex < 0) _ime->Update([self imeFacts]);
}

- (void)imeSend:(const rdm::ImeInput&)m {
  const std::string p = rdm::EncodeImeInput(m);
  _session->SendInputMessage(rdm::kImeMessageType, reinterpret_cast<const uint8_t*>(p.data()), p.size());
}

- (void)imeSendKey:(const rdm::ImeKeyEvent&)e {
  rda_input_event ev = Event(static_cast<rda_input_kind>(e.kind));
  ev.code = e.code;
  ev.modifiers = e.modifiers;
  _session->SendInput(ev);
}

- (void)imeModeChanged:(BOOL)on {
  NSLog(@"this Mac's input method: %@", on ? @"on (the server is on RDMachine Input)" : @"off");
  [self renderStats];
  if (!on) {
    _sentInputSource.clear();
    [self sendInputSource:YES];  // the server follows this Mac's input source again
  }
}

// Someone types here: whatever macOS says of the window, it is seen; and what
// the key does is waited for (操作到画面).
- (void)keyGoes:(const rdm::ImeKeyEvent&)e from:(int)window {
  RemoteWindowController* w = [self windowNumbered:window];
  if (!w) return;
  if (w->_picturePaused) {
    w->_screensOff = NO;
    [w setPicturePaused:NO];
  }
  if (e.kind != RDA_INPUT_KEY_DOWN) return;
  const uint64_t now = rda_now_us();
  if (w->_inputPendingUs == 0 && now - w->_lastFrameUs.load() > 150'000) w->_inputPendingUs = now;
}

- (void)imeMark:(NSString*)text selected:(NSRange)sel {
  std::optional<rdm::ImeRange> s;
  if (sel.location != NSNotFound) s = rdm::ImeRange{static_cast<uint32_t>(sel.location), static_cast<uint32_t>(sel.length)};
  [self imeRoot]->_ime->OnMark(text.UTF8String ?: "", static_cast<uint32_t>(text.length), s);
}

- (void)imeInsert:(NSString*)text {
  [self imeRoot]->_ime->OnInsert(text.UTF8String ?: "");
}

- (void)imeCommand {
  [self imeRoot]->_ime->OnCommand();
}

- (void)imeUnmark {
  [self imeRoot]->_ime->OnUnmark();
}

- (void)imeMouseDown {
  const NSPoint p = NSEvent.mouseLocation;
  [self imeRoot]->_ime->OnClick({p.x, p.y});
}

- (BOOL)imeOffersText {
  return [self imeRoot]->_ime->OffersText();
}

- (BOOL)imeHasMarked {
  return [self imeRoot]->_ime->composing();
}

- (NSRange)imeMarkedRange {
  const ImeTypist& ime = *[self imeRoot]->_ime;
  return ime.composing() ? NSMakeRange(0, ime.length()) : NSMakeRange(NSNotFound, 0);
}

// A rectangle in the pixels of this window's picture, in screen points.
- (BOOL)screenRectOfStream:(const rdm::ImeRect&)r out:(NSRect*)out {
  double s, ox, oy;
  if (![self fitScale:&s ox:&ox oy:&oy] || !_window.isVisible) return NO;
  const NSRect inView = NSMakeRect(ox + r.x * s, oy + (_streamH - r.y - r.height) * s, std::max(1.0, r.width * s),
                                   std::max(1.0, r.height * s));
  *out = [_window convertRectToScreen:[_view convertRect:inView toView:nil]];
  return YES;
}

// Where this Mac's candidate window goes: under the remote composition (or
// caret); before the server has said, where it last was, or at the pointer.
- (NSRect)imeCaretRect {
  RemoteWindowController* root = [self imeRoot];
  if (root != self) return [root imeCaretRect];
  if (const rdm::ImeRect* c = _ime->Caret()) {
    NSRect r;
    if ([[self windowNumbered:c->display] screenRectOfStream:*c out:&r]) {
      _ime->Shown({r.origin.x, r.origin.y, r.size.width, r.size.height});
      return r;
    }
  }
  const NSPoint p = NSEvent.mouseLocation;
  const auto r = _ime->Fallback({p.x, p.y});
  return NSMakeRect(r.x, r.y, r.w, r.h);
}

// Transport thread -> main thread.
- (void)imeStateReport:(const rdm::ImeState&)s {
  __weak RemoteWindowController* weakSelf = self;
  const rdm::ImeState copy = s;
  dispatch_async(dispatch_get_main_queue(), ^{
    RemoteWindowController* me = weakSelf;
    if (me && me->_session) me->_ime->OnState(copy, [me imeFacts]);
  });
}

// Main thread. Tells the server which input source this Mac uses, unless it
// already knows (`force`: say it anyway, e.g. when the session starts).
- (void)sendInputSource:(BOOL)force {
  if (!_viewer || !SyncKeyboardLanguage() || gObserveOnly) return;
  // Typing with this Mac's input method: the server stays on RDMachine Input,
  // and its input source changes only when the mode does (6.5.0; switching it
  // at every connection is what lost the text field over there). Only a
  // server that cannot take this Mac's input method follows the keyboard
  // language instead, as does one that says nothing about it.
  if (!_ime->FollowsLanguage()) return;
  rda_input_source_info cur{};
  cur.struct_size = sizeof(cur);
  if (rda_current_input_source(&cur) != RDA_OK) return;
  if (!force && _sentInputSource == cur.id) return;
  const rdm::InputSourceState s{cur.id, cur.name, cur.language, cur.input_method != 0, cur.ascii_capable != 0};
  const std::string payload = rdm::EncodeInputSource(s);
  const auto* bytes = reinterpret_cast<const uint8_t*>(payload.data());
  // On the input channel where the server takes it (6.2 and later): in order
  // with the input method's mode messages, so a switch back to sync is never
  // overtaken by the sync itself (the server ignores sync while it is on
  // RDMachine Input). Older servers: the message channel, as before.
  rda_status st = _ime->heard() ? _session->SendInputMessage(rdm::kInputSourceMessageType, bytes, payload.size())
                            : RDA_ERR_UNSUPPORTED;
  if (st == RDA_ERR_UNSUPPORTED) st = _session->SendMessage(rdm::kInputSourceMessageType, bytes, payload.size());
  if (st == RDA_OK) _sentInputSource = cur.id;
}

- (void)inputSourceChanged:(NSNotification*)note {
  [self imeUpdateMode];
  [self sendInputSource:NO];
}

// Main thread. View > Text Mode changed: the running session follows. (A
// session that starts later asks for it in its session_request.)
- (void)sendPictureMode {
  if (!_viewer) return;
  const std::string payload = rdm::EncodePictureMode({TextMode()});
  _session->SendMessage(rdm::kPictureModeMessageType, reinterpret_cast<const uint8_t*>(payload.data()),
                          payload.size());
  // The desktop's resolution may follow the mode (TextModeStandardResolution).
  [self desktopNeedsUpdate];
}

// Main thread. View > Play Sound changed: the running session's sound is
// paused or resumed (a session that starts later asks for it or not).
- (void)playSoundChanged {
  if (_session) _session->SetAudioPaused(!PlaySound());
}

// Main thread. The microphone's setting or macOS's permission may have changed.
- (void)microphoneChanged {
  if (_session) _session->SetMicrophone(MicrophoneOfferNow());
}

// Main thread. View > Observe Only changed. Starting to observe: let go of
// what is held (the server would keep it down). Controlling again: the
// server hears this Mac's input source again.
- (void)observeChanged {
  [self imeUpdateMode];
  if (gObserveOnly) {
    [self releaseHeld];
  } else {
    [self sendInputSource:YES];
  }
  [self renderStats];
}

// The overlay's sound line (docs/audio.md, 10): the server's report, what
// session_ready said, and this side's buffer and losses.
- (NSString*)audioLine:(const rdm::SessionStatsReport&)r {
  if (!_session) return @"Audio: –";
  const rdm::SessionReady ready = _session->session();
  if (!ready.audio) {
    return NS(rdm::AudioOffLine(false, ready.audio_reason, _session->revision(), _session->audio_requested(),
                                PlaySound()));
  }
  if (r.audio == "paused" || !PlaySound()) return @"Audio: paused";
  if (r.audio == "silent") return @"Audio: silent";
  if (r.audio == "no_permission") return @"Audio: off (server needs the System Audio Recording permission)";
  if (r.audio == "failed") return @"Audio: off (server could not capture)";
  if (r.audio == "starting" || r.audio.empty()) return @"Audio: starting";
  rda_viewer_stats vs{};
  vs.struct_size = sizeof(vs);
  if (_session->ViewerStats(&vs) != RDA_OK) vs = rda_viewer_stats{};
  // Concealed frames against frames played (about one per packet).
  const double lost = vs.audio_packets ? 100.0 * static_cast<double>(vs.audio_lost) /
                                             static_cast<double>(vs.audio_packets + vs.audio_lost)
                                       : 0.0;
  return [NSString stringWithFormat:@"Audio: %@ · buffer %d ms · lost %.1f%%", StatsKbps(r.audio_kbps),
                                    vs.audio_buffer_ms, lost];
}

// The overlay's microphone line (docs/microphone.md, 2).
- (NSString*)microphoneLine {
  rda_viewer_stats vs{};
  vs.struct_size = sizeof(vs);
  if (_session->ViewerStats(&vs) != RDA_OK) vs = rda_viewer_stats{};
  const int64_t now = NowMs();
  if (now - _voiceAt >= 900) {  // about once a second, not with every resize
    const double s = static_cast<double>(now - _voiceAt) / 1000;
    // (a session that moved counts from 0 again)
    const uint64_t more = vs.voice_bytes >= _voiceBytes ? vs.voice_bytes - _voiceBytes : vs.voice_bytes;
    _voiceKbps = _voiceAt > 0 ? static_cast<double>(more) * 8 / 1000 / s : 0;
    _voiceBytes = vs.voice_bytes;
    _voiceAt = now;
  }
  return NS(rdm::MicrophoneLine(_session->microphone_state(), _session->microphone_problem(), _voiceKbps));
}

- (void)syncSettingChanged:(NSNotification*)note {
  _sentInputSource.clear();
  [self sendInputSource:YES];
}

- (void)windowDidBecomeKey:(NSNotification*)note {
  // Input methods must work here: nothing of ours may keep secure input on.
  const pid_t holder = ReleaseSecureInput();
  if (holder != _secureInputHolder) {
    _secureInputHolder = holder;
    if (holder != 0) {
      NSLog(@"secure input is on, held by %@: input methods are blocked, so Caps Lock and the input menu cannot "
            @"switch between Chinese and English until it lets go",
            DescribeProcess(holder));
    }
    [self renderStats];
  }
  // It may have been switched while another window was in front.
  [self sendInputSource:NO];
  [self microphoneChanged];  // the user may come from System Settings
}

- (void)windowDidResignKey:(NSNotification*)note {
  [self releaseHeld];
  [self imeRoot]->_ime->OnFocusLost();
}

// Transport thread -> main thread.
- (void)statsReport:(const rdm::SessionStatsReport&)r {
  __weak RemoteWindowController* weakSelf = self;
  const rdm::SessionStatsReport copy = r;
  dispatch_async(dispatch_get_main_queue(), ^{
    RemoteWindowController* me = weakSelf;
    if (!me) return;
    me->_stats = copy;
    [me renderStats];
    [me reportSeen:NO];
  });
}

// Main thread.
- (void)renderStats {
  if (!_viewer || (!gObserveOnly && (!StatsShown() || !_stats))) {
    _statsLayer.hidden = YES;
    return;
  }
  // Observing: its line shows even with the statistics off, or nothing
  // would say why the keyboard and mouse do nothing.
  const bool shown = StatsShown() && _stats;
  const rdm::SessionStatsReport r = _stats ? *_stats : rdm::SessionStatsReport{};
  NSSet<NSString*>* on = shown ? StatsFieldsOn() : [NSSet set];
  NSMutableArray<NSString*>* lines = [NSMutableArray array];
  if (gObserveOnly) [lines addObject:@"只观看（⌃⌥⌘O 恢复控制）"];
  auto add = [&](NSString* key, NSString* text) {
    if ([on containsObject:key]) [lines addObject:text];
  };
  const long long secs =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - _connectedAt).count();
  add(@"time", [NSString stringWithFormat:@"%02lld:%02lld:%02lld", secs / 3600, secs / 60 % 60, secs % 60]);
  add(@"fps", [NSString stringWithFormat:@"%.0f fps", r.encoded_fps]);
  add(@"latency", r.rtt_ms <= 0   ? @"RTT –"
                  : r.rtt_ms < 10 ? [NSString stringWithFormat:@"RTT %.1f ms", r.rtt_ms]
                                  : [NSString stringWithFormat:@"RTT %.0f ms", r.rtt_ms]);
  add(@"loss", r.recent_loss_pct >= 0 ? [NSString stringWithFormat:@"Loss %.1f%%", r.recent_loss_pct] : @"Loss –");
  add(@"bitrate", StatsKbps(r.bitrate_kbps));
  // Since this window opened, reconnections included; rdaccel's payload
  // (the picture and the sound), without packet headers and resends.
  add(@"traffic", [@"流量 " stringByAppendingString:NS(rdm::FormatTraffic(_trafficBase +
                                                                          (_session ? _session->BytesReceived() : 0)))]);
  add(@"bandwidth", r.bandwidth_kbps > 0 ? [@"BW " stringByAppendingString:StatsKbps(r.bandwidth_kbps)] : @"BW –");
  add(@"resolution", [NSString stringWithFormat:@"%d×%d", r.width, r.height]);
  add(@"encoder", r.encoder.empty() ? @"–" : NS(r.encoder));
  // Not a field to pick: whoever sees soft photos should see why.
  if (shown && r.text_mode) [lines addObject:@"省流量"];
  // How the 1x picture on this Retina screen is enlarged, and the GPU time
  // the last picture took: only while it is enlarged.
  if (_picture.enlargedWith >= 0) {
    add(@"upscale", [NSString stringWithFormat:@"放大 %@ %.1f ms", UpscalerName(_picture.enlargedWith), _picture.enlargeMs]);
  }
  // Not a field either: the input menu is greyed out and nothing here says why.
  _secureInputHolder = SecureInputHolder() == getpid() ? ReleaseSecureInput() : SecureInputHolder();
  if (shown && _secureInputHolder != 0) {
    [lines addObject:[NSString stringWithFormat:@"输入法被 %@ 拦住", DescribeProcess(_secureInputHolder)]];
  }
  add(@"input", r.input_source.empty() ? @"输入法 –" : NS(r.input_source));
  add(@"response", _responseMs < 0 ? @"操作到画面 –" : [NSString stringWithFormat:@"操作到画面 %.0f ms", _responseMs]);
  if ([on containsObject:@"audio"]) [lines addObject:[self audioLine:r]];
  if (_session && ShareMicrophone() && [on containsObject:@"microphone"]) [lines addObject:[self microphoneLine]];
  if (lines.count == 0) {
    _statsLayer.hidden = YES;
    return;
  }
  NSDictionary* attrs = @{
    NSFontAttributeName : [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightMedium],
    NSForegroundColorAttributeName : NSColor.whiteColor,
  };
  NSAttributedString* text = [[NSAttributedString alloc] initWithString:[lines componentsJoinedByString:@"\n"]
                                                             attributes:attrs];
  const NSSize size = [text boundingRectWithSize:NSMakeSize(400, 400) options:NSStringDrawingUsesLineFragmentOrigin].size;
  const CGFloat padX = 7, padY = 4, margin = 8;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  const CGRect b = _layer.bounds;
  const CGFloat tw = std::ceil(size.width), th = std::ceil(size.height);
  const CGFloat w = tw + 2 * padX, h = th + 2 * padY;
  _statsLayer.frame = CGRectMake(b.size.width - w - margin, b.size.height - h - margin, w, h);
  _statsLayer.backgroundColor = [NSColor colorWithWhite:0 alpha:StatsOpacity() / 100.0].CGColor;
  _statsText.frame = CGRectMake(padX, padY, tw, th);
  _statsText.contentsScale = _window.backingScaleFactor;
  _statsText.string = text;
  _statsLayer.hidden = NO;
  [CATransaction commit];
}

- (void)windowDidResize:(NSNotification*)note {
  [self desktopNeedsUpdate];  // zoom, tiling, a script: resizes without a drag
  [self renderStats];
  [self rebuildCursor];
  [self placeCursor];
}

// Library thread -> main thread. Sizes the window to the stream once, at
// most 85% of the screen.
- (void)streamInfo:(int32_t)w height:(int32_t)h {
  __weak RemoteWindowController* weakSelf = self;
  dispatch_async(dispatch_get_main_queue(), ^{
    [weakSelf streamSizeChanged:w height:h];
  });
}

- (void)streamSizeChanged:(int32_t)w height:(int32_t)h {
  if (w == _streamW && h == _streamH) return;
  const bool first = _streamW == 0;
  _streamW = w;
  _streamH = h;
  [self rebuildCursor];
  [self updatePictureFilter];
  if (!first || w <= 0 || h <= 0 || _extraIndex >= 0) return;
  // Full screen, or on its way there: the screen decides the size.
  if (_enteringFullScreen || (_window.styleMask & NSWindowStyleMaskFullScreen)) return;
  const NSRect screen = (_window.screen ?: NSScreen.mainScreen).visibleFrame;
  // One stream pixel per backing pixel; per point for a 1x desktop asked
  // for on a Retina screen (text mode).
  const double scale = DesktopScale(_window.backingScaleFactor);
  double cw = w / scale, ch = h / scale;
  const double fit = std::min({1.0, screen.size.width / cw, screen.size.height / ch});
  [_window setContentSize:NSMakeSize(cw * fit, ch * fit)];
  // The server's own display keeps its proportions; a desktop built for
  // this window takes whatever shape the window is given.
  if (!_desktopBuilt) _window.contentAspectRatio = NSMakeSize(w, h);
  [_window center];
}

- (BOOL)fitScale:(double*)s ox:(double*)ox oy:(double*)oy {
  const NSSize b = _view.bounds.size;
  if (_streamW <= 0 || _streamH <= 0 || b.width <= 0 || b.height <= 0) return NO;
  *s = std::min(b.width / _streamW, b.height / _streamH);
  *ox = (b.width - _streamW * *s) / 2;
  *oy = (b.height - _streamH * *s) / 2;
  return YES;
}

- (BOOL)streamPoint:(NSPoint)p x:(int32_t*)x y:(int32_t*)y clamp:(BOOL)clamp {
  double s, ox, oy;
  if (![self fitScale:&s ox:&ox oy:&oy]) return NO;
  double sx = (p.x - ox) / s, sy = _streamH - (p.y - oy) / s;  // view origin is bottom left
  if (sx < 0 || sy < 0 || sx >= _streamW || sy >= _streamH) {
    if (!clamp) return NO;
    sx = std::clamp(sx, 0.0, static_cast<double>(_streamW - 1));
    sy = std::clamp(sy, 0.0, static_cast<double>(_streamH - 1));
  }
  *x = static_cast<int32_t>(sx);
  *y = static_cast<int32_t>(sy);
  return YES;
}

- (BOOL)buttonHeld {
  return !_heldButtons.empty();
}

- (void)send:(const rda_input_event&)ev {
  [self sendGesture:ev];
}

- (BOOL)sendGesture:(const rda_input_event&)ev {
  if (ev.kind == RDA_INPUT_KEY_DOWN || ev.kind == RDA_INPUT_KEY_UP) {  // one made here, not typed (quickLookWithEvent:)
    [self imeRoot]->_ime->Pass([self number], {static_cast<uint32_t>(ev.kind), ev.code, ev.modifiers});
    return YES;
  }
  if (gObserveOnly && !_releasing) return YES;  // observing: the server gets no input
  // Someone points or types here: whatever macOS says of the window, it is seen.
  if (_picturePaused && !_releasing) {
    _screensOff = NO;
    [self setPicturePaused:NO];
  }
  if (ev.kind == RDA_INPUT_KEY_DOWN || ev.kind == RDA_INPUT_MOUSE_DOWN || ev.kind == RDA_INPUT_SCROLL ||
      ev.kind == RDA_INPUT_PRECISE_SCROLL) {
    // Only on a still screen (no picture for 150 ms): otherwise the next
    // picture may be one that was on its way anyway.
    const uint64_t now = rda_now_us();
    if (_inputPendingUs == 0 && now - _lastFrameUs.load() > 150'000) _inputPendingUs = now;
  }
  if (_extraIndex >= 0 ? !_extraLive : !_viewer) return YES;
  switch (ev.kind) {
    case RDA_INPUT_MOUSE_DOWN: _heldButtons.insert(ev.code); break;
    case RDA_INPUT_MOUSE_UP: _heldButtons.erase(ev.code); break;
    default: break;
  }
  _lastX = ev.x;
  _lastY = ev.y;
  if (_extraIndex >= 0) {
    return [_parent sendExtra:static_cast<NSUInteger>(_extraIndex) event:ev] != RDA_ERR_UNSUPPORTED;
  }
  return _session->SendInput(ev) != RDA_ERR_UNSUPPORTED;
}

- (void)key:(NSEvent*)e {
  [self imeRoot]->_ime->OnKey(KeyOf(e, [self number]));
}

- (void)releaseHeld {
  [self imeRoot]->_ime->ReleaseKeys([self number]);
  const std::set<uint32_t> buttons = _heldButtons;
  _releasing = YES;
  for (uint32_t b : buttons) {
    rda_input_event ev = Event(RDA_INPUT_MOUSE_UP);
    ev.code = b;
    ev.x = _lastX;
    ev.y = _lastY;
    [self send:ev];
  }
  _releasing = NO;
}

// Decode thread.
- (void)frame:(const rda_image*)img changed:(const rda_rect*)changed count:(size_t)count {
  _lastFrameUs = rda_now_us();
  ++*_came;
  [_picture frame:img changed:changed count:count];
}

// Main thread, from _picture.
- (void)show:(IOSurfaceRef)picture came:(uint64_t)came {
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  _layer.contents = (__bridge id)picture;
  [CATransaction commit];
  const uint64_t now = rda_now_us();
  ReportBook& book = [self imeRoot]->_book;
  if (came != _shownCame) {  // (the same one again when another way to enlarge it is picked)
    _shownCame = came;
    book.Shown(static_cast<double>(now - came) / 1000.0);
    if (_picture.enlargedWith >= 0) book.Enlarged(_picture.enlargeMs);
  }
  // Input to screen counts until the picture is in the layer: its copy and
  // enlargement included (7.2.0; it used to stop when the picture arrived).
  // One that came before the input is no answer to it.
  if (_inputPendingUs != 0 && came >= _inputPendingUs) {
    _responseMs = static_cast<double>(now - _inputPendingUs) / 1000.0;
    _inputPendingUs = 0;
    book.Answered(_responseMs);
  }
}

// ---- what the server's log hears of this session (docs/protocol.md, "客户端的情况")

- (ReportBook::Counts)counts {
  ReportBook::Counts c{.came = *_came};
  rda_viewer_stats st{};
  st.struct_size = sizeof(st);
  if (_session && _session->ViewerStats(&st) == RDA_OK) {
    c.decode_errors = st.decode_errors;
    c.keyframes = st.keyframe_requests;
  }
  return c;
}

- (void)report:(const rdm::ClientReport&)r {
  if (!_session) return;
  const std::string p = rdm::EncodeClientReport(r);
  _session->SendMessage(rdm::kClientReportMessageType, reinterpret_cast<const uint8_t*>(p.data()), p.size());
}

// Who this is, once for a session.
- (void)reportWho {
  const AppBuild app = RunningBuild();
  const NSOperatingSystemVersion os = NSProcessInfo.processInfo.operatingSystemVersion;
  rdm::ClientReport r;
  rdm::ClientReport::Who& who = r.who.emplace();
  who.version = rdm::VersionString();
  who.build = app.build;
  who.system = std::to_string(os.majorVersion) + "." + std::to_string(os.minorVersion);
  if (os.patchVersion > 0) who.system += "." + std::to_string(os.patchVersion);
  who.width = static_cast<int32_t>(_view.bounds.size.width);
  who.height = static_cast<int32_t>(_view.bounds.size.height);
  who.scale = _window.backingScaleFactor;
  who.full_screen = (_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
  if (!_lostWhy.empty()) {
    who.lost = std::exchange(_lostWhy, {});
    who.away_s = static_cast<double>(rda_now_us() - _lostAtUs) / 1e6;
  }
  [self report:r];
}

// What was seen since the last time. With every report of the server's, about
// once a second: the book says when it is time.
- (void)reportSeen:(BOOL)last {
  if (const auto seen = _book.Take(NowMs(), [self counts], last)) {
    rdm::ClientReport r;
    r.seen = *seen;
    [self report:r];
  }
}

- (void)lostBecause:(NSString*)reason {
  _lostWhy = reason.UTF8String ?: "";
  _lostAtUs = rda_now_us();
}

- (void)serverSilent:(BOOL)silent {
  using std::chrono::milliseconds;
  _book.Silent(silent, NowMs(), std::chrono::duration_cast<milliseconds>(rdm::RemoteSession::kStallAfter).count());
}

+ (CGImageRef)makeCursorImage:(const rda_cursor_image*)c {
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, c->bgra, static_cast<CFIndex>(c->width) * c->height * 4);
  CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGImageRef image = CGImageCreate(c->width, c->height, 8, 32, static_cast<size_t>(c->width) * 4, cs,
                                   static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                       static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst),
                                   provider, nullptr, false, kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(provider);
  CFRelease(data);
  return image;
}

// Transport thread: the image pointer is only valid during the call.
- (void)cursor:(const rda_cursor_state*)c {
  CGImageRef image = nullptr;
  if (c->image_changed && c->image) image = [RemoteWindowController makeCursorImage:c->image];
  const int32_t x = c->x, y = c->y, visible = c->visible;
  const double scale = std::max(1, c->image_scale);
  const double iw = c->image ? c->image->width / scale : -1, ih = c->image ? c->image->height / scale : -1;
  const double hx = c->image ? c->image->hotspot_x / scale : 0, hy = c->image ? c->image->hotspot_y / scale : 0;
  __weak RemoteWindowController* weakSelf = self;
  dispatch_async(dispatch_get_main_queue(), ^{
    RemoteWindowController* me = weakSelf;
    if (!me) {
      if (image) CGImageRelease(image);
      return;
    }
    [me cursorAt:x y:y visible:visible image:image width:iw height:ih hotX:hx hotY:hy];
  });
}

- (NSCursor*)remoteCursor {
  return _nsCursor;
}

- (void)rebuildCursor {
  double s, ox, oy;
  if (!_cursorImage || _cursorW <= 0 || ![self fitScale:&s ox:&ox oy:&oy]) return;
  NSImage* image = [[NSImage alloc] initWithCGImage:_cursorImage
                                               size:NSMakeSize(std::max(1.0, _cursorW * s),
                                                               std::max(1.0, _cursorH * s))];
  _nsCursor = [[NSCursor alloc] initWithImage:image hotSpot:NSMakePoint(_hotX * s, _hotY * s)];
  [_window invalidateCursorRectsForView:_view];
}

- (void)cursorAt:(int32_t)x
               y:(int32_t)y
         visible:(int32_t)visible
           image:(CGImageRef)image
           width:(double)iw
          height:(double)ih
            hotX:(double)hx
            hotY:(double)hy {
  _cursorX = x;
  _cursorY = y;
  _cursorVisible = visible;
  if (iw >= 0) {
    _cursorW = iw;
    _cursorH = ih;
    _hotX = hx;
    _hotY = hy;
  }
  if (image) {
    if (_cursorImage) CGImageRelease(_cursorImage);
    _cursorImage = image;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _cursorLayer.contents = (__bridge id)image;
    [CATransaction commit];
    [self rebuildCursor];
  }
  [self placeCursor];
}

- (void)placeCursor {
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  double s, ox, oy;
  if (!_view.pointerInside && _cursorW > 0 && [self fitScale:&s ox:&ox oy:&oy]) {
    _cursorLayer.frame = CGRectMake(ox + (_cursorX - _hotX) * s, oy + (_streamH - (_cursorY - _hotY) - _cursorH) * s,
                                    _cursorW * s, _cursorH * s);
    _cursorLayer.hidden = !_cursorVisible;
  } else {
    _cursorLayer.hidden = YES;
  }
  [CATransaction commit];
}

@end
