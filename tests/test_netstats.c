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

int main(void) {
    test_pacing();
    test_stale_and_lost();
    test_base_average_report();
    if (g_fail) { printf("test_netstats: %d FAILED\n", g_fail); return 1; }
    printf("test_netstats: all passed\n");
    return 0;
}
