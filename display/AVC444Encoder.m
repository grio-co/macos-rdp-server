#import "display/AVC444Encoder.h"
#import "display/FrameEncoder.h"
#import <CoreVideo/CoreVideo.h>
#include <stdatomic.h>
#include <freerdp/primitives.h>
#include <freerdp/codec/color.h>
#define RDP_LOG_COMPONENT "encoder"
#include "logging/RDPLog.h"

@implementation AVC444Encoder {
    uint32_t _w, _h, _kbps;
    int _version;
    FrameEncoder *_enc;         /* both pictures, alternately */
    BOOL _capturingAux;         /* which picture the output in flight is */
    /* The last luma and chroma picture the encoder kept as a reference: each
     * new picture is predicted from the last of its own kind. */
    NSNumber *_mainToken, *_auxToken;
    NSMutableData *_mainOut, *_auxOut;
    BOOL _mainPresent, _mainKey, _auxPresent, _auxKey;
    /* The two 4:2:0 pictures, in FreeRDP's layout: strides a multiple of 16
     * (the split writes whole 16-pixel groups) and rows padded to 16. */
    uint8_t *_yuvMain[3], *_yuvAux[3];
    UINT32   _step[3];
    CVPixelBufferPoolRef _pool;
    atomic_bool _forceKey;
    BOOL _owesFull;      /* a stream went missing: next frame covers everything */
    uint64_t _frames, _splitNs;
}

- (instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height
                      bitrate:(uint32_t)bitrateKbps version:(int)version {
    if ((self = [super init])) {
        _w = width; _h = height; _kbps = bitrateKbps;
        _version = version == 1 ? 1 : 2;
        _mainOut = [[NSMutableData alloc] initWithCapacity:256 * 1024];
        _auxOut  = [[NSMutableData alloc] initWithCapacity:128 * 1024];
    }
    return self;
}

- (uint32_t)width       { return _w; }
- (uint32_t)height      { return _h; }
- (uint32_t)bitrateKbps { return _kbps; }

- (void)dealloc {
    [self freeBuffers];
}

- (void)freeBuffers {
    for (int i = 0; i < 3; i++) {
        free(_yuvMain[i]); _yuvMain[i] = NULL;
        free(_yuvAux[i]);  _yuvAux[i]  = NULL;
    }
    if (_pool) { CVPixelBufferPoolRelease(_pool); _pool = NULL; }
}

- (BOOL)start {
    if ((_w | _h) & 1u) {
        rdp_error("AVC444 needs an even width and height (%ux%u)", _w, _h);
        return NO;
    }
    UINT32 stride = (_w + 15u) & ~15u, rows = (_h + 15u) & ~15u;
    _step[0] = stride; _step[1] = _step[2] = stride / 2;
    for (int i = 0; i < 3; i++) {
        size_t n = (size_t)_step[i] * (i == 0 ? rows : rows / 2);
        _yuvMain[i] = calloc(1, n);
        _yuvAux[i]  = calloc(1, n);
        if (!_yuvMain[i] || !_yuvAux[i]) { [self freeBuffers]; return NO; }
    }
    /* Full range: the split's RGB->YUV matrix is full range, and the client
     * undoes exactly that one. VideoToolbox must not rescale it. */
    NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8PlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(_w),
        (id)kCVPixelBufferHeightKey: @(_h),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    if (CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs,
                                &_pool) != kCVReturnSuccess) {
        rdp_error("AVC444: pixel buffer pool could not be created");
        [self freeBuffers];
        return NO;
    }

    _enc = [[FrameEncoder alloc] initWithWidth:_w height:_h bitrate:_kbps];
    _enc.picturesPerFrame = 2;
    _enc.longTermReferences = YES;
    /* Unretained: the handler only runs inside encodeFrame (flush), on whatever
     * thread VideoToolbox uses, while self is alive and waiting for it. */
    __unsafe_unretained AVC444Encoder *me = self;
    _enc.outputHandler = ^(const uint8_t *data, size_t len, BOOL key,
                           uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
        (void)x; (void)y; (void)w; (void)h;
        NSMutableData *out = me->_capturingAux ? me->_auxOut : me->_mainOut;
        [out replaceBytesInRange:NSMakeRange(0, out.length) withBytes:data length:len];
        if (me->_capturingAux) { me->_auxPresent = YES; me->_auxKey = key; }
        else                   { me->_mainPresent = YES; me->_mainKey = key; }
    };
    if (![_enc start]) {
        [self stop];
        return NO;
    }
    atomic_store(&_forceKey, true);
    rdp_info("AVC444%s encoder ready: %ux%u, %u kbps for both pictures", _version == 2 ? "v2" : "",
             _w, _h, _kbps);
    return YES;
}

/* Copies one of the split pictures into a pixel buffer VideoToolbox can take. */
- (CVPixelBufferRef)pixelBufferFrom:(uint8_t *const *)planes CF_RETURNS_RETAINED {
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, _pool, &pb) != kCVReturnSuccess || !pb)
        return NULL;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return NULL;
    }
    for (size_t i = 0; i < 3; i++) {
        uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(pb, i);
        size_t dstStep = CVPixelBufferGetBytesPerRowOfPlane(pb, i);
        size_t rows = i == 0 ? _h : _h / 2, cols = i == 0 ? _w : _w / 2;
        for (size_t y = 0; y < rows; y++)
            memcpy(dst + y * dstStep, planes[i] + y * _step[i], cols);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    /* Say what the numbers mean, so nothing downstream guesses and converts. */
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    return pb;
}

- (void)encodeFrame:(IOSurfaceRef)surface
             dirtyX:(uint16_t)dirtyX dirtyY:(uint16_t)dirtyY
             dirtyW:(uint16_t)dirtyW dirtyH:(uint16_t)dirtyH {
    if (!_enc || !surface) return;
    if (IOSurfaceGetWidth(surface) != _w || IOSurfaceGetHeight(surface) != _h) return;
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return;

    uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    const primitives_t *prims = primitives_get();
    const prim_size_t roi = { _w, _h };
    __RGBToAVC444YUV_t split = _version == 2 ? prims->RGBToAVC444YUVv2 : prims->RGBToAVC444YUV;
    pstatus_t st = split((const BYTE *)IOSurfaceGetBaseAddress(surface), PIXEL_FORMAT_BGRX32,
                         (UINT32)IOSurfaceGetBytesPerRow(surface),
                         _yuvMain, _step, _yuvAux, _step, &roi);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (st != PRIMITIVES_SUCCESS) {
        rdp_error("AVC444: colour split failed (%d)", (int)st);
        return;
    }
    _splitNs += clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0;
    if (++_frames == 30 || _frames % 300 == 0) {   /* early once, then now and then */
        uint64_t n = _frames == 30 ? 30 : (_frames == 300 ? 270 : 300);
        rdp_verbose("AVC444: colour split averages %.1f ms per frame (%ux%u)",
                    (double)_splitNs / (double)n / 1e6, _w, _h);
        _splitNs = 0;
    }

    CVPixelBufferRef mainPB = [self pixelBufferFrom:_yuvMain];
    CVPixelBufferRef auxPB  = [self pixelBufferFrom:_yuvAux];
    if (!mainPB || !auxPB) {
        if (mainPB) CVPixelBufferRelease(mainPB);
        if (auxPB)  CVPixelBufferRelease(auxPB);
        rdp_error("AVC444: no pixel buffer");
        _owesFull = YES;
        return;
    }

    /* An IDR is asked of the luma picture; the chroma picture after it is then
     * predicted from pictures the client has. */
    if (atomic_exchange(&_forceKey, false)) {
        [_enc forceKeyframe];
        _mainToken = _auxToken = nil;      /* an IDR empties the encoder's references */
    }
    if (_owesFull) { _owesFull = NO; dirtyX = dirtyY = dirtyW = dirtyH = 0; }

    _mainPresent = _auxPresent = _mainKey = _auxKey = NO;
    _capturingAux = NO;
    _enc.outputToken = nil;
    _enc.referenceToken = _mainToken;
    [_enc encodePixelBuffer:mainPB dirtyX:dirtyX dirtyY:dirtyY dirtyW:dirtyW dirtyH:dirtyH];
    [_enc flush];
    if (_mainPresent) {
        _mainToken = _enc.outputToken;
        if (_mainKey) _auxToken = nil;     /* an IDR the encoder chose itself */
    }
    _capturingAux = YES;
    _enc.outputToken = nil;
    _enc.referenceToken = _auxToken;
    [_enc encodePixelBuffer:auxPB dirtyX:dirtyX dirtyY:dirtyY dirtyW:dirtyW dirtyH:dirtyH];
    [_enc flush];
    if (_auxPresent) {
        _auxToken = _enc.outputToken;
        if (_auxKey) _mainToken = nil;
    }
    CVPixelBufferRelease(mainPB);
    CVPixelBufferRelease(auxPB);

    if (!_mainPresent || !_auxPresent) {
        /* The encoder dropped a picture: what it would have changed is owed. */
        _owesFull = YES;
        if (!_mainPresent && !_auxPresent) return;
    }
    AVC444OutputBlock handler = self.outputHandler;
    if (handler)
        handler(_mainPresent ? _mainOut.bytes : NULL, _mainPresent ? _mainOut.length : 0,
                _auxPresent ? _auxOut.bytes : NULL, _auxPresent ? _auxOut.length : 0,
                _mainPresent && _auxPresent && _mainKey,
                dirtyX, dirtyY, dirtyW, dirtyH);
}

- (void)forceKeyframe {
    atomic_store(&_forceKey, true);
}

- (void)setBitrateKbps:(uint32_t)kbps {
    _kbps = kbps;
    [_enc setBitrateKbps:kbps];
}

- (void)stop {
    [_enc stop];
    _enc = nil;
}

@end
