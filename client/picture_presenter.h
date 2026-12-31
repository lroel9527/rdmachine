// A picture's way from the library's decode thread to the window's layer.
//
// Each picture is copied in as it comes. Then a round brings the newest one to
// the layer the way it is wanted: enlarged first (docs/upscaler.md; on a queue
// of its own), or as it came. One round is under way at a time, and its end
// looks whether something newer has come: so the last picture of a burst gets
// to the screen however close together they come and however busy the main
// thread is, and while the screen is still, nothing runs.
#pragma once
#include "client_support.h"

@interface PicturePresenter : NSObject

// `show` runs on the main thread: put `picture` into the layer. `came` is when
// the library delivered it (rda_now_us).
- (instancetype)initWithShow:(void (^)(IOSurfaceRef picture, uint64_t came))show;

// A library thread: the whole picture and what changed in it (nothing given:
// everything). Copies it and returns, without waiting for the GPU or for the
// main thread.
- (void)frame:(const rda_image*)img changed:(const rda_rect*)changed count:(size_t)count;

// Main thread. From now on pictures are enlarged with `how` (an Upscaler), or
// shown as they came (-1): the one on screen too, at once.
- (void)enlargeWith:(int)how;

// Main thread: the session ended. Lets go of its pictures; none of them is
// shown after this.
- (void)clear;

// For the statistics, main thread: what enlarged the picture in the layer (-1:
// it is there as it came), and how long that took.
@property(nonatomic, readonly) int enlargedWith;
@property(nonatomic, readonly) double enlargeMs;

@end
