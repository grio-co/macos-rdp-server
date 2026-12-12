#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

NS_ASSUME_NONNULL_BEGIN

/* One frame as the two H.264 streams of AVC444 (MS-RDPEGFX 3.3.8.3.2 / .3):
 * `main` decodes to the luma frame, `aux` to the chroma frame. A picture the
 * encoder dropped has length 0. `isKeyFrame`: both are present and the luma
 * picture is an IDR (the chroma picture follows it in the same stream). The pointers are valid only during the call. */
typedef void (^AVC444OutputBlock)(const uint8_t *_Nullable main, size_t mainLen,
                                  const uint8_t *_Nullable aux, size_t auxLen,
                                  BOOL isKeyFrame,
                                  uint16_t dirtyX, uint16_t dirtyY,
                                  uint16_t dirtyW, uint16_t dirtyH);

/* AVC444 encoder for one monitor. A 4:4:4 picture does not fit H.264's 4:2:0,
 * so it is split into two 4:2:0 pictures (FreeRDP's RGBToAVC444YUV primitives,
 * on the CPU). Both go through ONE H.264 encoder, luma picture then chroma
 * picture, because the client decodes them with one decoder as consecutive
 * frames of one stream (MS-RDPEGFX 3.3.8.3.2). Encoding is synchronous:
 * encodeFrame returns after outputHandler has run, so the pictures of a frame
 * can never be paired wrongly. Width and height must be even. */
@interface AVC444Encoder : NSObject

@property (nonatomic, copy, nullable) AVC444OutputBlock outputHandler;
@property (nonatomic, readonly) uint32_t width;
@property (nonatomic, readonly) uint32_t height;
@property (nonatomic, readonly) uint32_t bitrateKbps;   /* both streams together */

/* `version` 1 = AVC444, 2 = AVC444v2 (they differ in how the chroma frame is
 * laid out). */
- (instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height
                      bitrate:(uint32_t)bitrateKbps version:(int)version;
- (BOOL)start;
/* `surface` is BGRA, width x height. Call from one thread at a time. */
- (void)encodeFrame:(IOSurfaceRef)surface
             dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
             dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH;
- (void)forceKeyframe;   /* any thread */
- (void)setBitrateKbps:(uint32_t)kbps;
- (void)stop;

@end

NS_ASSUME_NONNULL_END
