#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

/*
 * Automatic reconnection (MS-RDPBCGR 5.5): the cookie side.
 *
 * After logon the server hands the client an ARC_SC_PRIVATE_PACKET (a logon id
 * and 16 random bytes) in a Save Session Info PDU. A client that loses its
 * connection reconnects and proves it holds those bytes by sending
 *     SecurityVerifier = HMAC_MD5(key = ArcRandomBits, data = ClientRandom)
 * in its Client Info PDU, so the user is logged on again without a prompt.
 * Under TLS / NLA the client random is 32 zero bytes (the TLS channel is what
 * protects the exchange).
 *
 * The daemon serves one desktop to one user at a time, so the store holds one
 * cookie. Its life:
 *   issue    when a session becomes active (replaces any earlier cookie)
 *   verify   on a new connection; a match consumes the cookie (one use; the
 *            new session is issued a fresh one)
 *   deadline set when the session's connection drops: the cookie then lives
 *            for the reconnect grace period only
 *   revoke   when the session ends any other way (the user disconnected, another
 *            user took over, idle timeout, server stop) or the grace runs out
 *
 * Pure C, no FreeRDP: unit-tested in tests/test_reconnect.c. All functions are
 * thread-safe.
 */

#define RDP_ARC_RANDOM_LEN   16
#define RDP_ARC_VERIFIER_LEN 16
#define RDP_ARC_USER_MAX     256

typedef struct {
    pthread_mutex_t lock;
    bool     valid;
    uint32_t logonId;
    uint8_t  random[RDP_ARC_RANDOM_LEN];
    char     user[RDP_ARC_USER_MAX];
    double   deadline;      /* monotonic seconds; 0 = no deadline (session is live) */
    uint32_t nextLogonId;
} RDPReconnectStore;

void rdp_reconnect_init(RDPReconnectStore *st);

/* New cookie for `user`, replacing any existing one. Returns false (and issues
 * nothing) for an empty or over-long user name. */
bool rdp_reconnect_issue(RDPReconnectStore *st, const char *user,
                         uint32_t *logonId, uint8_t random[RDP_ARC_RANDOM_LEN]);

/* The cookie's session lost its connection: accept the cookie until `deadline`
 * (monotonic seconds). No-op unless `logonId` is the current cookie. */
void rdp_reconnect_set_deadline(RDPReconnectStore *st, uint32_t logonId, double deadline);

/* Drop the cookie if `logonId` is the current one. */
void rdp_reconnect_revoke(RDPReconnectStore *st, uint32_t logonId);
/* Drop whatever cookie there is. */
void rdp_reconnect_revoke_all(RDPReconnectStore *st);

/* Check a client's ARC_CS_PRIVATE_PACKET. `clientRandom` is the 32-byte client
 * random of THIS connection (all zero under TLS / NLA). On a match the cookie
 * is consumed, the user it was issued to is copied to `userOut` (userCap bytes,
 * always NUL-terminated) and true is returned. `now` is monotonic seconds. */
bool rdp_reconnect_verify(RDPReconnectStore *st, uint32_t logonId,
                          const uint8_t verifier[RDP_ARC_VERIFIER_LEN],
                          const uint8_t *clientRandom, size_t clientRandomLen,
                          double now, char *userOut, size_t userCap);

/* SecurityVerifier for a cookie; exposed for the tests. */
void rdp_reconnect_compute_verifier(const uint8_t random[RDP_ARC_RANDOM_LEN],
                                    const uint8_t *clientRandom, size_t clientRandomLen,
                                    uint8_t out[RDP_ARC_VERIFIER_LEN]);

/* Monotonic clock in seconds, the time base of `deadline` and `now`. */
double rdp_reconnect_now(void);

/* RDP_RECONNECT_GRACE_SEC: how long a dropped session is kept for its client
 * to come back. Default 60, 0 turns reconnection off, capped at 3600. */
uint32_t rdp_reconnect_grace_seconds(void);
