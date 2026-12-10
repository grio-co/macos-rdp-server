/* protocol/RDPReconnect.c: auto-reconnect cookie store (MS-RDPBCGR 5.5). */
#include "protocol/RDPReconnect.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { g_fail++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const uint8_t kZeroRandom[32] = {0};

/* RFC 2202 HMAC-MD5 test case 2 (key "Jefe"), padded to the 16-byte key the
 * cookie uses: HMAC pads short keys with zeros, so the digest is the same. */
static void test_hmac_vector(void) {
    uint8_t key[RDP_ARC_RANDOM_LEN] = { 'J', 'e', 'f', 'e' };
    static const uint8_t want[16] = { 0x75, 0x0c, 0x78, 0x3e, 0x6a, 0xb0, 0xb5, 0x03,
                                      0xea, 0xa8, 0x6e, 0x31, 0x0a, 0x5d, 0xb7, 0x38 };
    uint8_t got[RDP_ARC_VERIFIER_LEN];
    const char *msg = "what do ya want for nothing?";
    rdp_reconnect_compute_verifier(key, (const uint8_t *)msg, strlen(msg), got);
    CHECK(memcmp(got, want, sizeof(want)) == 0);
}

static void verifier_for(const uint8_t random[RDP_ARC_RANDOM_LEN], uint8_t out[16]) {
    rdp_reconnect_compute_verifier(random, kZeroRandom, sizeof(kZeroRandom), out);
}

static void test_issue_verify_once(void) {
    RDPReconnectStore st;
    rdp_reconnect_init(&st);
    uint32_t id = 0;
    uint8_t rnd[RDP_ARC_RANDOM_LEN], v[16];
    char user[64] = "x";
    CHECK(rdp_reconnect_issue(&st, "grio", &id, rnd));
    CHECK(id != 0);
    verifier_for(rnd, v);

    /* Wrong logon id, wrong verifier, wrong client random: all refused, and
     * none of them burns the cookie. */
    CHECK(!rdp_reconnect_verify(&st, id + 1, v, kZeroRandom, 32, 1.0, user, sizeof(user)));
    CHECK(user[0] == '\0');
    uint8_t bad[16];
    memcpy(bad, v, 16);
    bad[15] ^= 1;
    CHECK(!rdp_reconnect_verify(&st, id, bad, kZeroRandom, 32, 1.0, user, sizeof(user)));
    uint8_t otherRandom[32] = { 1 };
    CHECK(!rdp_reconnect_verify(&st, id, v, otherRandom, 32, 1.0, user, sizeof(user)));
    CHECK(!rdp_reconnect_verify(&st, id, NULL, kZeroRandom, 32, 1.0, user, sizeof(user)));

    CHECK(rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 1.0, user, sizeof(user)));
    CHECK(strcmp(user, "grio") == 0);
    /* One use only. */
    CHECK(!rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 1.0, user, sizeof(user)));
}

static void test_deadline(void) {
    RDPReconnectStore st;
    rdp_reconnect_init(&st);
    uint32_t id = 0;
    uint8_t rnd[RDP_ARC_RANDOM_LEN], v[16];
    char user[64];

    /* No deadline while the session is live: any `now` is fine. */
    CHECK(rdp_reconnect_issue(&st, "grio", &id, rnd));
    verifier_for(rnd, v);
    CHECK(rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 1e9, user, sizeof(user)));

    /* Dropped at t=100 with 60 s of grace: good at 160, gone at 160.5 — and gone
     * for good, even if the clock is asked about an earlier time afterwards. */
    CHECK(rdp_reconnect_issue(&st, "grio", &id, rnd));
    verifier_for(rnd, v);
    rdp_reconnect_set_deadline(&st, id + 7, 1.0);          /* not this cookie: ignored */
    rdp_reconnect_set_deadline(&st, id, 160.0);
    CHECK(!rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 160.5, user, sizeof(user)));
    CHECK(!rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 120.0, user, sizeof(user)));

    CHECK(rdp_reconnect_issue(&st, "grio", &id, rnd));
    verifier_for(rnd, v);
    rdp_reconnect_set_deadline(&st, id, 160.0);
    CHECK(rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 160.0, user, sizeof(user)));
}

static void test_revoke_and_replace(void) {
    RDPReconnectStore st;
    rdp_reconnect_init(&st);
    uint32_t id1 = 0, id2 = 0;
    uint8_t r1[RDP_ARC_RANDOM_LEN], r2[RDP_ARC_RANDOM_LEN], v1[16], v2[16];
    char user[64];

    CHECK(rdp_reconnect_issue(&st, "alice", &id1, r1));
    verifier_for(r1, v1);
    rdp_reconnect_revoke(&st, id1 + 1);                     /* someone else's: ignored */
    rdp_reconnect_revoke(&st, id1);
    CHECK(!rdp_reconnect_verify(&st, id1, v1, kZeroRandom, 32, 1.0, user, sizeof(user)));

    /* A new issue replaces the old cookie; ids and random bits differ. */
    CHECK(rdp_reconnect_issue(&st, "alice", &id1, r1));
    CHECK(rdp_reconnect_issue(&st, "bob", &id2, r2));
    CHECK(id1 != id2);
    CHECK(memcmp(r1, r2, sizeof(r1)) != 0);
    verifier_for(r1, v1);
    verifier_for(r2, v2);
    CHECK(!rdp_reconnect_verify(&st, id1, v1, kZeroRandom, 32, 1.0, user, sizeof(user)));
    /* A late revoke from the replaced session must not take bob's cookie. */
    rdp_reconnect_revoke(&st, id1);
    CHECK(rdp_reconnect_verify(&st, id2, v2, kZeroRandom, 32, 1.0, user, sizeof(user)));
    CHECK(strcmp(user, "bob") == 0);

    CHECK(rdp_reconnect_issue(&st, "bob", &id2, r2));
    verifier_for(r2, v2);
    rdp_reconnect_revoke_all(&st);
    CHECK(!rdp_reconnect_verify(&st, id2, v2, kZeroRandom, 32, 1.0, user, sizeof(user)));
}

static void test_bad_input(void) {
    RDPReconnectStore st;
    rdp_reconnect_init(&st);
    uint32_t id = 0;
    uint8_t rnd[RDP_ARC_RANDOM_LEN], v[16] = {0};
    char longUser[RDP_ARC_USER_MAX + 8];
    memset(longUser, 'a', sizeof(longUser) - 1);
    longUser[sizeof(longUser) - 1] = '\0';
    CHECK(!rdp_reconnect_issue(&st, NULL, &id, rnd));
    CHECK(!rdp_reconnect_issue(&st, "", &id, rnd));
    CHECK(!rdp_reconnect_issue(&st, longUser, &id, rnd));
    /* Nothing issued: logon id 0 with an all-zero verifier must not match. */
    CHECK(!rdp_reconnect_verify(&st, 0, v, kZeroRandom, 32, 1.0, NULL, 0));

    /* A tiny user buffer is truncated, never overrun. */
    CHECK(rdp_reconnect_issue(&st, "a-long-user-name", &id, rnd));
    verifier_for(rnd, v);
    char small[4] = "zzz";
    CHECK(rdp_reconnect_verify(&st, id, v, kZeroRandom, 32, 1.0, small, sizeof(small)));
    CHECK(strcmp(small, "a-l") == 0);
}

static void test_grace_env(void) {
    unsetenv("RDP_RECONNECT_GRACE_SEC");
    CHECK(rdp_reconnect_grace_seconds() == 60);
    setenv("RDP_RECONNECT_GRACE_SEC", "0", 1);
    CHECK(rdp_reconnect_grace_seconds() == 0);
    setenv("RDP_RECONNECT_GRACE_SEC", "15", 1);
    CHECK(rdp_reconnect_grace_seconds() == 15);
    setenv("RDP_RECONNECT_GRACE_SEC", "999999", 1);
    CHECK(rdp_reconnect_grace_seconds() == 3600);
    setenv("RDP_RECONNECT_GRACE_SEC", "-5", 1);
    CHECK(rdp_reconnect_grace_seconds() == 60);
    setenv("RDP_RECONNECT_GRACE_SEC", "soon", 1);
    CHECK(rdp_reconnect_grace_seconds() == 60);
    unsetenv("RDP_RECONNECT_GRACE_SEC");
}

int main(void) {
    test_hmac_vector();
    test_issue_verify_once();
    test_deadline();
    test_revoke_and_replace();
    test_bad_input();
    test_grace_env();
    if (g_fail) { printf("test_reconnect: %d FAILED\n", g_fail); return 1; }
    printf("test_reconnect: all passed\n");
    return 0;
}
