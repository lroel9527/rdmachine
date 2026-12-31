#include "picture_presenter.h"

#import <IOSurface/IOSurfaceObjC.h>

#include "upscaler_model.h"

using namespace rdmclient;

namespace {

// `r` grown by `g` on each side, within a w x h picture (may come out empty).
rda_rect Grown(const rda_rect& r, int32_t g, int32_t w, int32_t h) {
  const int32_t x0 = std::max(0, r.x - g), y0 = std::max(0, r.y - g);
  const int32_t x1 = std::min(w, r.x + r.w + g), y1 = std::min(h, r.y + r.h + g);
  return rda_rect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

bool Covers(const rda_rect& a, const rda_rect& b) {
  return a.x <= b.x && a.y <= b.y && a.x + a.w >= b.x + b.w && a.y + a.h >= b.y + b.h;
}

// Adds `n` areas to what is lacking of a w x h picture. The same one again and
// again (a page that scrolls) counts once; many small ones become all of it.
void Owe(std::vector<rda_rect>& lacks, const rda_rect* areas, size_t n, int32_t w, int32_t h) {
  for (const rda_rect* r = areas; r != areas + n; ++r) {
    if (std::any_of(lacks.begin(), lacks.end(), [&](const rda_rect& l) { return Covers(l, *r); })) continue;
    std::erase_if(lacks, [&](const rda_rect& l) { return Covers(*r, l); });
    lacks.push_back(*r);
    if (lacks.size() > 64) lacks.assign(1, rda_rect{0, 0, w, h});
  }
}

// A surface, and what it lacks of the newest picture.
struct Buffer {
  IOSurface* surface;
  std::vector<rda_rect> lacks;
  uint64_t picture;  // the number of the one in it
};

// With the newest picture, with the one a round works on, in the layer, two
// still with the window server, and one to write into.
constexpr size_t kMostBuffers = 6;

// The buffer to write the next picture into: none of `kept`, and none that the
// window server still shows (it goes on with a surface for a moment after the
// layer has the next one); of the others the one written longest ago. If there
// is none, another is made: usually two or three do. (Should the window server
// ever keep more than it is given here, it gets a picture in pieces for one
// refresh.) -1: there is no memory. `scale`: 2 for enlarged pictures.
int ToWrite(std::vector<Buffer>& all, std::initializer_list<int> kept, int32_t w, int32_t h, int32_t scale) {
  int free = -1, shown = -1;
  for (int i = 0; i < static_cast<int>(all.size()); ++i) {
    if (std::find(kept.begin(), kept.end(), i) != kept.end()) continue;
    int& best = IOSurfaceIsInUse((__bridge IOSurfaceRef)all[i].surface) ? shown : free;
    if (best < 0 || all[i].picture < all[best].picture) best = i;
  }
  if (free >= 0) return free;
  if (all.size() < kMostBuffers) {
    if (IOSurfaceRef s = MakeSurface(scale * w, scale * h)) {
      all.push_back({CFBridgingRelease(s), {rda_rect{0, 0, w, h}}, 0});
      return static_cast<int>(all.size()) - 1;
    }
  }
  return shown;
}

void Copy(const rda_image& img, const std::vector<rda_rect>& rects, IOSurface* to) {
  IOSurfaceRef s = (__bridge IOSurfaceRef)to;
  IOSurfaceLock(s, 0, nullptr);
  auto* dst = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(s));
  const size_t stride = IOSurfaceGetBytesPerRow(s);
  for (const rda_rect& changed : rects) {
    const rda_rect r = Grown(changed, 0, img.width, img.height);
    if (r.w == 0) continue;
    for (int32_t y = r.y; y < r.y + r.h; ++y) {
      std::memcpy(dst + static_cast<size_t>(y) * stride + static_cast<size_t>(r.x) * 4,
                  img.data + static_cast<size_t>(y) * img.stride + static_cast<size_t>(r.x) * 4,
                  static_cast<size_t>(r.w) * 4);
    }
  }
  IOSurfaceUnlock(s, 0, nullptr);
}

// What a round has in hand.
struct Round {
  uint64_t gen, picture, came;  // the newest picture as the round took it
  int how;                      // how it was wanted then
  int big = -1;                 // the enlarged buffer it went into; -1: shown as it came
  double ms = -1;               // ... and what that took
  IOSurface* surface;           // to show
};

}  // namespace

@implementation PicturePresenter {
  void (^_show)(IOSurfaceRef, uint64_t);
  dispatch_queue_t _enlarging;
  std::unique_ptr<PictureUpscaler> _upscaler;  // on _enlarging only; made on first use, none if this Mac cannot
  BOOL _upscalerTried;                         // (the same)
  // Held while a picture is copied in: when the session moves, the old viewer
  // and the new one deliver at the same time for a moment.
  std::mutex _copying;

  // Who may write into which surface is settled under _mu, which is held for
  // moments only, never while a picture is copied or the GPU works.
  std::mutex _mu;
  int32_t _w, _h;              // the pictures' size
  uint64_t _gen;               // counts startOver: a round from before it shows nothing
  std::vector<Buffer> _small;  // pictures as they came
  int _newest;                 // of _small: has the newest picture; -1: there is none
  int _taken;                  // ... the round under way works on it; -1: none does
  int _inLayer;                // ... is in the layer; -1: an enlarged one is, or nothing
  uint64_t _came;              // when the newest picture came
  uint64_t _pictures;          // how many have come
  std::vector<Buffer> _big;    // enlarged ones
  int _bigInLayer;
  std::vector<rda_rect> _redo;  // changed since the upscaler's own picture was brought up to date
  int _redoneWith;              // the Upscaler that made that; -1: none, or it failed
  int _how;                     // wanted: an Upscaler; -1: as they came
  BOOL _underWay;               // a round is
  uint64_t _shownPicture;       // what the last round showed
  int _shownHow;                // ... and how it had been wanted
}

- (instancetype)initWithShow:(void (^)(IOSurfaceRef, uint64_t))show {
  if (!(self = [super init])) return nil;
  _show = [show copy];
  _enlarging = dispatch_queue_create(
      "rdmachine.enlarge",
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL, QOS_CLASS_USER_INTERACTIVE, 0));
  _enlargedWith = _how = _shownHow = -1;
  [self startOver:0 height:0];
  return self;
}

// Under _mu (but for init). Pictures of another size, or none any more: new
// surfaces. A round under way keeps those it works with.
- (void)startOver:(int32_t)w height:(int32_t)h {
  _w = w;
  _h = h;
  ++_gen;
  _small.clear();
  _big.clear();
  _newest = _taken = _inLayer = _bigInLayer = -1;
  _redo.clear();
  _redoneWith = -1;
}

- (void)frame:(const rda_image*)img changed:(const rda_rect*)changed count:(size_t)count {
  const uint64_t now = rda_now_us();
  const rda_rect all{0, 0, img->width, img->height};
  if (count == 0) {
    changed = &all;
    count = 1;
  }
  std::lock_guard<std::mutex> one(_copying);
  int to;
  uint64_t gen;
  IOSurface* surface;
  std::vector<rda_rect> lacks;
  {
    std::lock_guard<std::mutex> lock(_mu);
    if (img->width != _w || img->height != _h) [self startOver:img->width height:img->height];
    for (Buffer& b : _small) Owe(b.lacks, changed, count, _w, _h);
    to = ToWrite(_small, {_newest, _taken, _inLayer}, _w, _h, 1);
    if (to < 0) return [self startOver:0 height:0];  // no memory: the next picture tries again
    gen = _gen;
    surface = _small[to].surface;
    lacks.swap(_small[to].lacks);
  }
  Copy(*img, lacks, surface);
  std::lock_guard<std::mutex> lock(_mu);
  if (gen != _gen) return;  // cleared meanwhile
  _small[to].picture = ++_pictures;
  _newest = to;
  _came = now;
  Owe(_redo, changed, count, _w, _h);  // not before: a round that starts meanwhile has the picture before this one
  [self next];
}

// Under _mu. Starts a round if the newest picture is not in the layer the way
// it is wanted. While one is under way there is nothing to do: its end comes
// here.
- (void)next {
  if (_underWay || _newest < 0) return;
  if (_small[_newest].picture == _shownPicture && _how == _shownHow) return;
  _underWay = YES;
  if (_how < 0) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self showNewest];
    });
  } else {
    dispatch_async(_enlarging, ^{
      [self enlargeNewest];
    });
  }
}

// Under _mu, as a round gets to work. Nobody writes into what it takes until
// the round has ended.
- (Round)take {
  _taken = _newest;
  return {.gen = _gen, .picture = _small[_newest].picture, .came = _came, .how = _how, .surface = _small[_newest].surface};
}

// Main thread: a round that shows the newest picture as it came.
- (void)showNewest {
  Round r;
  {
    std::lock_guard<std::mutex> lock(_mu);
    if (_newest < 0 || _how >= 0) {  // cleared meanwhile, or to be enlarged after all
      _underWay = NO;
      [self next];
      return;
    }
    r = [self take];
  }
  [self show:r];
}

// On _enlarging: a round that enlarges the newest picture. If that cannot be
// done, it is shown as it came.
- (void)enlargeNewest {
  if (!_upscalerTried) {
    _upscalerTried = YES;
    _upscaler = PictureUpscaler::Create();
    if (!_upscaler) NSLog(@"upscaler: not available on this Mac: pixels repeated");
  }
  Round r;
  IOSurface* big = nil;
  std::vector<rda_rect> redo, lacks;
  {
    std::lock_guard<std::mutex> lock(_mu);
    if (_newest < 0) {  // cleared meanwhile
      _underWay = NO;
      return;
    }
    r = [self take];
    if (_how >= 0 && _upscaler) r.big = ToWrite(_big, {_bigInLayer}, _w, _h, 2);
    if (r.big >= 0) {
      if (_redoneWith != _how) _redo.assign(1, rda_rect{0, 0, _w, _h});
      redo.swap(_redo);
      std::vector<rda_rect> new_there;
      for (const rda_rect& changed : redo) new_there.push_back(Grown(changed, upscaler::kReach, _w, _h));
      for (Buffer& b : _big) Owe(b.lacks, new_there.data(), new_there.size(), _w, _h);
      big = _big[r.big].surface;
      lacks.swap(_big[r.big].lacks);
    }
  }
  if (big) {
    const uint64_t t0 = rda_now_us();
    const bool ok = _upscaler->Run(static_cast<Upscaler>(r.how), (__bridge IOSurfaceRef)r.surface, redo,
                                   (__bridge IOSurfaceRef)big, lacks);
    r.ms = static_cast<double>(rda_now_us() - t0) / 1000.0;
    std::lock_guard<std::mutex> lock(_mu);
    if (r.gen == _gen) {
      _redoneWith = ok ? r.how : -1;
      if (ok) {
        _big[r.big].picture = r.picture;
      } else {
        _big[r.big].lacks.assign(1, rda_rect{0, 0, _w, _h});  // who knows what is in it now
      }
    }
    if (ok) {
      r.surface = big;
    } else {
      r.big = -1;
    }
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    [self show:r];
  });
}

// Main thread: the end of a round.
- (void)show:(const Round&)r {
  bool ours;
  {
    std::lock_guard<std::mutex> lock(_mu);
    ours = r.gen == _gen;
  }
  if (ours) {
    _show((__bridge IOSurfaceRef)r.surface, r.came);
    _enlargedWith = r.big >= 0 ? r.how : -1;
    _enlargeMs = r.ms;
  }
  std::lock_guard<std::mutex> lock(_mu);
  // The one that was in the layer is given up only now that the next is there.
  if (r.gen == _gen) {
    _inLayer = r.big < 0 ? _taken : -1;
    _bigInLayer = r.big;
    _taken = -1;
    _shownPicture = r.picture;
    _shownHow = r.how;
  }
  _underWay = NO;
  [self next];
}

- (void)enlargeWith:(int)how {
  std::lock_guard<std::mutex> lock(_mu);
  _how = how;
  [self next];
}

- (void)clear {
  {
    std::lock_guard<std::mutex> lock(_mu);
    [self startOver:0 height:0];
  }
  _enlargedWith = -1;
  dispatch_async(_enlarging, ^{
    if (self->_upscaler) self->_upscaler->Reset();
  });
}

@end
