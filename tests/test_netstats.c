/* protocol/RDPNetStats.c: RTT request pacing and base / average RTT. */
#include "protocol/RDPNetStats.h"
#include <stdio.h>

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { g_fail++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

/* One request/response exchange taking `rtt` ms, starting at *now. */
static bool exchange(RDPRttStats *st, uint64_t *now, uint32_t rtt, bool *report) {
    uint16_t seq = 0;
    if (!rdp_rtt_next_request(st, *now, &seq)) return false;
    *now += rtt;
    bool ok = rdp_rtt_on_response(st, seq, *now, report);
    *now += RDP_RTT_INTERVAL_MS;
    return ok;
}

static void test_pacing(void) {
    RDPRttStats st;
    rdp_rtt_init(&st);
    uint16_t seq = 0, seq2 = 0;
    CHECK(rdp_rtt_base(&st) == 0 && rdp_rtt_average(&st) == 0);
    CHECK(rdp_rtt_next_request(&st, 1000, &seq));          /* first one at once */
    CHECK(!rdp_rtt_next_request(&st, 1500, &seq2));        /* still pending */
    bool report = true;
    CHECK(rdp_rtt_on_response(&st, seq, 1040, &report));
    CHECK(!report);
    CHECK(rdp_rtt_base(&st) == 40 && rdp_rtt_average(&st) == 40);
    CHECK(!rdp_rtt_next_request(&st, 1900, &seq2));        /* under a second since */
    CHECK(rdp_rtt_next_request(&st, 2000, &seq2));
    CHECK(seq2 != seq);
}

static void test_stale_and_lost(void) {
    RDPRttStats st;
    rdp_rtt_init(&st);
    uint16_t a = 0, b = 0;
    bool report;
    /* The connect-time response (0x23) and anything unasked for is ignored. */
    CHECK(!rdp_rtt_on_response(&st, 0x23, 10, &report));
    CHECK(rdp_rtt_next_request(&st, 100, &a));
    CHECK(!rdp_rtt_on_response(&st, (uint16_t)(a + 1), 120, &report));
    /* No answer: nothing new until the timeout, then a new request. */
    CHECK(!rdp_rtt_next_request(&st, 100 + RDP_RTT_TIMEOUT_MS - 1, &b));
    CHECK(rdp_rtt_next_request(&st, 100 + RDP_RTT_TIMEOUT_MS, &b));
    CHECK(st.lost == 1);
    /* The old answer finally arrives: not a sample. */
    CHECK(!rdp_rtt_on_response(&st, a, 100 + RDP_RTT_TIMEOUT_MS + 5, &report));
    CHECK(rdp_rtt_base(&st) == 0);
    CHECK(rdp_rtt_on_response(&st, b, 100 + RDP_RTT_TIMEOUT_MS + 30, &report));
    CHECK(rdp_rtt_base(&st) == 30);
    /* A duplicate of an answered request is ignored too. */
    CHECK(!rdp_rtt_on_response(&st, b, 100 + RDP_RTT_TIMEOUT_MS + 31, &report));
    CHECK(st.samples == 1);
}

static void test_base_average_report(void) {
    RDPRttStats st;
    rdp_rtt_init(&st);
    uint64_t now = 0;
    bool report;
    int reports = 0, firstReportAt = 0;
    for (int i = 1; i <= 12; i++) {
        CHECK(exchange(&st, &now, i == 3 ? 20 : 50, &report));
        if (report) { reports++; if (!firstReportAt) firstReportAt = i; }
    }
    CHECK(firstReportAt == 2);              /* early first result */
    CHECK(reports == 3);                    /* at 2, 7, 12 */
    CHECK(rdp_rtt_base(&st) == 20);         /* the minimum is remembered */
    CHECK(rdp_rtt_average(&st) == 50);      /* the latest 8 are all 50 */

    /* The path gets slower: the average follows, the base stays until the fast
     * sample has left the ring, then follows too. */
    for (int i = 0; i < RDP_RTT_AVG_SAMPLES; i++) CHECK(exchange(&st, &now, 200, &report));
    CHECK(rdp_rtt_average(&st) == 200);
    CHECK(rdp_rtt_base(&st) == 20);
    for (int i = 0; i < RDP_RTT_RING; i++) CHECK(exchange(&st, &now, 200, &report));
    CHECK(rdp_rtt_base(&st) == 200);

    /* Loopback: 0 ms round trips report as 1, never 0 ("no measurement"). */
    rdp_rtt_init(&st);
    CHECK(exchange(&st, &now, 0, &report));
    CHECK(rdp_rtt_base(&st) == 1 && rdp_rtt_average(&st) == 1);
}

static void test_bandwidth(void) {
    RDPBwStats st;
    rdp_bw_init(&st);
    uint16_t seq = 0, seq2 = 0;
    CHECK(rdp_bw_estimate(&st) == 0);
    /* Small frames are never bracketed; a big one is, at once. */
    CHECK(!rdp_bw_begin(&st, 1000, RDP_BW_MIN_FRAME_BYTES - 1, &seq));
    CHECK(rdp_bw_begin(&st, 1000, 100000, &seq));
    CHECK(!rdp_bw_begin(&st, 1010, 100000, &seq2));            /* one at a time */
    /* 100 000 bytes in 80 ms = 10 Mbit/s. */
    CHECK(!rdp_bw_on_result(&st, (uint16_t)(seq + 1), 80, 100000));   /* not ours */
    CHECK(rdp_bw_on_result(&st, seq, 80, 100000));
    CHECK(rdp_bw_estimate(&st) == 10000);
    CHECK(!rdp_bw_on_result(&st, seq, 80, 100000));            /* duplicate */
    /* Not again until the interval has passed. */
    CHECK(!rdp_bw_begin(&st, 1000 + RDP_BW_INTERVAL_MS - 1, 100000, &seq));
    CHECK(rdp_bw_begin(&st, 1000 + RDP_BW_INTERVAL_MS, 100000, &seq));
    /* The client saw too little: discarded, the estimate stands. */
    CHECK(!rdp_bw_on_result(&st, seq, 5, 1000));
    CHECK(rdp_bw_estimate(&st) == 10000 && st.discarded == 1);

    /* No answer: given up after the timeout; the late answer is ignored. */
    uint64_t t = 100000;
    CHECK(rdp_bw_begin(&st, t, 100000, &seq));
    CHECK(!rdp_bw_begin(&st, t + RDP_BW_TIMEOUT_MS - 1, 100000, &seq2));
    CHECK(rdp_bw_begin(&st, t + RDP_BW_TIMEOUT_MS, 100000, &seq2));
    CHECK(!rdp_bw_on_result(&st, seq, 80, 100000));
    CHECK(rdp_bw_on_result(&st, seq2, 40, 100000));            /* 20 Mbit/s */
    CHECK(rdp_bw_estimate(&st) == 15000);                      /* median of 10 and 20 */

    /* The median shrugs off one wild result (0 ms = one clock step). */
    rdp_bw_init(&st);
    t = 0;
    uint32_t deltas[] = { 80, 0, 82, 78, 80 };
    for (unsigned i = 0; i < 5; i++) {
        CHECK(rdp_bw_begin(&st, t, 100000, &seq));
        CHECK(rdp_bw_on_result(&st, seq, deltas[i], 100000));
        t += RDP_BW_INTERVAL_MS;
    }
    CHECK(rdp_bw_estimate(&st) == 10000);
    /* Old results leave the ring: a slower link shows after 8 measurements. */
    for (unsigned i = 0; i < RDP_BW_RING; i++) {
        CHECK(rdp_bw_begin(&st, t, 100000, &seq));
        CHECK(rdp_bw_on_result(&st, seq, 800, 100000));
        t += RDP_BW_INTERVAL_MS;
    }
    CHECK(rdp_bw_estimate(&st) == 1000);
}

int main(void) {
    test_bandwidth();
    test_pacing();
    test_stale_and_lost();
    test_base_average_report();
    if (g_fail) { printf("test_netstats: %d FAILED\n", g_fail); return 1; }
    printf("test_netstats: all passed\n");
    return 0;
}
