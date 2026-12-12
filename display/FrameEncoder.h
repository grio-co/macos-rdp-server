#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

NS_ASSUME_NONNULL_BEGIN

/* Delivers an encoded H.264 frame plus the damage rectangle (surface pixels)
 * that this frame updates. The dirty rect is carried per-frame through the
 * encoder so the GFX layer can signal the correct AVC420 region. */
typedef void (^FrameEncoderOutputBlock)(const uint8_t *data, size_t len,
                                         BOOL isKeyFrame,
                                         uint16_t dirtyX, uint16_t dirtyY,
                                         uint16_t dirtyW, uint16_t dirtyH);

@interface FrameEncoder : NSObject

@property (nonatomic, copy, nullable) FrameEncoderOutputBlock outputHandler;
@property (nonatomic, readonly) uint32_t width;
@property (nonatomic, readonly) uint32_t height;

- (instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height
                      bitrate:(uint32_t)bitrateKbps;
/* Long-term references, for AVC444, which feeds two different kinds of picture
 * alternately through one encoder: each must be predicted from the last picture
 * of its own kind, not from the one just before it. Set `longTermReferences`
 * before start (it reads back NO if the encoder cannot do it). Every picture
 * then comes out with `outputToken`; set `referenceToken` to the token of the
 * picture the next one should be predicted from (nil = encoder's choice). */
@property (nonatomic, assign) BOOL longTermReferences;
@property (nonatomic, strong, nullable) NSNumber *referenceToken;
@property (nonatomic, strong, nullable) NSNumber *outputToken;
/* Set before start: pictures per captured frame (2 for AVC444), for the
 * encoder's rate control. Default 1. */
@property (nonatomic, assign) uint32_t picturesPerFrame;
- (BOOL)start;
- (void)encodeFrame:(IOSurfaceRef)surface
             dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
             dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH;
/* Same, for a pixel buffer the caller filled (planar YUV, for AVC444). */
- (void)encodePixelBuffer:(CVPixelBufferRef)pixbuf
                   dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
                   dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH;
/* Blocks until every frame handed in so far has come out (outputHandler has
 * run for it) or been dropped. */
- (void)flush;
/* Force the next encoded frame to be an IDR keyframe. Used when the GFX channel
 * becomes ready: any frames encoded before that point were discarded (not sent),
 * so the first frame the client receives must be a self-contained keyframe — a
 * P-frame referencing never-sent frames is undecodable and renders black. */
- (void)forceKeyframe;
/* Change the average bitrate of the running session (adaptive bitrate). */
- (void)setBitrateKbps:(uint32_t)kbps;
@property (nonatomic, readonly) uint32_t bitrateKbps;
- (void)stop;

@end

NS_ASSUME_NONNULL_END
