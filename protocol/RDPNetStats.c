#include "protocol/RDPNetStats.h"
#include <string.h>

void rdp_rtt_init(RDPRttStats *st) { memset(st, 0, sizeof(*st)); }

bool rdp_rtt_next_request(RDPRttStats *st, uint64_t nowMs, uint16_t *seq) {
    if (st->pending) {
        if (nowMs - st->sentMs < RDP_RTT_TIMEOUT_MS) return false;
        st->pending = false;         /* never answered; its late response is ignored */
        st->lost++;
    } else if (st->everSent && nowMs - st->sentMs < RDP_RTT_INTERVAL_MS) {
        return false;
    }
    st->seq++;
    st->pending = true;
    st->everSent = true;
    st->sentMs = nowMs;
    if (seq) *seq = st->seq;
    return true;
}

bool rdp_rtt_on_response(RDPRttStats *st, uint16_t seq, uint64_t nowMs, bool *report) {
    if (report) *report = false;
    if (!st->pending || seq != st->seq) return false;
    st->pending = false;
    uint64_t rtt = nowMs >= st->sentMs ? nowMs - st->sentMs : 0;
    st->ring[st->head] = rtt > UINT32_MAX ? UINT32_MAX : (uint32_t)rtt;
    st->head = (st->head + 1) % RDP_RTT_RING;
    if (st->count < RDP_RTT_RING) st->count++;
    st->samples++;
    st->sinceReport++;
    /* The first result goes out early so the client has something to show. */
    if (st->samples == 2 || st->sinceReport >= RDP_RTT_REPORT_EVERY) {
        st->sinceReport = 0;
        if (report) *report = true;
    }
    return true;
}

uint32_t rdp_rtt_base(const RDPRttStats *st) {
    if (st->count == 0) return 0;
    uint32_t min = UINT32_MAX;
    for (uint32_t i = 0; i < st->count; i++)
        if (st->ring[i] < min) min = st->ring[i];
    return min ? min : 1;
}

uint32_t rdp_rtt_average(const RDPRttStats *st) {
    if (st->count == 0) return 0;
    uint32_t n = st->count < RDP_RTT_AVG_SAMPLES ? st->count : RDP_RTT_AVG_SAMPLES;
    uint64_t sum = 0;
    for (uint32_t i = 1; i <= n; i++)
        sum += st->ring[(st->head + RDP_RTT_RING - i) % RDP_RTT_RING];
    uint32_t avg = (uint32_t)((sum + n / 2) / n);
    return avg ? avg : 1;
}

void rdp_bw_init(RDPBwStats *st) { memset(st, 0, sizeof(*st)); }

bool rdp_bw_begin(RDPBwStats *st, uint64_t nowMs, uint32_t frameBytes, uint16_t *seq) {
    if (frameBytes < RDP_BW_MIN_FRAME_BYTES) return false;
    if (st->pending) {
        if (nowMs - st->startMs < RDP_BW_TIMEOUT_MS) return false;
        st->pending = false;         /* the client never answered */
        st->discarded++;
    } else if (st->everStarted && nowMs - st->startMs < RDP_BW_INTERVAL_MS) {
        return false;
    }
    st->seq++;
    st->pending = true;
    st->everStarted = true;
    st->startMs = nowMs;
    if (seq) *seq = st->seq;
    return true;
}

bool rdp_bw_on_result(RDPBwStats *st, uint16_t seq, uint32_t timeDeltaMs, uint32_t byteCount) {
    if (!st->pending || seq != st->seq) return false;
    st->pending = false;
    /* Less than the frame that was bracketed: the client missed part of it. */
    if (byteCount < RDP_BW_MIN_FRAME_BYTES) { st->discarded++; return false; }
    if (timeDeltaMs == 0) timeDeltaMs = 1;   /* arrived within one clock step */
    uint64_t kbps = (uint64_t)byteCount * 8u / timeDeltaMs;   /* bits per ms */
    st->ring[st->head] = kbps > UINT32_MAX ? UINT32_MAX : (uint32_t)kbps;
    st->head = (st->head + 1) % RDP_BW_RING;
    if (st->count < RDP_BW_RING) st->count++;
    st->samples++;
    return true;
}

uint32_t rdp_bw_estimate(const RDPBwStats *st) {
    if (st->count == 0) return 0;
    uint32_t v[RDP_BW_RING];
    for (uint32_t i = 0; i < st->count; i++) v[i] = st->ring[i];
    for (uint32_t i = 1; i < st->count; i++)          /* insertion sort, <= 8 */
        for (uint32_t j = i; j > 0 && v[j - 1] > v[j]; j--) {
            uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t;
        }
    uint32_t mid = st->count / 2;
    uint32_t med = (st->count % 2) ? v[mid] : (uint32_t)(((uint64_t)v[mid - 1] + v[mid]) / 2);
    return med ? med : 1;
}
