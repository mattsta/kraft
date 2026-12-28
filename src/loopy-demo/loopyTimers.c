/* loopyTimers - Centralized timer management for Raft
 *
 * Implementation of Raft-specific timer management.
 */

#include "loopyTimers.h"

/* loopy headers */
#include "../../deps/loopy/src/loopy.h"
#include "../../deps/loopy/src/loopyTimer.h"

#include "../../deps/datakit/src/dkRandom.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ============================================================================
 * Internal Structures
 * ============================================================================
 */

struct loopyTimerMgr {
    loopyLoop *loop;
    loopyTimerMgrCallback *callback;
    void *userData;
    loopyTimerConfig config;
    loopyTimerStats stats;

    /* Active timers */
    loopyTimer *electionTimer;
    loopyTimer *heartbeatTimer;
    loopyTimer *backoffTimer;
    loopyTimer *maintenanceTimer;

    /* For tracking election timer remaining time */
    uint64_t electionStartTimeMs;
    uint64_t electionTimeoutMs;

    /* THE NODE'S ONE ELECTION-BUDGET GENERATOR (splitmix64 state, seeded
     * from config.electionSeed).  Every arm of either election slot draws
     * from it, so two nodes' budgets are independent draws. */
    uint64_t electionRng;
};

/* ============================================================================
 * Internal Helpers
 * ============================================================================
 */

static uint64_t getCurrentTimeMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* THE ELECTION BUDGET, in ms: a fresh draw from [min, max) of the
 * configured band, from this node's generator.  Both election slots arm
 * with it — the follower's silence timer and the candidate's retry — so
 * a node has one band and one generator, and no fixed period exists.
 * Two candidates that collide in one tick re-draw independently: k more
 * collisions in a row have probability at most (2w / (max - min))^k for
 * tick width w, so the split resolves with probability 1.  A band with
 * no width (min >= max) arms min. */
static uint64_t electionBudgetDrawMs(loopyTimerMgr *mgr) {
    const uint64_t min = mgr->config.electionTimeoutMinMs;
    const uint64_t max = mgr->config.electionTimeoutMaxMs;
    if (min >= max) {
        return min;
    }
    return min + dkSplitmix64Bounded(&mgr->electionRng, max - min);
}

/* ============================================================================
 * Timer Callbacks
 * ============================================================================
 */

static void electionTimerCallback(loopyLoop *loop, loopyTimer *timer,
                                  void *userData) {
    loopyTimerMgr *mgr = (loopyTimerMgr *)userData;
    (void)loop;
    (void)timer;

    mgr->electionTimer = NULL; /* One-shot, auto-cleaned */
    mgr->stats.electionTimeouts++;

    if (mgr->callback) {
        mgr->callback(mgr, LOOPY_TIMER_ELECTION, mgr->userData);
    }
}

static void heartbeatTimerCallback(loopyLoop *loop, loopyTimer *timer,
                                   void *userData) {
    loopyTimerMgr *mgr = (loopyTimerMgr *)userData;
    (void)loop;
    (void)timer;

    mgr->stats.heartbeatsSent++;

    if (mgr->callback) {
        mgr->callback(mgr, LOOPY_TIMER_HEARTBEAT, mgr->userData);
    }
}

static void backoffTimerCallback(loopyLoop *loop, loopyTimer *timer,
                                 void *userData) {
    loopyTimerMgr *mgr = (loopyTimerMgr *)userData;
    (void)loop;
    (void)timer;

    mgr->backoffTimer = NULL; /* One-shot, auto-cleaned */
    mgr->stats.electionBackoffs++;

    if (mgr->callback) {
        mgr->callback(mgr, LOOPY_TIMER_ELECTION_BACKOFF, mgr->userData);
    }
}

static void maintenanceTimerCallback(loopyLoop *loop, loopyTimer *timer,
                                     void *userData) {
    loopyTimerMgr *mgr = (loopyTimerMgr *)userData;
    (void)loop;
    (void)timer;

    mgr->stats.maintenanceCycles++;

    if (mgr->callback) {
        mgr->callback(mgr, LOOPY_TIMER_MAINTENANCE, mgr->userData);
    }
}

/* ============================================================================
 * Configuration
 * ============================================================================
 */

void loopyTimerConfigInit(loopyTimerConfig *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));

    /* Raft paper recommendations */
    cfg->electionTimeoutMinMs = 150;
    cfg->electionTimeoutMaxMs = 300;
    cfg->heartbeatIntervalMs = 50; /* 1/3 of min election timeout */
    cfg->maintenanceIntervalMs = 1000;

    /* Per node: an OS-keyed draw, so two processes that boot in the same
     * millisecond still draw different budgets. */
    cfg->electionSeed = dkRandom64();
}

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

loopyTimerMgr *loopyTimerMgrCreate(loopyLoop *loop, loopyTimerMgrCallback *cb,
                                   void *userData,
                                   const loopyTimerConfig *cfg) {
    if (!loop) {
        return NULL;
    }

    loopyTimerMgr *mgr = calloc(1, sizeof(*mgr));
    if (!mgr) {
        return NULL;
    }

    mgr->loop = loop;
    mgr->callback = cb;
    mgr->userData = userData;

    if (cfg) {
        mgr->config = *cfg;
    } else {
        loopyTimerConfigInit(&mgr->config);
    }

    mgr->electionRng = mgr->config.electionSeed;

    return mgr;
}

void loopyTimerMgrDestroy(loopyTimerMgr *mgr) {
    if (!mgr) {
        return;
    }

    /* Cancel all active timers */
    if (mgr->electionTimer) {
        loopyTimerCancel(mgr->electionTimer);
        mgr->electionTimer = NULL;
    }
    if (mgr->heartbeatTimer) {
        loopyTimerCancel(mgr->heartbeatTimer);
        mgr->heartbeatTimer = NULL;
    }
    if (mgr->backoffTimer) {
        loopyTimerCancel(mgr->backoffTimer);
        mgr->backoffTimer = NULL;
    }
    if (mgr->maintenanceTimer) {
        loopyTimerCancel(mgr->maintenanceTimer);
        mgr->maintenanceTimer = NULL;
    }

    free(mgr);
}

/* ============================================================================
 * Election Timer
 * ============================================================================
 */

void loopyTimerStartElection(loopyTimerMgr *mgr) {
    if (!mgr) {
        return;
    }

    /* Cancel existing timer if any */
    if (mgr->electionTimer) {
        loopyTimerCancel(mgr->electionTimer);
        mgr->electionTimer = NULL;
    }

    mgr->electionTimeoutMs = electionBudgetDrawMs(mgr);
    mgr->electionStartTimeMs = getCurrentTimeMs();

    /* Create one-shot timer */
    mgr->electionTimer = loopyTimerOneShotMs(mgr->loop, mgr->electionTimeoutMs,
                                             electionTimerCallback, mgr);
}

void loopyTimerStopElection(loopyTimerMgr *mgr) {
    if (!mgr || !mgr->electionTimer) {
        return;
    }

    loopyTimerCancel(mgr->electionTimer);
    mgr->electionTimer = NULL;
}

bool loopyTimerElectionActive(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return false;
    }
    return mgr->electionTimer != NULL;
}

uint64_t loopyTimerElectionRemaining(const loopyTimerMgr *mgr) {
    if (!mgr || !mgr->electionTimer) {
        return 0;
    }

    uint64_t now = getCurrentTimeMs();
    uint64_t elapsed = now - mgr->electionStartTimeMs;

    if (elapsed >= mgr->electionTimeoutMs) {
        return 0;
    }

    return mgr->electionTimeoutMs - elapsed;
}

/* ============================================================================
 * Heartbeat Timer
 * ============================================================================
 */

void loopyTimerStartHeartbeat(loopyTimerMgr *mgr) {
    if (!mgr) {
        return;
    }

    /* Cancel existing timer if any */
    if (mgr->heartbeatTimer) {
        loopyTimerCancel(mgr->heartbeatTimer);
        mgr->heartbeatTimer = NULL;
    }

    /* Create periodic timer */
    mgr->heartbeatTimer =
        loopyTimerPeriodicMs(mgr->loop, mgr->config.heartbeatIntervalMs,
                             heartbeatTimerCallback, mgr);
}

void loopyTimerStopHeartbeat(loopyTimerMgr *mgr) {
    if (!mgr || !mgr->heartbeatTimer) {
        return;
    }

    loopyTimerCancel(mgr->heartbeatTimer);
    mgr->heartbeatTimer = NULL;
}

bool loopyTimerHeartbeatActive(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return false;
    }
    return mgr->heartbeatTimer != NULL;
}

/* ============================================================================
 * Election Backoff Timer
 * ============================================================================
 */

void loopyTimerStartElectionBackoff(loopyTimerMgr *mgr) {
    if (!mgr) {
        return;
    }

    /* Cancel existing timer if any */
    if (mgr->backoffTimer) {
        loopyTimerCancel(mgr->backoffTimer);
        mgr->backoffTimer = NULL;
    }

    /* The retry draws a fresh election budget: a fixed period re-arms
     * two candidates that lost one round in one tick at one instant,
     * and they split every later round the same way. */
    mgr->backoffTimer = loopyTimerOneShotMs(
        mgr->loop, electionBudgetDrawMs(mgr), backoffTimerCallback, mgr);
}

void loopyTimerStopElectionBackoff(loopyTimerMgr *mgr) {
    if (!mgr || !mgr->backoffTimer) {
        return;
    }

    loopyTimerCancel(mgr->backoffTimer);
    mgr->backoffTimer = NULL;
}

bool loopyTimerElectionBackoffActive(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return false;
    }
    return mgr->backoffTimer != NULL;
}

/* ============================================================================
 * Maintenance Timer
 * ============================================================================
 */

void loopyTimerStartMaintenance(loopyTimerMgr *mgr) {
    if (!mgr) {
        return;
    }

    /* Skip if interval is 0 (disabled) */
    if (mgr->config.maintenanceIntervalMs == 0) {
        return;
    }

    /* Cancel existing timer if any */
    if (mgr->maintenanceTimer) {
        loopyTimerCancel(mgr->maintenanceTimer);
        mgr->maintenanceTimer = NULL;
    }

    /* Create periodic timer */
    mgr->maintenanceTimer =
        loopyTimerPeriodicMs(mgr->loop, mgr->config.maintenanceIntervalMs,
                             maintenanceTimerCallback, mgr);
}

void loopyTimerStopMaintenance(loopyTimerMgr *mgr) {
    if (!mgr || !mgr->maintenanceTimer) {
        return;
    }

    loopyTimerCancel(mgr->maintenanceTimer);
    mgr->maintenanceTimer = NULL;
}

bool loopyTimerMaintenanceActive(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return false;
    }
    return mgr->maintenanceTimer != NULL;
}

/* ============================================================================
 * Properties
 * ============================================================================
 */

loopyLoop *loopyTimerMgrGetLoop(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return NULL;
    }
    return mgr->loop;
}

void *loopyTimerMgrGetUserData(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return NULL;
    }
    return mgr->userData;
}

void loopyTimerMgrSetUserData(loopyTimerMgr *mgr, void *userData) {
    if (!mgr) {
        return;
    }
    mgr->userData = userData;
}

const loopyTimerConfig *loopyTimerMgrGetConfig(const loopyTimerMgr *mgr) {
    if (!mgr) {
        return NULL;
    }
    return &mgr->config;
}

void loopyTimerMgrSetConfig(loopyTimerMgr *mgr, const loopyTimerConfig *cfg) {
    if (!mgr || !cfg) {
        return;
    }
    mgr->config = *cfg;
}

void loopyTimerMgrGetStats(const loopyTimerMgr *mgr, loopyTimerStats *stats) {
    if (!stats) {
        return;
    }

    if (!mgr) {
        memset(stats, 0, sizeof(*stats));
        return;
    }

    *stats = mgr->stats;
}
