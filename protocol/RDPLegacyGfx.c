#define RDP_LOG_COMPONENT "legacy"
#include "logging/RDPLog.h"
#include "protocol/RDPLegacyGfx.h"

#include <freerdp/codec/rfx.h>
#include <freerdp/codec/planar.h>
#include <freerdp/codec/interleaved.h>
#include <freerdp/codec/color.h>
#include <freerdp/update.h>
#include <winpr/stream.h>
#include <stdlib.h>
#include <string.h>

#define TILE 64u

struct RDPLegacyEncoder {
    RFX_CONTEXT *rfx;
    uint32_t     rfxWidth, rfxHeight;
    wStream     *rfxStream;
    BITMAP_PLANAR_CONTEXT      *planar;
    BITMAP_INTERLEAVED_CONTEXT *interleaved;
    uint8_t     *tiles;        /* one TILE*TILE*4 buffer per tile of the largest rect */
    size_t       tilesCap;
};

RDPLegacyEncoder *rdp_legacy_encoder_new(void) {
    return (RDPLegacyEncoder *)calloc(1, sizeof(RDPLegacyEncoder));
}

void rdp_legacy_encoder_free(RDPLegacyEncoder *e) {
    if (!e) return;
    if (e->rfx) rfx_context_free(e->rfx);
    if (e->rfxStream) Stream_Free(e->rfxStream, TRUE);
    if (e->planar) freerdp_bitmap_planar_context_free(e->planar);
    if (e->interleaved) bitmap_interleaved_context_free(e->interleaved);
    free(e->tiles);
    free(e);
}

void rdp_legacy_prepare_settings(rdpSettings *s) {
    freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_SurfaceCommandsEnabled, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_FrameMarkerCommandEnabled, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_SurfaceFrameMarkerEnabled, TRUE);
}

static bool use_rfx(const rdpSettings *s) {
    return (freerdp_settings_get_uint32(s, FreeRDP_SurfaceCommandsSupported) &
            SURFCMDS_STREAM_SURFACE_BITS) != 0 &&
           freerdp_settings_get_bool(s, FreeRDP_RemoteFxCodec) &&
           freerdp_settings_get_uint32(s, FreeRDP_RemoteFxCodecId) != 0;
}

const char *rdp_legacy_codec_name(const rdpSettings *s) {
    if (use_rfx(s)) return "RemoteFX";
    return freerdp_settings_get_uint32(s, FreeRDP_ColorDepth) >= 32
               ? "bitmap updates (planar)" : "bitmap updates (interleaved)";
}

bool rdp_legacy_has_frame_acks(const rdpSettings *s) {
    return use_rfx(s) && freerdp_settings_get_bool(s, FreeRDP_SurfaceFrameMarkerEnabled) &&
           freerdp_settings_get_uint32(s, FreeRDP_FrameAcknowledge) > 0;
}

/* ── RemoteFX surface bits ─────────────────────────────────────────────── */

static bool send_rfx(RDPLegacyEncoder *e, rdpContext *context, const uint8_t *bgra,
                     uint32_t stride, uint32_t width, uint32_t height, int32_t offX, int32_t offY,
                     const RECTANGLE_16 *rect, uint32_t frameId) {
    rdpSettings *s = context->settings;
    rdpUpdate *update = context->update;

    if (!e->rfx) {
        e->rfx = rfx_context_new(TRUE);
        if (!e->rfx) return false;
        e->rfxWidth = e->rfxHeight = 0;
    }
    if (e->rfxWidth != width || e->rfxHeight != height) {
        if (!rfx_context_reset(e->rfx, width, height)) return false;
        rfx_context_set_mode(e->rfx, (RLGR_MODE)freerdp_settings_get_uint32(s, FreeRDP_RemoteFxRlgrMode));
        rfx_context_set_pixel_format(e->rfx, PIXEL_FORMAT_BGRX32);
        e->rfxWidth  = width;
        e->rfxHeight = height;
    }
    if (!e->rfxStream) {
        e->rfxStream = Stream_New(NULL, 256 * 1024);
        if (!e->rfxStream) return false;
    }

    RFX_RECT r = { rect->left, rect->top, (UINT16)(rect->right - rect->left),
                   (UINT16)(rect->bottom - rect->top) };
    size_t numMessages = 0;
    RFX_MESSAGE_LIST *messages = rfx_encode_messages(
        e->rfx, &r, 1, bgra, width, height, stride, &numMessages,
        freerdp_settings_get_uint32(s, FreeRDP_MultifragMaxRequestSize));
    if (!messages) {
        rdp_error("rfx_encode_messages failed");
        return false;
    }

    SURFACE_BITS_COMMAND cmd = {0};
    cmd.cmdType         = CMDTYPE_STREAM_SURFACE_BITS;
    cmd.bmp.codecID     = (UINT16)freerdp_settings_get_uint32(s, FreeRDP_RemoteFxCodecId);
    cmd.destLeft        = (UINT32)offX;
    cmd.destTop         = (UINT32)offY;
    cmd.destRight       = (UINT32)offX + width;
    cmd.destBottom      = (UINT32)offY + height;
    cmd.bmp.bpp         = 32;
    cmd.bmp.width       = (UINT16)width;
    cmd.bmp.height      = (UINT16)height;
    cmd.skipCompression = TRUE;

    bool markers = freerdp_settings_get_bool(s, FreeRDP_SurfaceFrameMarkerEnabled) &&
                   update->SurfaceFrameBits != NULL;
    BOOL ok = TRUE;
    for (size_t i = 0; ok && i < numMessages; i++) {
        Stream_SetPosition(e->rfxStream, 0);
        if (!rfx_write_message(e->rfx, e->rfxStream, rfx_message_list_get(messages, i))) {
            rdp_error("rfx_write_message failed");
            ok = FALSE;
            break;
        }
        cmd.bmp.bitmapDataLength = (UINT32)Stream_GetPosition(e->rfxStream);
        cmd.bmp.bitmapData       = Stream_Buffer(e->rfxStream);
        if (markers)
            ok = update->SurfaceFrameBits(context, &cmd, i == 0, i + 1 == numMessages, frameId);
        else
            ok = update->SurfaceBits(context, &cmd);
    }
    rfx_message_list_free(messages);
    return ok ? true : false;
}

/* ── Bitmap updates (planar / interleaved tiles) ───────────────────────── */

static bool send_bitmaps(RDPLegacyEncoder *e, rdpContext *context, const uint8_t *bgra,
                         uint32_t stride, uint32_t width, uint32_t height, int32_t offX,
                         int32_t offY, const RECTANGLE_16 *rect) {
    rdpSettings *s = context->settings;
    rdpUpdate *update = context->update;
    if (!update->BitmapUpdate) return false;
    const uint32_t depth = freerdp_settings_get_uint32(s, FreeRDP_ColorDepth);
    const bool planar = depth >= 32;

    if (planar && !e->planar) {
        DWORD flags = PLANAR_FORMAT_HEADER_RLE;
        if (freerdp_settings_get_bool(s, FreeRDP_DrawAllowSkipAlpha)) flags |= PLANAR_FORMAT_HEADER_NA;
        e->planar = freerdp_bitmap_planar_context_new(flags, TILE, TILE);
        if (!e->planar) return false;
    }
    if (!planar && !e->interleaved) {
        e->interleaved = bitmap_interleaved_context_new(TRUE);
        if (!e->interleaved) return false;
    }

    /* Tiles start on a 4-pixel grid and are at least 4x4 (both codecs need it);
     * the picture's own edge may leave a narrower strip, which is widened back
     * into the picture instead of dropped. */
    uint32_t x0 = rect->left & ~3u, y0 = rect->top & ~3u;
    uint32_t x1 = rect->right, y1 = rect->bottom;
    if (x1 > width)  x1 = width;
    if (y1 > height) y1 = height;
    if (x1 <= x0 || y1 <= y0) return true;
    if (x1 - x0 < 4) x0 = x1 >= 4 ? x1 - 4 : 0;
    if (y1 - y0 < 4) y0 = y1 >= 4 ? y1 - 4 : 0;
    if (x1 - x0 < 4 || y1 - y0 < 4) return true;      /* a picture under 4 px: nothing to do */

    const uint32_t cols = (x1 - x0 + TILE - 1) / TILE, rows = (y1 - y0 + TILE - 1) / TILE;
    const size_t count = (size_t)cols * rows, tileBytes = TILE * TILE * 4;
    if (e->tilesCap < count * tileBytes) {
        uint8_t *nb = (uint8_t *)realloc(e->tiles, count * tileBytes);
        if (!nb) return false;
        e->tiles = nb;
        e->tilesCap = count * tileBytes;
    }
    BITMAP_DATA *bitmaps = (BITMAP_DATA *)calloc(count, sizeof(BITMAP_DATA));
    if (!bitmaps) return false;

    const uint32_t bytesPerPixel = planar ? 4 : (depth + 7) / 8;
    size_t k = 0;
    for (uint32_t ty = 0; ty < rows; ty++) {
        for (uint32_t tx = 0; tx < cols; tx++) {
            uint32_t left = x0 + tx * TILE, top = y0 + ty * TILE;
            uint32_t w = x1 - left < TILE ? x1 - left : TILE;
            uint32_t h = y1 - top < TILE ? y1 - top : TILE;
            /* The last column/row can be a sliver: take it from further in. */
            if (w < 4) { left = x1 - 4; w = 4; }
            if (h < 4) { top = y1 - 4; h = 4; }
            /* Widths are sent in multiples of 4 where the picture allows it. */
            if ((w & 3u) && left + ((w + 3u) & ~3u) <= width) w = (w + 3u) & ~3u;
            if ((h & 3u) && top + ((h + 3u) & ~3u) <= height) h = (h + 3u) & ~3u;

            BITMAP_DATA *b = &bitmaps[k];
            uint8_t *buf = e->tiles + k * tileBytes;
            UINT32 len = (UINT32)tileBytes;
            if (planar) {
                const uint8_t *src = bgra + (size_t)top * stride + (size_t)left * 4;
                if (!freerdp_bitmap_compress_planar(e->planar, src, PIXEL_FORMAT_BGRX32, w, h,
                                                    stride, buf, &len))
                    continue;
            } else {
                if (!interleaved_compress(e->interleaved, buf, &len, w, h, bgra,
                                          PIXEL_FORMAT_BGRX32, stride, left, top, NULL, depth))
                    continue;
            }
            b->destLeft           = (UINT32)(offX + (int32_t)left);
            b->destTop            = (UINT32)(offY + (int32_t)top);
            b->destRight          = b->destLeft + w - 1;
            b->destBottom         = b->destTop + h - 1;
            b->width              = w;
            b->height             = h;
            b->bitsPerPixel       = planar ? 32 : depth;
            b->compressed         = TRUE;
            b->bitmapDataStream   = buf;
            b->bitmapLength       = len;
            b->cbScanWidth        = w * bytesPerPixel;
            b->cbUncompressedSize = w * h * bytesPerPixel;
            b->cbCompFirstRowSize = 0;
            b->cbCompMainBodySize = len;
            k++;
        }
    }

    /* One Bitmap Update PDU must fit the client's reassembly buffer: send the
     * tiles in as many updates as that takes. */
    uint32_t maxUpdate = freerdp_settings_get_uint32(s, FreeRDP_MultifragMaxRequestSize);
    if (maxUpdate < 16 * 1024) maxUpdate = 16 * 1024;
    BOOL ok = TRUE;
    size_t first = 0;
    while (ok && first < k) {
        size_t n = 0;
        uint32_t size = 1024;
        while (first + n < k && n < UINT16_MAX &&
               (n == 0 || size + bitmaps[first + n].bitmapLength + 32 < maxUpdate)) {
            size += bitmaps[first + n].bitmapLength + 32;
            n++;
        }
        BITMAP_UPDATE bu = {0};
        bu.number     = (UINT32)n;
        bu.rectangles = &bitmaps[first];
        ok = update->BitmapUpdate(context, &bu);
        first += n;
    }
    free(bitmaps);
    return ok ? true : false;
}

bool rdp_legacy_send(RDPLegacyEncoder *e, rdpContext *context,
                     const uint8_t *bgra, uint32_t stride,
                     uint32_t width, uint32_t height,
                     int32_t offX, int32_t offY,
                     const RECTANGLE_16 *rect, uint32_t frameId) {
    if (!e || !context || !bgra || !rect || offX < 0 || offY < 0) return false;
    if (rect->right <= rect->left || rect->bottom <= rect->top) return true;
    if (use_rfx(context->settings))
        return send_rfx(e, context, bgra, stride, width, height, offX, offY, rect, frameId);
    return send_bitmaps(e, context, bgra, stride, width, height, offX, offY, rect);
}
