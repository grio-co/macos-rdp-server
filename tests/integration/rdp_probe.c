/*
 * rdp_probe — headless RDP client that exercises the server's display protocol:
 * GFX ResetGraphics / CreateSurface / MapSurfaceToOutput, the DISP caps, and two
 * live layout changes (a resize, then a two-monitor layout). With --reconnect it
 * then drops the connection without saying goodbye and reconnects with the
 * auto-reconnect cookie the server issued.
 *
 * --quick skips the layout changes: connect, see the first output, then hold.
 *
 *   rdp_probe [--expect-monitors N] [--quick] [--reconnect] -- <FreeRDP client args, e.g. /v:127.0.0.1:33899 ...>
 *
 * Exit status 0 when every step was observed. Built against Homebrew FreeRDP's
 * client libraries by tests/integration/build-probe.sh; driven by
 * tests/integration/run-display-test.sh.
 */
#include <unistd.h>
#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/event.h>
#include <freerdp/autodetect.h>
#include <freerdp/heartbeat.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef struct { rdpClientContext common; } ProbeContext;

static RdpgfxClientContext *g_gfx;
static DispClientContext   *g_disp;
static pcRdpgfxResetGraphics      o_reset;
static pcRdpgfxCreateSurface      o_create;
static pcRdpgfxMapSurfaceToOutput o_map;
static pcRdpgfxSurfaceCommand     o_cmd;

static int      g_resets, g_creates, g_maps, g_caps;
static uint64_t g_cmds;
static UINT32   g_w, g_h, g_mons, g_capsMax;

static UINT w_reset(RdpgfxClientContext *c, const RDPGFX_RESET_GRAPHICS_PDU *p) {
    g_resets++; g_w = p->width; g_h = p->height; g_mons = p->monitorCount;
    printf("  ResetGraphics #%d: %ux%u, %u monitor(s)\n", g_resets, p->width, p->height,
           p->monitorCount);
    for (UINT32 i = 0; i < p->monitorCount; i++) {
        const MONITOR_DEF *m = &p->monitorDefArray[i];
        printf("    monitor %u: (%d,%d)-(%d,%d)%s\n", i, m->left, m->top, m->right,
               m->bottom, (m->flags & 1) ? " primary" : "");
    }
    return o_reset(c, p);
}
static UINT w_create(RdpgfxClientContext *c, const RDPGFX_CREATE_SURFACE_PDU *p) {
    g_creates++;
    printf("  CreateSurface %u: %ux%u\n", p->surfaceId, p->width, p->height);
    return o_create(c, p);
}
static UINT w_map(RdpgfxClientContext *c, const RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU *p) {
    g_maps++;
    printf("  MapSurfaceToOutput %u at (%u,%u)\n", p->surfaceId, p->outputOriginX,
           p->outputOriginY);
    return o_map(c, p);
}
/* Slow-client simulation: the client decodes/acks one frame per g_slowMs (the
 * FrameAcknowledge goes out after this callback returns), and once stalls for
 * g_stallMs after frame 30 (acks stop completely for that long). */
static UINT32 g_slowMs, g_stallMs;
/* --hold-ms: stay connected this long after the last step (drive tests);
 * --hold-until: end the hold early once this file exists. */
static UINT32 g_holdMs;
static const char *g_holdUntil;
static bool g_reconnect, g_quick;
/* --expect-netchar: the server must report the round-trip time it measured
 * (Network Characteristics Result); needs /network:auto among the client args. */
static bool g_expectNetchar;
static int  g_netchars;
static pNetworkCharacteristicsResult o_netchar;
/* --rel-mouse: ask for relative mouse input; the server must offer it. Two
 * moves that cancel out are sent, so the Mac's pointer ends where it was. */
static bool g_relMouse;

/* --expect-heartbeat: the server must send Heartbeat PDUs; needs /heartbeat. */
static bool g_expectHeartbeat;
static int  g_heartbeats;
static BOOL w_heartbeat(freerdp *instance, BYTE period, BYTE count1, BYTE count2) {
    (void)instance;
    if (g_heartbeats++ == 0)
        printf("  heartbeat: every %u s, warn after %u, reconnect after %u\n", period, count1, count2);
    return TRUE;
}
static BOOL w_netchar(rdpAutoDetect *ad, RDP_TRANSPORT_TYPE transport, UINT16 seq,
                      const rdpNetworkCharacteristicsResult *r) {
    static bool sawBandwidth;
    if (g_netchars++ == 0)
        printf("  network characteristics: base RTT %u ms, average RTT %u ms\n",
               r->baseRTT, r->averageRTT);
    if (!sawBandwidth && r->type == RDP_NETCHAR_RESULT_TYPE_BASE_RTT_BW_AVG_RTT) {
        sawBandwidth = true;
        printf("  network characteristics: bandwidth %u kbit/s\n", r->bandwidth);
    }
    return o_netchar ? o_netchar(ad, transport, seq, r) : TRUE;
}
/* --no-h264: connect as a client that cannot decode H.264; every frame must then
 * arrive in another codec, and decode. */
static bool g_noH264;
/* --legacy: connect without the graphics pipeline (use -gfx among the client
 * args, plus /rfx or /bpp:16 to pick the codec); only the picture is checked. */
static bool g_legacy;
/* --legacy-resize: after the first picture, ask for 1600x900 through the
 * display-control channel; the server must resize the desktop and draw again. */
static bool g_legacyResize;
static int  g_desktopResizes;
static uint64_t g_avcCmds, g_avc444Cmds, g_progCmds, g_cmdErrors;
/* --expect-avc444: the frames must be AVC444 (needs /gfx:AVC444 and a server
 * told to send it), decode without error and give a picture.
 * --picture: check the decoded picture at the end and print its mean colour. */
static bool g_expectAvc444, g_picture;
static UINT w_cmd(RdpgfxClientContext *c, const RDPGFX_SURFACE_COMMAND *p) {
    g_cmds++;
    if (p->codecId == RDPGFX_CODECID_AVC420 || p->codecId == RDPGFX_CODECID_AVC444 ||
        p->codecId == RDPGFX_CODECID_AVC444v2) g_avcCmds++;
    if (p->codecId == RDPGFX_CODECID_AVC444 || p->codecId == RDPGFX_CODECID_AVC444v2) g_avc444Cmds++;
    if (p->codecId == RDPGFX_CODECID_CAPROGRESSIVE) g_progCmds++;
    if (g_stallMs && g_cmds == 30) {
        printf("  stall: no acks for %u ms\n", g_stallMs);
        fflush(stdout);
        Sleep(g_stallMs);
    } else if (g_slowMs) {
        Sleep(g_slowMs);
    }
    UINT rc = o_cmd(c, p);
    if (rc != CHANNEL_RC_OK) g_cmdErrors++;
    return rc;
}
static UINT w_caps(DispClientContext *d, UINT32 maxMon, UINT32 a, UINT32 b) {
    (void)d;
    g_caps = 1; g_capsMax = maxMon;
    printf("  DISP caps: MaxNumMonitors=%u area=%ux%u\n", maxMon, a, b);
    return CHANNEL_RC_OK;
}

static void on_channel_connected(void *context, const ChannelConnectedEventArgs *e) {
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
        g_disp = (DispClientContext *)e->pInterface;
        g_disp->DisplayControlCaps = w_caps;
        return;
    }
    freerdp_client_OnChannelConnectedEventHandler(context, e);
    if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) {
        g_gfx = (RdpgfxClientContext *)e->pInterface;
        o_reset = g_gfx->ResetGraphics;        g_gfx->ResetGraphics = w_reset;
        o_create = g_gfx->CreateSurface;       g_gfx->CreateSurface = w_create;
        o_map = g_gfx->MapSurfaceToOutput;     g_gfx->MapSurfaceToOutput = w_map;
        o_cmd = g_gfx->SurfaceCommand;         g_gfx->SurfaceCommand = w_cmd;
    }
}
static void on_channel_disconnected(void *context, const ChannelDisconnectedEventArgs *e) {
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) { g_disp = NULL; return; }
    if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0) g_gfx = NULL;
    freerdp_client_OnChannelDisconnectedEventHandler(context, e);
}

static BOOL probe_pre_connect(freerdp *instance) {
    PubSub_SubscribeChannelConnected(instance->context->pubSub, on_channel_connected);
    PubSub_SubscribeChannelDisconnected(instance->context->pubSub, on_channel_disconnected);
    return TRUE;
}
/* gdi_ResetGraphics resizes the client desktop through update->DesktopResize. */
static BOOL probe_desktop_resize(rdpContext *context) {
    rdpSettings *s = context->settings;
    g_desktopResizes++;
    return gdi_resize(context->gdi, freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
                      freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight));
}
static BOOL probe_post_connect(freerdp *instance) {
    if (!gdi_init(instance, PIXEL_FORMAT_BGRX32)) return FALSE;
    instance->context->update->DesktopResize = probe_desktop_resize;
    return TRUE;
}
static void probe_post_disconnect(freerdp *instance) { gdi_free(instance); }

static BOOL probe_client_new(freerdp *instance, rdpContext *context) {
    (void)context;
    instance->PreConnect     = probe_pre_connect;
    instance->PostConnect    = probe_post_connect;
    instance->PostDisconnect = probe_post_disconnect;
    return TRUE;
}

static bool send_layout(const DISPLAY_CONTROL_MONITOR_LAYOUT *m, UINT32 n) {
    if (!g_disp || !g_disp->SendMonitorLayout) return false;
    DISPLAY_CONTROL_MONITOR_LAYOUT copy[4];
    memcpy(copy, m, n * sizeof(*m));
    return g_disp->SendMonitorLayout(g_disp, n, copy) == CHANNEL_RC_OK;
}

static int fail(const char *what) { printf("FAIL: %s\n", what); return 1; }
/* A dropped connection, with the reason the server gave (Set Error Info), if any. */
static int fail_dropped(rdpContext *ctx, const char *what) {
    printf("FAIL: %s (error info 0x%08x)\n", what, (unsigned)freerdp_error_info(ctx->instance));
    return 1;
}

/* Decoding without an error is not yet a picture: a desktop is neither one flat
 * colour nor black. Sample the client's framebuffer. */
static int check_picture(rdpContext *ctx) {
    rdpGdi *gdi = ctx->gdi;
    if (!gdi || !gdi->primary_buffer || gdi->width <= 0 || gdi->height <= 0)
        return fail("no client framebuffer");
    uint64_t lit = 0, total = 0, sumR = 0, sumG = 0, sumB = 0;
    uint32_t first = 0;
    bool varied = false;
    const UINT32 bpp = FreeRDPGetBytesPerPixel(gdi->dstFormat);
    for (INT32 y = 0; y < gdi->height; y += 8) {
        const BYTE *row = gdi->primary_buffer + (size_t)y * gdi->stride;
        for (INT32 x = 0; x < gdi->width; x += 8) {
            uint32_t px = 0;
            memcpy(&px, row + (size_t)x * bpp, bpp < 4 ? bpp : 4);
            px &= 0x00FFFFFFu;
            if (total++ == 0) first = px;
            else if (px != first) varied = true;
            if (px) lit++;
            sumR += (px >> 16) & 0xFF; sumG += (px >> 8) & 0xFF; sumB += px & 0xFF;
        }
    }
    printf("  picture: %ux%u, %llu%% of sampled pixels lit, %s\n", (unsigned)gdi->width,
           (unsigned)gdi->height, (unsigned long long)(total ? lit * 100 / total : 0),
           varied ? "varied" : "one flat colour");
    /* RDP_PROBE_DUMP=file.ppm: the picture at quarter size, to look at. */
    const char *dump = getenv("RDP_PROBE_DUMP");
    FILE *f = dump ? fopen(dump, "wb") : NULL;
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", (gdi->width + 3) / 4, (gdi->height + 3) / 4);
        for (INT32 y = 0; y < gdi->height; y += 4) {
            const BYTE *row = gdi->primary_buffer + (size_t)y * gdi->stride;
            for (INT32 x = 0; x < gdi->width; x += 4) {
                const BYTE *q = row + (size_t)x * bpp;
                const BYTE rgb[3] = { q[2], q[1], q[0] };
                fwrite(rgb, 1, 3, f);
            }
        }
        fclose(f);
    }
    if (total)
        printf("  mean colour: R %.1f G %.1f B %.1f\n", (double)sumR / (double)total,
               (double)sumG / (double)total, (double)sumB / (double)total);
    return (!varied || lit == 0) ? fail("decoded picture is blank") : 0;
}


int main(int argc, char **argv) {
    UINT32 expectMonitors = 2;
    int sep = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--expect-monitors") == 0 && i + 1 < argc) expectMonitors = (UINT32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--slow-ms") == 0 && i + 1 < argc) g_slowMs = (UINT32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--stall-ms") == 0 && i + 1 < argc) g_stallMs = (UINT32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) g_holdMs = (UINT32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--hold-until") == 0 && i + 1 < argc) g_holdUntil = argv[++i];
        else if (strcmp(argv[i], "--reconnect") == 0) g_reconnect = true;
        else if (strcmp(argv[i], "--quick") == 0) g_quick = true;
        else if (strcmp(argv[i], "--expect-netchar") == 0) g_expectNetchar = true;
        else if (strcmp(argv[i], "--expect-heartbeat") == 0) g_expectHeartbeat = true;
        else if (strcmp(argv[i], "--no-h264") == 0) g_noH264 = true;
        else if (strcmp(argv[i], "--expect-avc444") == 0) g_expectAvc444 = g_picture = true;
        else if (strcmp(argv[i], "--picture") == 0) g_picture = true;
        else if (strcmp(argv[i], "--legacy") == 0) g_legacy = true;
        else if (strcmp(argv[i], "--legacy-resize") == 0) g_legacy = g_legacyResize = true;
        else if (strcmp(argv[i], "--rel-mouse") == 0) g_relMouse = true;
        else if (strcmp(argv[i], "--") == 0) { sep = i; break; }
    }
    if (sep < 0) { fprintf(stderr, "usage: %s [--expect-monitors N] [--hold-ms N [--hold-until FILE]] -- <client args>\n", argv[0]); return 2; }

    RDP_CLIENT_ENTRY_POINTS ep = { 0 };
    ep.Version = RDP_CLIENT_INTERFACE_VERSION;
    ep.Size = sizeof(ep);
    ep.ContextSize = sizeof(ProbeContext);
    ep.ClientNew = probe_client_new;
    rdpContext *ctx = freerdp_client_context_new(&ep);
    if (!ctx) return fail("context");

    char **cargv = &argv[sep];          /* cargv[0] = "--" stands in for argv[0] */
    int cargc = argc - sep;
    if (freerdp_client_settings_parse_command_line(ctx->settings, cargc, cargv, FALSE) < 0)
        return fail("client arguments");
    rdpSettings *s = ctx->settings;
    freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, g_legacy ? FALSE : TRUE);
    freerdp_settings_set_bool(s, FreeRDP_GfxH264, g_noH264 ? FALSE : TRUE);
    if (g_noH264) {
        freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, FALSE);
        freerdp_settings_set_bool(s, FreeRDP_GfxAVC444v2, FALSE);
        freerdp_settings_set_bool(s, FreeRDP_GfxProgressive, TRUE);
    }
    if (g_relMouse) freerdp_settings_set_bool(s, FreeRDP_HasRelativeMouseEvent, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_SupportDisplayControl, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DynamicResolutionUpdate, TRUE);

    if (ctx->autodetect) {
        o_netchar = ctx->autodetect->NetworkCharacteristicsResult;
        ctx->autodetect->NetworkCharacteristicsResult = w_netchar;
    }
    if (ctx->instance->heartbeat) ctx->instance->heartbeat->ServerHeartbeat = w_heartbeat;
    if (!freerdp_connect(ctx->instance)) return fail("connect");
    printf("connected\n");

    static const DISPLAY_CONTROL_MONITOR_LAYOUT one[] = {
        { DISPLAY_CONTROL_MONITOR_PRIMARY, 0, 0, 1600, 900, 0, 0, 0, 100, 100 },
    };
    static const DISPLAY_CONTROL_MONITOR_LAYOUT hidpi[] = {
        { DISPLAY_CONTROL_MONITOR_PRIMARY, 0, 0, 2560, 1600, 0, 0, 0, 200, 100 },
    };
    static const DISPLAY_CONTROL_MONITOR_LAYOUT two[] = {
        { DISPLAY_CONTROL_MONITOR_PRIMARY, 0, 0, 1280, 720, 0, 0, 0, 100, 100 },
        { 0, 1280, 0, 1024, 768, 0, 0, 0, 100, 100 },
    };

    int rc = 0, step = 0;
    if (g_legacy) {
        /* No GFX, no DISP: just let the picture arrive for a while. */
        printf("legacy client: %u bpp, RemoteFX %s\n",
               (unsigned)freerdp_settings_get_uint32(s, FreeRDP_ColorDepth),
               freerdp_settings_get_bool(s, FreeRDP_RemoteFxCodec) ? "yes" : "no");
        for (uint64_t end = GetTickCount64() + 5000; rc == 0 && GetTickCount64() < end;) {
            HANDLE h[MAXIMUM_WAIT_OBJECTS];
            DWORD n = freerdp_get_event_handles(ctx, h, ARRAYSIZE(h));
            if (n == 0) { rc = fail("event handles"); break; }
            WaitForMultipleObjects(n, h, FALSE, 100);
            if (!freerdp_check_event_handles(ctx)) { rc = fail_dropped(ctx, "connection dropped"); break; }
        }
        if (rc == 0) rc = check_picture(ctx);
        if (rc == 0 && g_legacyResize) {
            static const DISPLAY_CONTROL_MONITOR_LAYOUT big[] = {
                { DISPLAY_CONTROL_MONITOR_PRIMARY, 0, 0, 1600, 900, 0, 0, 0, 100, 100 },
            };
            printf("legacy resize: request 1600x900\n");
            if (!send_layout(big, 1)) rc = fail("send layout (no display-control channel)");
            /* Resized, then 3 s for the new picture to arrive. */
            uint64_t start = GetTickCount64(), resizedAt = 0;
            while (rc == 0) {
                HANDLE h[MAXIMUM_WAIT_OBJECTS];
                DWORD n = freerdp_get_event_handles(ctx, h, ARRAYSIZE(h));
                if (n == 0) { rc = fail("event handles"); break; }
                WaitForMultipleObjects(n, h, FALSE, 100);
                if (!freerdp_check_event_handles(ctx)) { rc = fail_dropped(ctx, "connection dropped"); break; }
                uint64_t now = GetTickCount64();
                if (!resizedAt && g_desktopResizes > 0 && ctx->gdi->width == 1600 && ctx->gdi->height == 900)
                    resizedAt = now;
                if (resizedAt && now - resizedAt > 3000) break;
                if (!resizedAt && now - start > 12000) { rc = fail("desktop not resized to 1600x900"); break; }
            }
            /* gdi_resize clears the framebuffer, so a picture here was drawn after it. */
            if (rc == 0) rc = check_picture(ctx);
        }
        step = 4;
    }
    uint64_t t0 = GetTickCount64(), stepT = t0, cmdsAtStep = 0;
    while (!freerdp_shall_disconnect_context(ctx) && step < 4) {
        HANDLE h[MAXIMUM_WAIT_OBJECTS];
        DWORD n = freerdp_get_event_handles(ctx, h, ARRAYSIZE(h));
        if (n == 0) { rc = fail("event handles"); break; }
        WaitForMultipleObjects(n, h, FALSE, 100);
        if (!freerdp_check_event_handles(ctx)) { rc = fail_dropped(ctx, "connection dropped"); break; }
        uint64_t now = GetTickCount64();
        if (step == 0) {
            if (g_resets >= 1 && g_caps && now - stepT > 2000) {
                printf("step 1: initial output %ux%u, %d surface(s), %llu frame(s)\n",
                       g_w, g_h, g_creates, (unsigned long long)g_cmds);
                if (g_relMouse) {
                    if (!freerdp_settings_get_bool(ctx->settings, FreeRDP_HasRelativeMouseEvent)) {
                        rc = fail("server does not offer relative mouse input"); break;
                    }
                    if (!freerdp_input_send_rel_mouse_event(ctx->input, PTR_FLAGS_MOVE, 3, 2) ||
                        !freerdp_input_send_rel_mouse_event(ctx->input, PTR_FLAGS_MOVE, -3, -2)) {
                        rc = fail("send relative mouse event"); break;
                    }
                    printf("  relative mouse: offered by the server, 2 moves sent\n");
                }
                if (g_quick) { step = 4; continue; }
                printf("step 2: request 1600x900\n");
                if (!send_layout(one, 1)) { rc = fail("send layout"); break; }
                step = 1; stepT = now; cmdsAtStep = g_cmds;
            } else if (now - t0 > 15000) {
                rc = fail(g_resets ? "no DISP caps from server" : "no ResetGraphics from server");
                break;
            }
        } else if (step == 1) {
            if (g_resets >= 2 && g_w == 1600 && g_h == 900 && now - stepT > 2500) {
                printf("  resized: %llu frame(s) since\n", (unsigned long long)(g_cmds - cmdsAtStep));
                printf("step 3: request two monitors 1280x720 + 1024x768\n");
                if (!send_layout(two, 2)) { rc = fail("send layout"); break; }
                step = 2; stepT = now; cmdsAtStep = g_cmds;
            } else if (now - stepT > 12000) { rc = fail("resize to 1600x900 not applied"); break; }
        } else if (step == 2) {
            if (g_resets >= 3 && now - stepT > 2500) {
                printf("  now %ux%u with %u monitor(s): %llu frame(s) since\n", g_w, g_h, g_mons,
                       (unsigned long long)(g_cmds - cmdsAtStep));
                if (g_mons != expectMonitors) { rc = fail("unexpected monitor count"); break; }
                printf("step 4: request 2560x1600 at 200%% scale\n");
                if (!send_layout(hidpi, 1)) { rc = fail("send layout"); break; }
                step = 3; stepT = now; cmdsAtStep = g_cmds;
            } else if (now - stepT > 15000) { rc = fail("two-monitor layout not applied"); break; }
        } else if (step == 3) {
            if (g_resets >= 4 && g_w == 2560 && g_h == 1600 && now - stepT > 2500) {
                printf("  scaled: %llu frame(s) since\n", (unsigned long long)(g_cmds - cmdsAtStep));
                step = 4;
            } else if (now - stepT > 15000) { rc = fail("2560x1600 layout not applied"); break; }
        }
    }
    if (step < 4 && rc == 0) rc = fail("disconnected early");
    if (rc == 0 && g_noH264) {
        printf("  codecs: %llu progressive, %llu H.264, %llu decode error(s)\n",
               (unsigned long long)g_progCmds, (unsigned long long)g_avcCmds,
               (unsigned long long)g_cmdErrors);
        if (g_avcCmds) rc = fail("H.264 frames sent to a client without H.264");
        else if (!g_progCmds) rc = fail("no progressive frames");
        else if (g_cmdErrors) rc = fail("frames that did not decode");
        if (rc == 0) rc = check_picture(ctx);
    }
    if (rc == 0 && g_expectAvc444) {
        printf("  codecs: %llu AVC444 of %llu H.264 frame(s), %llu decode error(s)\n",
               (unsigned long long)g_avc444Cmds, (unsigned long long)g_avcCmds,
               (unsigned long long)g_cmdErrors);
        if (!g_avc444Cmds) rc = fail("no AVC444 frames");
        else if (g_avc444Cmds != g_avcCmds) rc = fail("AVC420 frames mixed in with AVC444");
        else if (g_cmdErrors) rc = fail("frames that did not decode");
    }
    if (rc == 0 && g_picture && !g_noH264 && !g_legacy) rc = check_picture(ctx);
    if (rc == 0 && g_expectHeartbeat && g_heartbeats < 3)
        rc = fail("fewer than 3 heartbeats from server");
    if (rc == 0 && g_expectNetchar && g_netchars == 0)
        rc = fail("no network characteristics result from server");

    /* Auto-reconnect (MS-RDPBCGR 5.5): freerdp_reconnect() closes the transport
     * without a Disconnect Provider Ultimatum — to the server, a lost connection
     * — and connects again; the Client Info PDU then carries the cookie. */
    if (g_reconnect && rc == 0) {
        const ARC_SC_PRIVATE_PACKET *arc = (const ARC_SC_PRIVATE_PACKET *)
            freerdp_settings_get_pointer(s, FreeRDP_ServerAutoReconnectCookie);
        if (!arc || arc->cbLen != 28) {
            rc = fail("no auto-reconnect cookie from server");
        } else {
            printf("step 5: drop the connection, reconnect with the cookie (logon id %u)\n",
                   arc->logonId);
            int resets0 = g_resets;
            uint64_t cmds0 = g_cmds, t5 = GetTickCount64();
            if (!freerdp_reconnect(ctx->instance)) {
                rc = fail("reconnect");
            } else {
                while (rc == 0 && g_resets == resets0) {
                    HANDLE h[MAXIMUM_WAIT_OBJECTS];
                    DWORD n = freerdp_get_event_handles(ctx, h, ARRAYSIZE(h));
                    if (n == 0) { rc = fail("event handles"); break; }
                    WaitForMultipleObjects(n, h, FALSE, 100);
                    if (!freerdp_check_event_handles(ctx)) { rc = fail_dropped(ctx, "connection dropped after reconnect"); break; }
                    if (GetTickCount64() - t5 > 15000) { rc = fail("no ResetGraphics after reconnect"); break; }
                }
                if (rc == 0)
                    printf("  reconnected: %ux%u, %llu frame(s) since\n", g_w, g_h,
                           (unsigned long long)(g_cmds - cmds0));
            }
        }
    }
    for (uint64_t end = GetTickCount64() + g_holdMs; rc == 0 && GetTickCount64() < end &&
         !freerdp_shall_disconnect_context(ctx);) {
        if (g_holdUntil && access(g_holdUntil, F_OK) == 0) break;
        HANDLE h[MAXIMUM_WAIT_OBJECTS];
        DWORD n = freerdp_get_event_handles(ctx, h, ARRAYSIZE(h));
        if (n == 0) { rc = fail("event handles"); break; }
        WaitForMultipleObjects(n, h, FALSE, 100);
        if (!freerdp_check_event_handles(ctx)) { rc = fail_dropped(ctx, "connection dropped while holding"); break; }
    }
    freerdp_disconnect(ctx->instance);
    freerdp_client_context_free(ctx);
    printf("%s (resets=%d surfaces=%d maps=%d frames=%llu)\n", rc ? "RESULT: FAIL" : "RESULT: PASS",
           g_resets, g_creates, g_maps, (unsigned long long)g_cmds);
    return rc;
}
