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
