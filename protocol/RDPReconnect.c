#include "protocol/RDPReconnect.h"

#include <CommonCrypto/CommonHMAC.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void rdp_reconnect_init(RDPReconnectStore *st) {
    memset(st, 0, sizeof(*st));
    pthread_mutex_init(&st->lock, NULL);
    /* Start somewhere unpredictable so ids don't repeat across daemon restarts
     * (a client may still hold a cookie from the previous run). */
    st->nextLogonId = arc4random();
}

/* Caller holds the lock. */
static void clear_locked(RDPReconnectStore *st) {
    st->valid = false;
    st->logonId = 0;
    st->deadline = 0;
    memset_s(st->random, sizeof(st->random), 0, sizeof(st->random));
    st->user[0] = '\0';
}

bool rdp_reconnect_issue(RDPReconnectStore *st, const char *user,
                         uint32_t *logonId, uint8_t random[RDP_ARC_RANDOM_LEN]) {
    if (!user || !*user || strlen(user) >= RDP_ARC_USER_MAX) return false;
    pthread_mutex_lock(&st->lock);
    clear_locked(st);
    st->logonId = st->nextLogonId++;
    if (st->logonId == 0) st->logonId = st->nextLogonId++;   /* 0 means "none" */
    arc4random_buf(st->random, sizeof(st->random));
    strlcpy(st->user, user, sizeof(st->user));
    st->valid = true;
    if (logonId) *logonId = st->logonId;
    if (random) memcpy(random, st->random, RDP_ARC_RANDOM_LEN);
    pthread_mutex_unlock(&st->lock);
    return true;
}

void rdp_reconnect_set_deadline(RDPReconnectStore *st, uint32_t logonId, double deadline) {
    pthread_mutex_lock(&st->lock);
    if (st->valid && st->logonId == logonId) st->deadline = deadline;
    pthread_mutex_unlock(&st->lock);
}

void rdp_reconnect_revoke(RDPReconnectStore *st, uint32_t logonId) {
    pthread_mutex_lock(&st->lock);
    if (st->valid && st->logonId == logonId) clear_locked(st);
    pthread_mutex_unlock(&st->lock);
}

void rdp_reconnect_revoke_all(RDPReconnectStore *st) {
    pthread_mutex_lock(&st->lock);
    clear_locked(st);
    pthread_mutex_unlock(&st->lock);
}

void rdp_reconnect_compute_verifier(const uint8_t random[RDP_ARC_RANDOM_LEN],
                                    const uint8_t *clientRandom, size_t clientRandomLen,
                                    uint8_t out[RDP_ARC_VERIFIER_LEN]) {
    CCHmac(kCCHmacAlgMD5, random, RDP_ARC_RANDOM_LEN, clientRandom, clientRandomLen, out);
}

bool rdp_reconnect_verify(RDPReconnectStore *st, uint32_t logonId,
                          const uint8_t verifier[RDP_ARC_VERIFIER_LEN],
                          const uint8_t *clientRandom, size_t clientRandomLen,
                          double now, char *userOut, size_t userCap) {
    if (userOut && userCap) userOut[0] = '\0';
    if (!verifier || !clientRandom) return false;

    bool ok = false;
    pthread_mutex_lock(&st->lock);
    if (st->valid && st->deadline != 0 && now > st->deadline)
        clear_locked(st);                       /* grace ran out */
    if (st->valid && st->logonId == logonId) {
        uint8_t want[RDP_ARC_VERIFIER_LEN];
        rdp_reconnect_compute_verifier(st->random, clientRandom, clientRandomLen, want);
        /* timingsafe_bcmp: the comparison must not leak how many bytes matched. */
        if (timingsafe_bcmp(want, verifier, sizeof(want)) == 0) {
            ok = true;
            if (userOut && userCap) strlcpy(userOut, st->user, userCap);
            clear_locked(st);                   /* one use */
        }
        memset_s(want, sizeof(want), 0, sizeof(want));
    }
    pthread_mutex_unlock(&st->lock);
    return ok;
}

double rdp_reconnect_now(void) {
    return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e9;
}

uint32_t rdp_reconnect_grace_seconds(void) {
    const char *env = getenv("RDP_RECONNECT_GRACE_SEC");
    if (!env || !*env) return 60;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    if (end == env || *end != '\0' || v < 0) return 60;
    return (uint32_t)(v > 3600 ? 3600 : v);
}
