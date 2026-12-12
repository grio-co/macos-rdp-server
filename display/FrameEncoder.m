#import "display/FrameEncoder.h"
#import "display/ScreenCapture.h"
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <IOSurface/IOSurface.h>
#define RDP_LOG_COMPONENT "encoder"
#include "logging/RDPLog.h"

@interface FrameEncoder ()
@property (nonatomic, assign) VTCompressionSessionRef session;
@property (nonatomic, assign) uint32_t w;
@property (nonatomic, assign) uint32_t h;
@property (nonatomic, assign, readwrite) uint32_t bitrateKbps;
@property (nonatomic, assign) int64_t  frameIndex;
@property (nonatomic, assign) uint64_t bytesEncoded;
/* Reusable Annex-B assembly buffer. VideoToolbox delivers output frames
 * serially on one callback thread, so a single buffer reset per frame
 * avoids a heap allocation + grow on every frame (60/sec). */
@property (nonatomic, strong) NSMutableData *annexBuffer;
@property (nonatomic, assign) BOOL forceNextKeyframe;
/* A frame was dropped or failed inside VideoToolbox: its changes never reached
 * the client, so the next frame out covers the whole surface. VT output thread. */
@property (atomic, assign) BOOL owesFullFrame;
@end

static void vt_callback(void *outputCallbackRefCon, void *sourceFrameRefCon,
                         OSStatus status, VTEncodeInfoFlags infoFlags,
                         CMSampleBufferRef sampleBuffer);

/* Pack/unpack a damage rect into the pointer-sized VT sourceFrameRefCon.
 * void* is 64-bit on every target arch, so four UINT16 fit exactly — this
 * carries the dirty rect to the (async) output callback with zero allocation
 * and no shared-state race. */
static inline void *pack_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    uintptr_t p = (uintptr_t)x | ((uintptr_t)y << 16) |
                  ((uintptr_t)w << 32) | ((uintptr_t)h << 48);
    return (void *)p;
}
static inline void unpack_rect(void *refcon, uint16_t *x, uint16_t *y,
                                uint16_t *w, uint16_t *h) {
    uintptr_t p = (uintptr_t)refcon;
    *x = (uint16_t)(p);       *y = (uint16_t)(p >> 16);
    *w = (uint16_t)(p >> 32); *h = (uint16_t)(p >> 48);
}

@implementation FrameEncoder

- (instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height
                      bitrate:(uint32_t)bitrateKbps {
    if ((self = [super init])) {
        _w = width; _h = height; _bitrateKbps = bitrateKbps;
        /* Pre-size to a typical compressed frame; grows on demand if needed. */
        _annexBuffer = [[NSMutableData alloc] initWithCapacity:512 * 1024];
    }
    return self;
}

- (uint32_t)width  { return _w; }
- (uint32_t)height { return _h; }

- (BOOL)start {
    rdp_verbose("creating VT H.264 session %ux%u @ %u kbps", _w, _h, _bitrateKbps);
    OSStatus err = -1;
    if (_longTermReferences) {
        /* Long-term references exist only in the low-latency rate control mode. */
        NSDictionary *spec = @{ (id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES };
        err = VTCompressionSessionCreate(kCFAllocatorDefault,
            (int32_t)_w, (int32_t)_h, kCMVideoCodecType_H264,
            (__bridge CFDictionaryRef)spec, NULL, NULL, vt_callback, (__bridge void *)self, &_session);
        if (err == noErr)
            err = VTSessionSetProperty(_session, kVTCompressionPropertyKey_EnableLTR, kCFBooleanTrue);
        if (err != noErr) {
            rdp_info("encoder has no long-term references (%d) — pictures are predicted "
                     "from the one before", (int)err);
            if (_session) { VTCompressionSessionInvalidate(_session); CFRelease(_session); _session = NULL; }
            _longTermReferences = NO;
        }
    }
    if (!_session)
        err = VTCompressionSessionCreate(kCFAllocatorDefault,
            (int32_t)_w, (int32_t)_h, kCMVideoCodecType_H264,
            NULL, NULL, NULL, vt_callback, (__bridge void *)self, &_session);
    if (err != noErr) {
        rdp_error("VTCompressionSessionCreate failed: %d", (int)err);
        return NO;
    }

    int32_t bitrate = (int32_t)(_bitrateKbps * 1000);
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_AverageBitRate,
                         (__bridge CFTypeRef)@(bitrate));
    /* NOTE: DataRateLimits was tried as a burst cap but (a) caused heavy pixelation
     * on connect by over-quantizing the keyframe and (b) did NOT fix the Reason 3334
     * desync — that still fired with tiny static-screen frames, so it is not a
     * bandwidth problem. Removed. */

    VTSessionSetProperty(_session, kVTCompressionPropertyKey_ExpectedFrameRate,
                         (__bridge CFTypeRef)@([ScreenCapture configuredFPS] * MAX(_picturesPerFrame, 1u)));
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_RealTime,           kCFBooleanTrue);
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_ProfileLevel,
                         kVTProfileLevel_H264_Baseline_AutoLevel);
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_H264EntropyMode,
                         kVTH264EntropyMode_CAVLC);
    /* Disable TIME-based periodic IDRs. VideoToolbox was emitting an IDR every 120
     * frames (~30s on a mostly-idle screen), and the Reason 3334 desync recurred at
     * ~30-90s every session even on a static screen — strongly implicating a later
     * periodic IDR PDU as the trigger. We force keyframes explicitly (on GFX-ready
     * and on restore-from-minimize); scene-change IDRs still occur as needed. A huge
     * interval effectively suppresses the periodic ones. */
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_MaxKeyFrameInterval,
                         (__bridge CFTypeRef)@(6000));

    VTCompressionSessionPrepareToEncodeFrames(_session);
    rdp_info("H.264 encoder ready: %ux%u @ %u kbps", _w, _h, _bitrateKbps);
    return YES;
}

- (void)encodeFrame:(IOSurfaceRef)surface
             dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
             dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH {
    if (!_session || !surface) return;
    CVPixelBufferRef pixbuf = NULL;
    CVReturn cvErr = CVPixelBufferCreateWithIOSurface(kCFAllocatorDefault,
                                                      surface, NULL, &pixbuf);
    if (cvErr != kCVReturnSuccess || !pixbuf) {
        rdp_error("CVPixelBufferCreateWithIOSurface failed: %d", cvErr);
        return;
    }
    [self encodePixelBuffer:pixbuf dirtyX:dirtyX dirtyY:dirtyY dirtyW:dirtyW dirtyH:dirtyH];
    CVPixelBufferRelease(pixbuf);
}

- (void)encodePixelBuffer:(CVPixelBufferRef)pixbuf
                   dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
                   dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH {
    if (!_session || !pixbuf) return;
    CMTime pts = CMTimeMake(_frameIndex++, 60);
    void *refcon = pack_rect(dirtyX, dirtyY, dirtyW, dirtyH);

    /* Force an IDR when requested (e.g. first frame after the GFX channel opens). */
    CFDictionaryRef frameProps = NULL;
    NSMutableDictionary *props = nil;
    if (_forceNextKeyframe) {
        _forceNextKeyframe = NO;
        props = [NSMutableDictionary dictionary];
        props[(id)kVTEncodeFrameOptionKey_ForceKeyFrame] = @YES;
    }
    if (_longTermReferences) {
        /* Keep this picture as a long-term reference, and predict it from the
         * one the caller named. */
        if (!props) props = [NSMutableDictionary dictionary];
        props[(id)kVTEncodeFrameOptionKey_ForceLTRRefresh] = @YES;
        if (_referenceToken && !props[(id)kVTEncodeFrameOptionKey_ForceKeyFrame])
            props[(id)kVTEncodeFrameOptionKey_AcknowledgedLTRTokens] = @[ _referenceToken ];
        _referenceToken = nil;
    }
    if (props) frameProps = CFBridgingRetain(props);
    VTCompressionSessionEncodeFrame(_session, pixbuf, pts, kCMTimeInvalid,
                                    frameProps, refcon, NULL);
    if (frameProps) CFRelease(frameProps);
}

- (void)flush {
    if (_session) VTCompressionSessionCompleteFrames(_session, kCMTimeInvalid);
}

- (void)setBitrateKbps:(uint32_t)kbps {
    if (kbps == _bitrateKbps) return;
    _bitrateKbps = kbps;
    if (!_session) return;
    int32_t bps = (int32_t)(kbps * 1000);
    VTSessionSetProperty(_session, kVTCompressionPropertyKey_AverageBitRate,
                         (__bridge CFTypeRef)@(bps));
}

- (void)forceKeyframe {
    _forceNextKeyframe = YES;
}

- (void)stop {
    if (!_session) return;
    rdp_verbose("stopping encoder after %lld frames (%llu bytes encoded)",
                _frameIndex, _bytesEncoded);
    VTCompressionSessionCompleteFrames(_session, kCMTimeIndefinite);
    VTCompressionSessionInvalidate(_session);
    CFRelease(_session);
    _session = NULL;
}

- (void)handleSampleBuffer:(CMSampleBufferRef)buf
                  dirtyRect:(void *)refcon {
    if (!CMSampleBufferDataIsReady(buf)) { self.owesFullFrame = YES; return; }
    uint16_t dx, dy, dw, dh;
    unpack_rect(refcon, &dx, &dy, &dw, &dh);
    if (self.owesFullFrame) {          /* 0x0 = whole surface (rdp_peer_send_h264_frame) */
        self.owesFullFrame = NO;
        dx = dy = dw = dh = 0;
    }

    BOOL isKey = NO;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(buf, FALSE);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        isKey = !CFDictionaryContainsKey(dict, kCMSampleAttachmentKey_NotSync);
        if (_longTermReferences) {
            CFNumberRef token = CFDictionaryGetValue(dict, kVTSampleAttachmentKey_RequireLTRAcknowledgementToken);
            self.outputToken = token ? (__bridge NSNumber *)token : nil;
        }
    }

    /* Reuse the buffer: setLength:0 keeps the allocated capacity, so steady
     * state does zero heap allocation per frame. */
    NSMutableData *annexB = self.annexBuffer;
    annexB.length = 0;

    if (isKey) {
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(buf);
        size_t count = 0;
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &count, NULL);
        rdp_debug("keyframe: %zu parameter sets", count);
        for (size_t i = 0; i < count; i++) {
            const uint8_t *ps; size_t psLen; int naluHeaderLen;
            CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &psLen,
                                                               NULL, &naluHeaderLen);
            uint8_t sc[4] = {0,0,0,1};
            [annexB appendBytes:sc length:4];
            [annexB appendBytes:ps length:psLen];
        }
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(buf);
    size_t offset = 0, totalLen = 0;
    char *baseAddr = NULL;
    CMBlockBufferGetDataPointer(block, 0, NULL, &totalLen, &baseAddr);

    while (offset < totalLen) {
        uint32_t naluLen;
        memcpy(&naluLen, baseAddr + offset, 4);
        naluLen = CFSwapInt32BigToHost(naluLen);
        offset += 4;
        uint8_t sc[4] = {0,0,0,1};
        [annexB appendBytes:sc length:4];
        [annexB appendBytes:baseAddr + offset length:naluLen];
        offset += naluLen;
    }

    _bytesEncoded += annexB.length;
    rdp_debug("encoded %zu bytes (key=%d frame=%lld)", annexB.length, isKey, _frameIndex);

    FrameEncoderOutputBlock handler = self.outputHandler;
    if (handler) handler((const uint8_t *)annexB.bytes, annexB.length, isKey,
                         dx, dy, dw, dh);
}

@end

static void vt_callback(void *outputCallbackRefCon, void *sourceFrameRefCon,
                         OSStatus status, VTEncodeInfoFlags infoFlags,
                         CMSampleBufferRef sampleBuffer) {
    FrameEncoder *enc = (__bridge FrameEncoder *)outputCallbackRefCon;
    if (status != noErr) {
        rdp_error("VT encode callback error: %d", (int)status);
        enc.owesFullFrame = YES;
        return;
    }
    if (!sampleBuffer || (infoFlags & kVTEncodeInfo_FrameDropped)) {
        enc.owesFullFrame = YES;
        return;
    }
    [(__bridge FrameEncoder *)outputCallbackRefCon handleSampleBuffer:sampleBuffer
                                                            dirtyRect:sourceFrameRefCon];
}
