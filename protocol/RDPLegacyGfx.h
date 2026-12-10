#pragma once
/*
 * Picture for clients that do not use the graphics pipeline (MS-RDPEGFX):
 * Guacamole, Remmina and FreeRDP 2 in their default settings, rdesktop, old
 * mstsc. A Windows host serves them with the older graphics of MS-RDPBCGR, and
 * so does this:
 *
 *   RemoteFX      Surface Bits commands, when the client lists the RemoteFX
 *                 codec and stream surface bits. Lossy, good compression.
 *   Bitmap update 64x64 tiles, RDP 6 planar (lossless RLE) at 32 bpp, else
 *                 interleaved RLE at the client's colour depth. Every client
 *                 understands this.
 *
 * One encoder per monitor; its picture is drawn into the client's single
 * desktop at the monitor's position. Not thread-safe: the caller serializes
 * calls per encoder and holds the transport lock across rdp_legacy_send (it
 * encodes and writes as it goes).
 */
#include <stdbool.h>
#include <stdint.h>
#include <freerdp/freerdp.h>

typedef struct RDPLegacyEncoder RDPLegacyEncoder;

RDPLegacyEncoder *rdp_legacy_encoder_new(void);
void rdp_legacy_encoder_free(RDPLegacyEncoder *e);

/* Server settings that make these paths available; call before the capability
 * exchange (PostConnect), for a client without the graphics pipeline only. */
void rdp_legacy_prepare_settings(rdpSettings *settings);

/* "RemoteFX" or "bitmap updates (planar / interleaved)": what this client gets.
 * Valid after activation. */
const char *rdp_legacy_codec_name(const rdpSettings *settings);

/* True if frames sent to this client are acknowledged (RemoteFX with frame
 * markers and a client that acknowledges them); the caller may then pace on
 * peer->ack_frame_id. */
bool rdp_legacy_has_frame_acks(const rdpSettings *settings);

/* Encode and send `rect` (monitor pixels) of a monitor picture.
 *   bgra/stride/width/height  the whole monitor picture, 32-bit BGRX top-down
 *   offX/offY                 the monitor's position in the client's desktop
 *   frameId                   used when rdp_legacy_has_frame_acks() */
bool rdp_legacy_send(RDPLegacyEncoder *e, rdpContext *context,
                     const uint8_t *bgra, uint32_t stride,
                     uint32_t width, uint32_t height,
                     int32_t offX, int32_t offY,
                     const RECTANGLE_16 *rect, uint32_t frameId);
