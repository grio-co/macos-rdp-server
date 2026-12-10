#pragma once
/* Round-trip-time and bandwidth measurement for Network Characteristics Detection
 * (MS-RDPBCGR 2.2.14, continuous auto-detect): when to send an RTT Measure
 * Request, what a response means, and the base / average RTT a Network
 * Characteristics Result reports to the client (mstsc draws its connection
 * quality indicator from it).
 *
 * Pure logic, no FreeRDP types, single-threaded (the peer run loop);
 * unit-tested in tests/test_netstats.c. Times are milliseconds from any
 * monotonic clock. */
#include <stdbool.h>
#include <stdint.h>

#define RDP_RTT_RING          32     /* samples kept: base RTT is their minimum */
#define RDP_RTT_AVG_SAMPLES   8      /* average RTT is the mean of the latest ones */
#define RDP_RTT_INTERVAL_MS   1000   /* one request per second */
#define RDP_RTT_TIMEOUT_MS    5000   /* an unanswered request is given up after this */
#define RDP_RTT_REPORT_EVERY  5      /* samples between results sent to the client */

typedef struct {
    uint32_t ring[RDP_RTT_RING];
    uint32_t count, head;
    bool     pending;        /* a request is awaiting its response */
    uint16_t seq;            /* sequence number of the latest request */
    uint64_t sentMs;
    bool     everSent;
    uint32_t sinceReport;
    uint64_t samples, lost;  /* lifetime */
} RDPRttStats;

void rdp_rtt_init(RDPRttStats *st);
/* true: send an RTT Measure Request now, with *seq. */
bool rdp_rtt_next_request(RDPRttStats *st, uint64_t nowMs, uint16_t *seq);
/* A response arrived. false: not the one awaited (late, duplicate, or the
 * connect-time measurement) — ignored. *report is set when it is time to send
 * the client a Network Characteristics Result. */
bool rdp_rtt_on_response(RDPRttStats *st, uint16_t seq, uint64_t nowMs, bool *report);
/* Lowest and recent-average RTT in ms, at least 1; 0 before the first sample. */
uint32_t rdp_rtt_base(const RDPRttStats *st);
uint32_t rdp_rtt_average(const RDPRttStats *st);

/* Bandwidth (MS-RDPBCGR 2.2.14.1.2 / 2.2.14.1.4, continuous): the server sends
 * Bandwidth Measure Start, some of its normal output, then Stop; the client
 * answers with how many bytes arrived in how many milliseconds between the two.
 *
 * A measurement only says something about the link when the bytes left the
 * server as one burst — otherwise it measures how fast the server produced
 * them. So only a large frame is bracketed, one at a time, a few seconds
 * apart, and the estimate is the median of the recent results (the client's
 * clock has millisecond steps, so a single one is rough on a fast link). */
#define RDP_BW_MIN_FRAME_BYTES  32768   /* smallest frame worth bracketing */
#define RDP_BW_INTERVAL_MS      3000
#define RDP_BW_TIMEOUT_MS       5000    /* no result: give the measurement up */
#define RDP_BW_RING             8

typedef struct {
    uint32_t ring[RDP_BW_RING];   /* kbit/s */
    uint32_t count, head;
    bool     pending;             /* Start sent, result not in yet */
    uint16_t seq;
    uint64_t startMs;
    bool     everStarted;
    uint64_t samples, discarded;  /* lifetime */
} RDPBwStats;

void rdp_bw_init(RDPBwStats *st);
/* About to send a frame of frameBytes: true = bracket it (send Start with *seq
 * first, Stop with the same *seq once the frame is on the wire). */
bool rdp_bw_begin(RDPBwStats *st, uint64_t nowMs, uint32_t frameBytes, uint16_t *seq);
/* The client's result. false: not the measurement awaited, or too few bytes to
 * mean anything — ignored. */
bool rdp_bw_on_result(RDPBwStats *st, uint16_t seq, uint32_t timeDeltaMs, uint32_t byteCount);
/* Estimated bandwidth in kbit/s; 0 before the first usable result. */
uint32_t rdp_bw_estimate(const RDPBwStats *st);
