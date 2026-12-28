/* loopyServer - High-level Raft server API
 *
 * Implementation of high-level server API wrapping loopyPlatform and kraft.
 */

#include "loopyServer.h"
#include "loopyPlatform.h"

/* kraft headers */
#include "../../deps/datakit/src/flex.h"
#include "../../deps/kvidxkit/src/kvidxkit.h"
#include "../demo/entryCoder.h"
#include "../demo/protocolBinary.h"
#include "../kraft.h"
#include "../protoKit.h"
#include "../readIndex.h"
#include "../rpc.h"
#include "../rpcLeader.h"
#include "../vec.h"

#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Internal Structures
 * ============================================================================
 */

/* Forward declaration */
struct loopyServer;

/* Adapter pointer is recovered via state->adapterState on every callback. */

/* ONE SUBMITTED WRITE, from its append until its answer.
 *
 * Named by (index, term): the index its entry was minted at and the term
 * it was appended under (the mint's leadership term).  Registered BEFORE
 * the send, because a sole voter commits and applies inside the send; the
 * apply hook marks it done, and the funnel answers it.  At most one record
 * names an index: a send that appended nothing removes its record before
 * the next mint can reuse the index. */
typedef struct PendingWrite {
    uint64_t index;
    kraftTerm term;
    loopyCommandCallback *cb;
    void *userData;
    bool done;                   /* the apply hook decided the outcome */
    loopyCommandOutcome outcome; /* valid once done */
    void *result;                /* the state machine's result (owned) */
    size_t resultLen;
    struct PendingWrite *next;
} PendingWrite;

/* Where a parked read is on its way to a certificate. */
typedef enum loopyReadArm {
    /* No round and no forward held: armed on the next drive by whichever
     * role kraft names then. */
    LOOPY_READ_ARMING,
    /* This node leads and holds its own ReadIndex round. */
    LOOPY_READ_ROUND,
    /* Forwarded to the leader under `requestId`; waits for its reply. */
    LOOPY_READ_FORWARDED,
    /* Holds a certificate R; waits for lastApplied to reach it. */
    LOOPY_READ_AWAIT_APPLY
} loopyReadArm;

/* ONE PARKED READ.  Kept in arrival order; each carries its own round id,
 * since kraft names a round by id and never by index. */
typedef struct PendingRead {
    loopyReadCallback *cb;
    void *userData;
    uint64_t deadlineMs; /* kraftStateNowMs at park + the read window */
    loopyReadArm arm;
    kraftReadIndexRound round;     /* ROUND: this node's own round */
    uint64_t requestId;            /* FORWARDED: the forward's id, never 0 */
    kraftTerm requestTerm;         /* this node's term when it forwarded */
    kraftRpcUniqueIndex readIndex; /* AWAIT_APPLY: the certificate's R */
    /* The forward's reply, stored by the hook and consumed by the drive's
     * next act on this record; every mint of a request id clears it. */
    struct {
        bool present;
        bool success;
        kraftRpcUniqueIndex readIndex;
        uint64_t responderTerm;
    } reply;
    struct PendingRead *next;
} PendingRead;

struct loopyServer {
    /* Platform (owned) */
    loopyPlatform *platform;

    /* Kraft Raft state (THE ACTUAL CONSENSUS ENGINE) */
    kraftState *raft;

    /* THIS SERVER'S DURABLE HOME for Raft Figure 2's persistent state
     * (currentTerm, votedFor).  A RAFT-mode state MUST have one:
     * kraftStatePersistTermVote FAIL-STOPS on an unwired saveTermVote
     * slot, so a server without a home grants no vote and starts no
     * candidacy — it cannot elect at all.  This one is DELIBERATELY
     * VOLATILE (process memory, gone with the process), which is
     * honest for a demo restarted from scratch rather than recovered;
     * a production embedder writes the pair to the same durable store
     * its log lives in and returns false when that write cannot land. */
    struct {
        kraftTerm term;
        kraftRunId votedFor;
    } persistedTermVote;

    /* Configuration */
    uint64_t nodeId;
    uint64_t clusterId;

    /* State machine */
    loopyStateMachine *stateMachine;

    /* Submitted writes awaiting their answer, in submit order */
    PendingWrite *writes;

    /* Parked reads awaiting a certificate or apply, in arrival order */
    PendingRead *reads;
    uint64_t readRequestSeq; /* the forward request-id mint; never 0 */

    /* The funnel's guard: true while a pass is running */
    bool funnelRunning;

    /* The embedder's resume step, one step of every funnel pass */
    loopyServerResumeCallback *resume;
    void *resumeUserData;

    /* Callbacks */
    loopyServerCallback *callback;
    void *userData;

    /* Current state (cached from kraft at each funnel pass, for STATUS) */
    loopyServerRole role;
    uint64_t leaderId;
    uint64_t term;
    uint64_t commitIndex;
    uint64_t lastApplied;

    /* Statistics */
    loopyServerStats stats;

    /* Run state */
    bool running;
};

/* ============================================================================
 * Forward Declarations
 * ============================================================================
 */

static void platformCallback(loopyPlatform *platform, loopyPlatformEvent event,
                             loopySession *session, const void *data,
                             size_t len, void *userData);

/* ============================================================================
 * Configuration
 * ============================================================================
 */

void loopyServerConfigInit(loopyServerConfig *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->clusterId = 1;
    cfg->listenAddr = "0.0.0.0";

    /* Raft paper timing recommendations */
    cfg->electionTimeoutMinMs = 150;
    cfg->electionTimeoutMaxMs = 300;
    cfg->heartbeatIntervalMs = 50;

    /* Features enabled by default */
    cfg->preVoteEnabled = true;
}

bool loopyServerConfigAddPeer(loopyServerConfig *cfg, uint64_t nodeId,
                              const char *addr, int port) {
    if (!cfg || nodeId == 0 || !addr || port <= 0) {
        return false;
    }

    size_t newCount = cfg->peerCount + 1;
    loopyPeerConfig *newPeers =
        realloc(cfg->peers, newCount * sizeof(loopyPeerConfig));
    if (!newPeers) {
        return false;
    }

    cfg->peers = newPeers;
    loopyPeerConfig *peer = &cfg->peers[cfg->peerCount];
    peer->nodeId = nodeId;
    peer->port = port;
    strncpy(peer->addr, addr, sizeof(peer->addr) - 1);
    peer->addr[sizeof(peer->addr) - 1] = '\0';
    cfg->peerCount = newCount;

    return true;
}

void loopyServerConfigCleanup(loopyServerConfig *cfg) {
    if (!cfg) {
        return;
    }
    free(cfg->peers);
    cfg->peers = NULL;
    cfg->peerCount = 0;
}

/* ============================================================================
 * Kraft Integration - Timer Callbacks
 * ============================================================================
 */

/**
 * Kraft timer callback: Election timeout
 *
 * Called by kraft to control the election timeout timer (follower/candidate).
 * When kraft wants to start/stop/restart election timeout, this is called.
 */
static bool loopyServerKraftTimerElection(kraftState *state,
                                          kraftTimerAction action) {
    loopyServer *server = (loopyServer *)state->adapterState;
    if (!server || !server->platform) {
        return false;
    }

    switch (action) {
    case KRAFT_TIMER_START:
    case KRAFT_TIMER_AGAIN:
        loopyPlatformStartElectionTimer(server->platform);
        break;
    case KRAFT_TIMER_STOP:
        loopyPlatformStopElectionTimer(server->platform);
        break;
    }
    return true;
}

/**
 * Kraft timer callback: Heartbeat
 *
 * Called by kraft to control the heartbeat timer (leader only).
 * When kraft becomes leader, it starts heartbeat. When it loses leadership,
 * stops.
 */
static bool loopyServerKraftTimerHeartbeat(kraftState *state,
                                           kraftTimerAction action) {
    loopyServer *server = (loopyServer *)state->adapterState;
    if (!server || !server->platform) {
        return false;
    }

    switch (action) {
    case KRAFT_TIMER_START:
        loopyPlatformStartHeartbeatTimer(server->platform);
        break;
    case KRAFT_TIMER_STOP:
        loopyPlatformStopHeartbeatTimer(server->platform);
        break;
    case KRAFT_TIMER_AGAIN:
        // Heartbeat is periodic, no explicit restart needed
        break;
    }
    return true;
}

/**
 * Kraft timer callback: Election backoff
 *
 * Called by kraft when election fails (no majority) to implement
 * exponential backoff before retrying.
 */
static bool loopyServerKraftTimerBackoff(kraftState *state,
                                         kraftTimerAction action) {
    loopyServer *server = (loopyServer *)state->adapterState;
    if (!server || !server->platform) {
        return false;
    }

    loopyTimerMgr *timerMgr = loopyPlatformGetTimerMgr(server->platform);
    if (!timerMgr) {
        return false;
    }

    switch (action) {
    case KRAFT_TIMER_START:
        loopyTimerStartElectionBackoff(timerMgr);
        break;
    case KRAFT_TIMER_STOP:
        loopyTimerStopElectionBackoff(timerMgr);
        break;
    case KRAFT_TIMER_AGAIN:
        loopyTimerStopElectionBackoff(timerMgr);
        loopyTimerStartElectionBackoff(timerMgr);
        break;
    }
    return true;
}

/* ============================================================================
 * Kraft Integration - Helper Functions
 * ============================================================================
 */

/**
 * Find kraftNode by node ID
 */
static kraftNode *loopyServerFindKraftNode(kraftState *raft, uint64_t nodeId) {
    if (!raft) {
        return NULL;
    }

    // Iterate through old nodes (active cluster members)
    uint32_t nodeCount = vecPtrCount(NODES_OLD_NODES(raft));
    for (uint32_t i = 0; i < nodeCount; i++) {
        kraftNode *node = NULL;
        if (vecPtrGet(NODES_OLD_NODES(raft), i, (void **)&node) == VEC_OK &&
            node && node->nodeId == nodeId) {
            return node;
        }
    }
    return NULL;
}

/**
 * Refresh the cached role, leader, term and indices from kraft, and fire
 * the role and leader events on a change.  The cache serves STATUS and
 * display only; every decision reads kraft.
 */
static void loopyServerRefreshFromKraft(loopyServer *server) {
    kraftState *raft = server->raft;
    loopyServerRole prevRole = server->role;
    uint64_t prevLeader = server->leaderId;

    // Update role from kraft
    kraftRole kraftRole = raft->self->consensus.role;
    fprintf(stderr, "[SYNC] Node %" PRIu64 " kraft role=%u\n", server->nodeId,
            kraftRole);

    if (IS_LEADER(raft->self)) {
        fprintf(stderr, "[SYNC] Node %" PRIu64 ": LEADER detected, updating\n",
                server->nodeId);
        server->role = LOOPY_SERVER_ROLE_LEADER;
    } else if (IS_CANDIDATE(raft->self) || IS_PRE_CANDIDATE(raft->self)) {
        server->role = LOOPY_SERVER_ROLE_CANDIDATE;
    } else {
        server->role = LOOPY_SERVER_ROLE_FOLLOWER;
    }

    // Update leader, term, indices (one snapshot — see
    // kraftLeaderSnapshot's contract)
    kraftNodeId leaderId = 0;
    (void)kraftLeaderIdSnapshot(raft, &leaderId);
    server->leaderId = leaderId;
    server->term = raft->self->consensus.term;
    server->commitIndex = raft->commitIndex;
    server->lastApplied = raft->lastApplied;

    // Fire callbacks on state changes
    if (server->callback) {
        if (server->role != prevRole) {
            server->callback(server, LOOPY_SERVER_EVENT_ROLE_CHANGED,
                             &server->role, server->userData);
        }
        if (server->leaderId != prevLeader) {
            server->callback(server, LOOPY_SERVER_EVENT_LEADER_CHANGED,
                             &server->leaderId, server->userData);
        }
    }
}

static void loopyServerWriteFree(PendingWrite *w) {
    free(w->result);
    free(w);
}

/* THE WRITE STEP of a pass: answer every write the apply hook decided, and
 * every undecided write whose leadership stint has ended.
 *
 * A write record moves at most twice in a run (decided, then answered; or
 * answered UNKNOWN), and only on a fact that arrived after its last move:
 * the apply hook's decision or kraft's role and term.
 *
 * UNKNOWN is the truthful answer for an undecided write once this node does
 * not lead the term it was appended in: on a leader commit and apply are
 * one act, so the entry is above the commit index and undecided; it may
 * still commit under the next leader or be replaced.  If it commits later
 * it finds no record, so it is answered once.
 *
 * Each record is unlinked before its callback runs; a callback never
 * submits (it only records an answer), so the walk's list is its own. */
static bool loopyServerAnswerWrites(loopyServer *server) {
    kraftState *raft = server->raft;
    const bool leads = IS_LEADER(raft->self);
    const kraftTerm liveTerm = kraftNodeTermRelaxed(raft->self);
    bool moved = false;
    PendingWrite **pp = &server->writes;
    while (*pp) {
        PendingWrite *w = *pp;
        loopyCommandOutcome outcome;
        if (w->done) {
            outcome = w->outcome;
        } else if (!leads || w->term != liveTerm) {
            outcome = LOOPY_COMMAND_UNKNOWN;
        } else {
            pp = &w->next;
            continue;
        }
        *pp = w->next;
        if (outcome == LOOPY_COMMAND_APPLIED) {
            server->stats.commandsCommitted++;
        }
        if (w->cb) {
            w->cb(server, w->index, outcome,
                  outcome == LOOPY_COMMAND_APPLIED ? w->result : NULL,
                  outcome == LOOPY_COMMAND_APPLIED ? w->resultLen : 0,
                  w->userData);
        }
        loopyServerWriteFree(w);
        moved = true;
    }
    return moved;
}

/* Answer a read the drive has unlinked: fire its callback once, then
 * release the round it held (the check and the callback's read are one
 * synchronous step, with nothing between them). */
static void loopyServerReadAnswer(loopyServer *server, PendingRead *r,
                                  bool success) {
    if (server->stats.readsParked > 0) {
        server->stats.readsParked--;
    }
    if (success) {
        server->stats.readsExecuted++;
    }
    r->cb(server, success, r->userData);
    kraftReadIndexCompleteRound(server->raft, r->round.roundId);
    free(r);
}

/* Forward an ARMING read from a node that does not lead: mint a fresh
 * request id (which clears any stored reply, so a reply is consumed for the
 * forward that asked for it and no other), and send.  A false send (no
 * leader known, or this node leads after all) is not a move: the record
 * stays ARMING for the next drive. */
static bool loopyServerReadForward(loopyServer *server, PendingRead *r) {
    kraftState *raft = server->raft;
    if (++server->readRequestSeq == 0) {
        ++server->readRequestSeq;
    }
    r->requestId = server->readRequestSeq;
    r->reply.present = false;
    r->requestTerm = kraftNodeTermRelaxed(raft->self);
    if (kraftReadIndexForwardRequest(raft, r->requestId)) {
        r->arm = LOOPY_READ_FORWARDED;
        return true;
    }
    return false;
}

/* DRIVE ONE READ through its arms on kraft's role and lastApplied, read at
 * each act, never the cache.  Answers it (and returns with *answered set,
 * the record unlinked by the caller and freed here) or leaves it parked.
 *
 * INV-A-RECORD-MOVES-ON-A-NEW-FACT: an arm moves only on a fact that
 * arrived after its last move: a Begin's answer, a send's outcome, a stored
 * reply, the role, lastApplied, the deadline.  Inside one funnel run no
 * kraftRpcProcess runs, so no reply arrives, and no vote call runs, so the
 * role can only leave LEADER by an act the run makes itself (no Begin and
 * no confirming broadcast evaluates check-quorum).  Each
 * transition is therefore taken at most once per record per run: the
 * stale-arm-term re-arm, the stored reply's consumption, FORWARDED to
 * ARMING on a node that now leads, a Begin OK, the role exit, a forward
 * sent (a sent record is FORWARDED, whose exits cannot fire inside a run),
 * and the answer: at most seven moves.  NO_TERM_COMMIT, WOULD_BLOCK and a
 * false send are not moves.  A run therefore makes at most
 * 8 x (read records at its start) + 3 x (write records at its start)
 * + 9 x (lines buffered at its start) moves, resumes included, and a pass
 * that moves nothing ends it.
 *
 * Readiness is tested before the deadline: a read ready at a drive is
 * served even past its deadline, and the deadline refuses only a read that
 * holds no ready certificate, so the clock bounds a wait and never chooses
 * between serving and refusing. */
static bool loopyServerDriveRead(loopyServer *server, PendingRead *r,
                                 bool *answered) {
    kraftState *raft = server->raft;
    bool moved = false;
    bool evaluate = true;
    *answered = false;
    while (evaluate) {
        evaluate = false;
        const bool leads = IS_LEADER(raft->self);
        switch (r->arm) {
        case LOOPY_READ_ARMING:
            if (leads) {
                kraftReadIndexRound round;
                /* Non-blocking: this loop thread owns the timers. */
                const kraftReadIndexStatus st =
                    kraftReadIndexBeginRound(raft, true, &round);
                if (st == KRAFT_READINDEX_OK) {
                    r->round = round;
                    r->arm = LOOPY_READ_ROUND;
                    moved = true;
                    /* This loop has no batch: the round's confirming
                     * broadcast is made here (a sole voter confirms in
                     * it), and kraft's AppendEntries OK path opens the
                     * next batch for rounds armed while one is
                     * unanswered. */
                    (void)kraftReadIndexConfirmArmed(raft);
                    evaluate = true;
                } else if (st == KRAFT_READINDEX_NOT_LEADER) {
                    moved |= loopyServerReadForward(server, r);
                } else if (st == KRAFT_READINDEX_INVALID_REQUEST) {
                    *answered = true;
                    loopyServerReadAnswer(server, r, false);
                    return true;
                }
                /* NO_TERM_COMMIT and WOULD_BLOCK are pending-class: the
                 * record stays ARMING. */
            } else {
                moved |= loopyServerReadForward(server, r);
            }
            break;

        case LOOPY_READ_ROUND:
            if (!leads ||
                r->round.armTerm != kraftNodeTermRelaxed(raft->self)) {
                /* The round can no longer confirm: this node stopped
                 * leading, or the round armed in an earlier stint.
                 * Release it and re-arm by the role kraft names now. */
                kraftReadIndexCompleteRound(raft, r->round.roundId);
                r->round = (kraftReadIndexRound){0};
                r->arm = LOOPY_READ_ARMING;
                moved = true;
            } else if (kraftReadIndexIsReadyRound(raft, r->round.roundId) &&
                       kraftStateLastAppliedAcquire(raft) >=
                           r->round.readIndex) {
                *answered = true;
                loopyServerReadAnswer(server, r, true);
                return true;
            }
            break;

        case LOOPY_READ_FORWARDED:
            if (r->reply.present) {
                r->reply.present = false;
                r->requestId = 0;
                if (r->reply.success &&
                    r->reply.responderTerm >= r->requestTerm) {
                    r->readIndex = r->reply.readIndex;
                    r->arm = LOOPY_READ_AWAIT_APPLY;
                    evaluate = true;
                } else {
                    if (!r->reply.success) {
                        server->stats.readForwardsRefused++;
                    }
                    r->arm = LOOPY_READ_ARMING;
                }
                moved = true;
            } else if (leads) {
                /* This node leads now: its own round replaces the forward,
                 * and the old leader's reply, if any, finds no record. */
                r->requestId = 0;
                r->arm = LOOPY_READ_ARMING;
                moved = true;
            }
            break;

        case LOOPY_READ_AWAIT_APPLY:
            if (kraftStateLastAppliedAcquire(raft) >= r->readIndex) {
                *answered = true;
                loopyServerReadAnswer(server, r, true);
                return true;
            }
            break;
        }
    }

    if (kraftStateNowMs(raft) >= r->deadlineMs) {
        *answered = true;
        loopyServerReadAnswer(server, r, false);
        return true;
    }
    return moved;
}

/* THE READ STEP of a pass: drive every parked read once.  The walk takes
 * the list as it stood at the step's start; records parked meanwhile stay
 * behind the survivors, so arrival order is kept. */
static bool loopyServerDriveReads(loopyServer *server) {
    bool moved = false;
    PendingRead *walk = server->reads;
    server->reads = NULL;
    PendingRead *keep = NULL;
    PendingRead **keepTail = &keep;
    while (walk) {
        PendingRead *r = walk;
        walk = r->next;
        r->next = NULL;
        bool answered = false;
        moved |= loopyServerDriveRead(server, r, &answered);
        if (!answered) {
            *keepTail = r;
            keepTail = &r->next;
        }
    }
    *keepTail = server->reads;
    server->reads = keep;
    return moved;
}

/**
 * THE ONE POST-KRAFT FUNNEL (loopyServer.h).  Runs after every kraft call
 * this server makes, whatever the call returned.
 *
 * Each pass begins with the role refresh, then answers writes, drives
 * reads and runs the embedder's resume step; it repeats while a pass
 * answered or moved a record, or resumed work, since the drive's own Begin
 * can step this node down or apply inline.  Not re-entrant: a nested call
 * (a resumed command's own submit or read) returns at once, and the next
 * pass drives what it parked.  So at most one funnel frame is running a
 * pass at any time.
 */
static void loopyServerSyncStateFromKraft(loopyServer *server) {
    if (!server || !server->raft || server->funnelRunning) {
        return;
    }
    server->funnelRunning = true;
    bool again = true;
    while (again) {
        loopyServerRefreshFromKraft(server);
        again = loopyServerAnswerWrites(server);
        again |= loopyServerDriveReads(server);
        if (server->resume) {
            again |= server->resume(server, server->resumeUserData);
        }
    }
    server->funnelRunning = false;
}

/* ============================================================================
 * Kraft Integration - Network & RPC Callbacks
 * ============================================================================
 */

/**
 * Kraft RPC send callback
 *
 * Called when kraft wants to send an RPC to a peer node.
 */
static bool loopyServerKraftSendRpc(kraftState *state, kraftRpc *rpc,
                                    uint8_t *buf, uint64_t len,
                                    kraftNode *node) {
    (void)rpc; /* the frame is already encoded into buf */
    loopyServer *server = (loopyServer *)state->adapterState;
    if (!server || !buf || !node) {
        fprintf(
            stderr,
            "[RPC-SEND] ERROR: NULL parameter (server=%p, buf=%p, node=%p)\n",
            (void *)server, (void *)buf, (void *)node);
        return false;
    }

    fprintf(stderr,
            "[RPC-SEND] Sending %" PRIu64 " bytes to node %" PRIu64 "\n", len,
            node->nodeId);

    // Find session for this peer node
    loopySession *session =
        loopyPlatformGetPeerSession(server->platform, node->nodeId);
    if (!session) {
        // Not connected yet - kraft will retry
        fprintf(stderr, "[RPC-SEND] WARNING: No session for node %" PRIu64 "\n",
                node->nodeId);
        return false;
    }

    // Send RPC bytes over network
    fprintf(stderr, "[RPC-SEND] Session found, sending...\n");
    loopySessionSend(session, buf, (size_t)len);
    fprintf(stderr, "[RPC-SEND] Sent successfully\n");
    return true;
}

/* The undecided write record at `index`, or NULL. */
static PendingWrite *loopyServerWriteAt(loopyServer *server, uint64_t index) {
    for (PendingWrite *w = server->writes; w; w = w->next) {
        if (!w->done && w->index == index) {
            return w;
        }
    }
    return NULL;
}

/* Unlink and free one write record (a send that appended nothing). */
static void loopyServerWriteRemove(loopyServer *server, PendingWrite *gone) {
    for (PendingWrite **pp = &server->writes; *pp; pp = &(*pp)->next) {
        if (*pp == gone) {
            *pp = gone->next;
            loopyServerWriteFree(gone);
            return;
        }
    }
}

/* Append a write record (submit order), or NULL with no memory. */
static PendingWrite *loopyServerWriteAdd(loopyServer *server, uint64_t index,
                                         kraftTerm term,
                                         loopyCommandCallback *cb,
                                         void *userData) {
    PendingWrite *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->index = index;
    w->term = term;
    w->cb = cb;
    w->userData = userData;
    PendingWrite **pp = &server->writes;
    while (*pp) {
        pp = &(*pp)->next;
    }
    *pp = w;
    return w;
}

/**
 * Kraft state machine apply callback
 *
 * Called when a log entry is committed and ready to apply.
 */
static kraftApplyVerdict loopyServerKraftApply(struct kraftState *state,
                                               const void *data, uint64_t len) {
    loopyServer *server = state ? (loopyServer *)state->adapterState : NULL;
    if (!server || !server->stateMachine || !server->raft) {
        fprintf(
            stderr,
            "[APPLY] WARNING: No state machine or raft! data=%p len=%" PRIu64
            "\n",
            data, len);
        /* No state machine to hold for — consume so the apply loop advances. */
        return KRAFT_APPLY_APPLIED;
    }

    /* kraft has already incremented lastApplied to the current index being
     * applied */
    uint64_t index = server->raft->lastApplied;

    fprintf(stderr,
            "[APPLY] Applying index=%" PRIu64 " len=%" PRIu64
            " to state machine\n",
            index, len);

    loopyStateMachine *sm = server->stateMachine;
    void *result = NULL;
    size_t resultLen = 0;
    bool success = false;

    if (sm->apply) {
        success = sm->apply(sm, index, data, len, &result, &resultLen);
        fprintf(stderr,
                "[APPLY] Applied index=%" PRIu64 " success=%d resultLen=%zu\n",
                index, success, resultLen);
    } else {
        fprintf(stderr,
                "[APPLY] WARNING: State machine has no apply function!\n");
    }

    /* DECIDE, never answer: the write at this index is this node's own only
     * when the applied entry carries the term it was appended under; any
     * other term means another leader's entry took the index.  The funnel
     * answers it after kraft returns (no callback inside kraft's apply). */
    PendingWrite *w = loopyServerWriteAt(server, index);
    if (w) {
        w->done = true;
        if (kraftStateApplyingTerm(server->raft) == w->term) {
            w->outcome =
                success ? LOOPY_COMMAND_APPLIED : LOOPY_COMMAND_APPLY_FAILED;
            w->result = result;
            w->resultLen = resultLen;
            result = NULL;
        } else {
            w->outcome = LOOPY_COMMAND_NOT_COMMITTED;
        }
    }
    free(result);
    /* Demo state machine advances unconditionally (original void semantics):
     * the in-memory state machine has no durable tier to transiently fail. */
    return KRAFT_APPLY_APPLIED;
}

/* ============================================================================
 * Kraft Integration - Protocol Encoding/Decoding
 *
 * NEW clean implementation for loopy-demo (self-contained, well-encapsulated)
 * ============================================================================
 */

/* THE WIRE AND ENTRY CODECS are the library's reference pair, not code of
 * this server's own: protocolBinary (kraftRpc frames between processes,
 * every field, entries copied out of the receive buffer) and entryCoder
 * (the AppendEntries payload).  The PDU kit only needs the frame
 * predicate; frames are length-prefixed. */
static protoKit g_loopyProtoKit_ = {.bufferHasValidPDU =
                                        kraftProtocolBinaryFrameComplete};

/* ============================================================================
 * Callback Registration
 * ============================================================================
 */

/* Raft Figure 2 persistent state — recovered through adapterState like
 * every other callback in this file, so the record belongs to THIS
 * server and no other.  A write with no server behind it is a FAILED
 * write, never a quiet success: that is the whole contract the slot
 * exists to keep. */
static bool loopyServerKraftSaveTermVote(kraftState *state, kraftTerm term,
                                         kraftRunId votedFor) {
    loopyServer *server = state ? (loopyServer *)state->adapterState : NULL;
    if (!server) {
        return false;
    }
    server->persistedTermVote.term = term;
    server->persistedTermVote.votedFor = votedFor;
    return true;
}

static bool loopyServerKraftLoadTermVote(kraftState *state, kraftTerm *term,
                                         kraftRunId *votedFor) {
    loopyServer *server = state ? (loopyServer *)state->adapterState : NULL;
    if (!server) {
        return false;
    }
    /* A never-written slot reports the virgin record (0, 0), which is
     * what kraftStateRestorePersistentTermVote expects. */
    *term = server->persistedTermVote.term;
    *votedFor = server->persistedTermVote.votedFor;
    return true;
}

/* THE IDENTITY DERIVATION (kraftState.config.nodeIdForEndpoint).  This
 * server names every member by its listen port: peers are registered
 * that way (main.c parseClusterPeers) and so is self (main.c rejects a
 * --node that differs from the listen port).  kraft seats every member a
 * configuration entry names through this function, so it must be pure and
 * identical on every node; a port of 0 or below names nobody (0), which
 * makes kraft refuse the whole entry rather than seat part of it. */
static kraftNodeId loopyServerNodeIdForEndpoint(const char *host,
                                                size_t hostLen, int port) {
    (void)host;
    (void)hostLen;
    return port > 0 ? (kraftNodeId)port : 0;
}

/* The forwarded-read reply (internals.readIndexForward.on_read_index_resp),
 * inside kraftRpcProcess: RECORD only.  The reply is stored on the read
 * that forwarded under `requestId`, and the funnel after kraftRpcProcess
 * consumes it.  An id no FORWARDED read holds is a late reply for a read
 * that has moved on, and is dropped; so is a second reply for one id. */
static void loopyServerKraftReadIndexResp(kraftState *state, uint64_t requestId,
                                          kraftRpcUniqueIndex readIndex,
                                          bool success, uint64_t responderTerm,
                                          uint64_t responderRoundId) {
    (void)responderRoundId;
    loopyServer *server = state ? (loopyServer *)state->adapterState : NULL;
    if (!server || requestId == 0) {
        return;
    }
    for (PendingRead *r = server->reads; r; r = r->next) {
        if (r->arm == LOOPY_READ_FORWARDED && r->requestId == requestId) {
            if (!r->reply.present) {
                r->reply.present = true;
                r->reply.success = success;
                r->reply.readIndex = readIndex;
                r->reply.responderTerm = responderTerm;
            }
            return;
        }
    }
}

static void loopyServerRegisterKraftCallbacks(loopyServer *server) {
    if (!server || !server->raft) {
        return;
    }

    kraftState *raft = server->raft;

    // === IDENTITY (members are named by endpoint in configuration entries)
    raft->config.nodeIdForEndpoint = loopyServerNodeIdForEndpoint;

    // === PROTOCOL (RPC encoding/decoding) ===
    raft->internals.protocol.encodeRpc = kraftProtocolBinaryEncode;
    raft->internals.protocol.freeRpc = kraftProtocolFree;
    raft->internals.protocol.populateRpcFromClient =
        kraftProtocolBinaryPopulateRpc;

    // === NETWORK (RPC transmission) ===
    raft->internals.rpc.sendRpc = loopyServerKraftSendRpc;

    // === TIMERS (kraft controls loopy timers) ===
    raft->internals.timer.leaderContactTimer = loopyServerKraftTimerElection;
    raft->internals.timer.heartbeatTimer = loopyServerKraftTimerHeartbeat;
    raft->internals.timer.electionBackoffTimer = loopyServerKraftTimerBackoff;

    // === ELECTIONS (kraft election functions) ===
    raft->internals.election.vote = kraftRpcRequestVote;
    // The slot is reached only from the heartbeat timer's expiry, so it
    // takes the entry point that counts a cadence beat (rpc.h).
    raft->internals.election.sendHeartbeat = kraftRpcHeartbeatTimerFired;

    // === PERSISTENT STATE (Raft Figure 2: currentTerm, votedFor) ===
    // Wired HERE, which runs after the adapterState back-pointer is
    // stored and before the election timer is started, so the first
    // campaign or vote grant this server ever runs already
    // persists-then-acts.  Mandatory: kraft refuses to act on a term or
    // a vote it had nowhere to record.
    raft->internals.persistState.saveTermVote = loopyServerKraftSaveTermVote;
    raft->internals.persistState.loadTermVote = loopyServerKraftLoadTermVote;

    // === STATE MACHINE (apply committed entries) ===
    raft->internals.data.apply = loopyServerKraftApply;

    // === FORWARDED READS (the requester's side of ReadIndex) ===
    raft->internals.readIndexForward.on_read_index_resp =
        loopyServerKraftReadIndexResp;

    // === ENTRY CODEC (for AppendEntries log replication) ===
    raft->internals.entry.encode = entryCoderEncode;
    raft->internals.entry.encodeBulk = entryCoderEncodeBulk;
    raft->internals.entry.decode = entryCoderDecode;
    raft->internals.entry.release = entryCoderFree;

    // protoKit already initialized in loopyServerCreate
}

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

loopyServer *loopyServerCreate(const loopyServerConfig *cfg) {
    if (!cfg) {
        fprintf(stderr, "[CREATE] ERROR: cfg is NULL\n");
        return NULL;
    }
    if (cfg->nodeId == 0) {
        fprintf(stderr, "[CREATE] ERROR: nodeId is 0\n");
        return NULL;
    }
    if (cfg->listenPort <= 0) {
        fprintf(stderr, "[CREATE] ERROR: listenPort is %d\n", cfg->listenPort);
        return NULL;
    }

    fprintf(stderr,
            "[CREATE] Starting: nodeId=%" PRIu64 ", port=%d, peerCount=%zu\n",
            cfg->nodeId, cfg->listenPort, cfg->peerCount);

    loopyServer *server = calloc(1, sizeof(*server));
    if (!server) {
        fprintf(stderr, "[CREATE] ERROR: calloc failed\n");
        return NULL;
    }

    server->nodeId = cfg->nodeId;
    server->clusterId = cfg->clusterId;
    server->callback = cfg->callback;
    server->userData = cfg->userData;
    server->role = LOOPY_SERVER_ROLE_FOLLOWER;

    fprintf(stderr, "[CREATE] Creating platform config...\n");

    /* Create platform config */
    loopyPlatformConfig platCfg;
    loopyPlatformConfigInit(&platCfg);
    platCfg.nodeId = cfg->nodeId;
    platCfg.clusterId = cfg->clusterId;
    platCfg.listenAddr = cfg->listenAddr;
    platCfg.listenPort = cfg->listenPort;
    platCfg.callback = platformCallback;
    platCfg.userData = server;

    /* Copy timer configuration */
    platCfg.timerConfig.electionTimeoutMinMs = cfg->electionTimeoutMinMs;
    platCfg.timerConfig.electionTimeoutMaxMs = cfg->electionTimeoutMaxMs;
    platCfg.timerConfig.heartbeatIntervalMs = cfg->heartbeatIntervalMs;

    /* Copy feature flags */
    platCfg.preVoteEnabled = cfg->preVoteEnabled;

    /* Add peers */
    fprintf(stderr, "[CREATE] Adding %zu peers...\n", cfg->peerCount);
    bool peersAdded = true;
    for (size_t i = 0; i < cfg->peerCount && peersAdded; i++) {
        fprintf(stderr, "[CREATE]   Peer %zu: nodeId=%" PRIu64 " %s:%d\n", i,
                cfg->peers[i].nodeId, cfg->peers[i].addr, cfg->peers[i].port);
        peersAdded =
            loopyPlatformConfigAddPeer(&platCfg, cfg->peers[i].nodeId,
                                       cfg->peers[i].addr, cfg->peers[i].port);
        if (!peersAdded) {
            fprintf(stderr, "[CREATE] ERROR: Failed to add peer %zu\n", i);
        }
    }

    /* Create platform.  The copied configuration is released on ONE end,
     * whichever way the copy or the create went: a refused peer reaches it
     * holding the peers copied before it. */
    server->platform = peersAdded ? loopyPlatformCreate(&platCfg) : NULL;
    fprintf(stderr, "[CREATE] Platform create returned %p\n",
            (void *)server->platform);
    loopyPlatformConfigCleanup(&platCfg);

    if (!server->platform) {
        fprintf(stderr, "[CREATE] ERROR: Platform creation failed!\n");
        free(server);
        return NULL;
    }
    fprintf(stderr, "[CREATE] Platform created successfully\n");

    /* === KRAFT RAFT INITIALIZATION === */

    // 1. Create kraftState
    server->raft = kraftStateNew();
    if (!server->raft) {
        fprintf(stderr, "ERROR: kraftStateNew failed\n");
        loopyPlatformDestroy(server->platform);
        free(server);
        return NULL;
    }

    // 2. Build peer IP array (self + peers)
    size_t peerCount = cfg->peerCount + 1; // +1 for self
    kraftLogLine("[KRAFT] Init: nodeId=%" PRIu64
                 ", peerCount=%zu (including self)\n",
                 cfg->nodeId, peerCount);

    /* On this function's stack: kraftStateInitRaft COPIES the array and
     * its entries (kraft.h), and the peer seating below reads them, so no
     * path has to free anything. */
    kraftIp ipStore[peerCount];
    kraftIp *ips[peerCount];
    memset(ipStore, 0, sizeof(ipStore));
    for (size_t i = 0; i < peerCount; i++) {
        ips[i] = &ipStore[i];
    }

    // Add self first
    strncpy(ips[0]->ip, cfg->listenAddr, sizeof(ips[0]->ip) - 1);
    ips[0]->port = cfg->listenPort;
    ips[0]->family = KRAFT_IPv4;
    ips[0]->outbound = false;
    kraftLogLine("[KRAFT] Self: %s:%d (node %" PRIu64 ")\n", ips[0]->ip,
                 ips[0]->port, cfg->nodeId);

    // Add peers
    for (size_t i = 0; i < cfg->peerCount; i++) {
        strncpy(ips[i + 1]->ip, cfg->peers[i].addr, sizeof(ips[i + 1]->ip) - 1);
        ips[i + 1]->port = cfg->peers[i].port;
        ips[i + 1]->family = KRAFT_IPv4;
        ips[i + 1]->outbound = true;
        kraftLogLine("[KRAFT] Peer %zu: %s:%d (node %" PRIu64 ")\n", i + 1,
                     ips[i + 1]->ip, ips[i + 1]->port, cfg->peers[i].nodeId);
    }

    // 3. Initialize kraft Raft protocol
    kraftLogLine(
        "[KRAFT] Calling kraftStateInitRaft(peerCount=%zu, clusterId=%" PRIu64
        ", "
        "nodeId=%" PRIu64 ")...\n",
        peerCount, cfg->clusterId, cfg->nodeId);
    if (!kraftStateInitRaft(server->raft, peerCount, ips, cfg->clusterId,
                            cfg->nodeId)) {
        kraftLogLine("[KRAFT] ERROR: kraftStateInitRaft FAILED\n");
        kraftStateFree(server->raft);
        loopyPlatformDestroy(server->platform);
        free(server);
        return NULL;
    }

    kraftLogLine("[KRAFT] kraftStateInitRaft succeeded\n");

    // 3b. Create kraftNode objects for each PEER (kraft already created self!)
    kraftLogLine("[KRAFT] Creating peer nodes...\n");

    // Start at i=1 to skip self (index 0), kraft already created it
    //
    // ONE MEMBERSHIP SECTION AROUND THE WHOLE SEED.  kraftStateInitRaft
    // above already PUBLISHED this state's first membership view, naming
    // self alone.  Every reader of membership (the election tally's
    // threshold among them) reads that published view, so the peers must
    // be seated inside a Begin/End section, which republishes once at the
    // End, and through kraftNodeForceVerify, the funnel that marks a seat
    // VERIFIED.  A bare vecPtrPush onto the live vec would leave the view
    // describing a one-member cluster.
    kraftMembershipMutateBegin(server->raft);
    for (size_t i = 1; i < peerCount; i++) {
        // kraft's own constructor, so the client is minted and released
        // by the same allocator kraft uses when it frees the node.
        kraftClient *client = kraftClientNew(server->raft, NULL);
        if (!client) {
            kraftMembershipMutateEnd(server->raft);
            fprintf(stderr, "ERROR: Failed to create kraftClient\n");
            kraftStateFree(server->raft);
            loopyPlatformDestroy(server->platform);
            free(server);
            return NULL;
        }

        // Initialize client buffer for RPC reception
        client->buf.allocated = 8192;
        client->buf.buf = calloc(1, client->buf.allocated);
        client->buf.used = 0;
        client->ip = *ips[i];

        // Create kraftNode with client
        kraftNode *node = kraftNodeNew(client);
        if (!node) {
            kraftMembershipMutateEnd(server->raft);
            fprintf(stderr, "ERROR: Failed to create kraftNode\n");
            protoKitBufferRelease(&client->buf);
            zfree(client); /* kraftClientNew's allocator */
            kraftStateFree(server->raft);
            loopyPlatformDestroy(server->platform);
            free(server);
            return NULL;
        }

        node->clusterId = cfg->clusterId;
        node->nodeId =
            ips[i]->port; // Using port as node ID (matches parseClusterPeers)
        node->runId = node->nodeId;
        node->isOurself = (node->nodeId == cfg->nodeId);

        // Seat it as a voter of the baseline configuration through the
        // funnel (marks it VERIFIED), inside the section opened above.
        kraftNodeForceVerify(_NODES_OLD(server->raft), node);

        kraftLogLine("[KRAFT]   Node %" PRIu64 " (runId=%" PRIu64
                     ", self=%d)\n",
                     node->nodeId, node->runId, node->isOurself);
    }
    kraftMembershipMutateEnd(server->raft); // publishes the seeded view once

    kraftLogLine("[KRAFT] Created %zu nodes, cluster size = %u\n", peerCount,
                 vecPtrCount(NODES_OLD_NODES(server->raft)));

    // 4. Configure kraft features
    kraftLogLine("[KRAFT] Configuring features...\n");
    server->raft->config.enablePreVote = cfg->preVoteEnabled;

    // 6. Set up log storage interface
    kraftLogLine("[KRAFT] Setting up log storage...\n");
    const kvidxAdapterInfo *adapter = kvidxGetAdapterByName("SQLite3");
    if (!adapter) {
        fprintf(stderr, "ERROR: SQLite3 adapter not found\n");
        kraftStateFree(server->raft);
        loopyPlatformDestroy(server->platform);
        free(server);
        return NULL;
    }

    server->raft->log.kvidx.interface = *adapter->iface;

    // 7. Open log storage (in-memory for testing, can use file later)
    char logPath[256];
    snprintf(logPath, sizeof(logPath), ":memory:"); // In-memory SQLite
    kraftLogLine("[KRAFT] Opening log storage (in-memory)...\n");

    const char *errMsg = NULL;
    bool openSuccess = kvidxOpen(KRAFT_ENTRIES(server->raft), logPath, &errMsg);
    if (!openSuccess) {
        fprintf(stderr, "ERROR: kvidxOpen failed: %s\n",
                errMsg ? errMsg : "unknown error");
        kraftStateFree(server->raft);
        loopyPlatformDestroy(server->platform);
        free(server);
        return NULL;
    }

    kraftLogLine("[KRAFT] Log storage opened successfully\n");

    // 8. Store back-pointer for callbacks
    server->raft->adapterState = server;

    // 9. Register kraft integration callbacks
    kraftLogLine("[KRAFT] Registering callbacks...\n");
    loopyServerRegisterKraftCallbacks(server);
    kraftLogLine("[KRAFT] Callbacks registered\n");

    // 10. Start election timer (kraft won't start automatically!)
    kraftLogLine("[KRAFT] Starting election timer...\n");
    if (server->raft->internals.timer.leaderContactTimer) {
        server->raft->internals.timer.leaderContactTimer(server->raft,
                                                         KRAFT_TIMER_START);
    }
    kraftLogLine("[KRAFT] Kraft initialization complete!\n");

    return server;
}

loopyServer *loopyServerCreateSingle(uint64_t nodeId, const char *listenAddr,
                                     int listenPort) {
    if (nodeId == 0 || !listenAddr || listenPort <= 0) {
        return NULL;
    }

    loopyServerConfig cfg;
    loopyServerConfigInit(&cfg);
    cfg.nodeId = nodeId;
    cfg.listenAddr = listenAddr;
    cfg.listenPort = listenPort;

    /* Single node - no peers */

    /* A sole voter: kraft elects it on its first election timeout, and the
     * first funnel pass after that reads the role from kraft. */
    return loopyServerCreate(&cfg);
}

void loopyServerSetStateMachine(loopyServer *server, loopyStateMachine *sm) {
    if (!server) {
        return;
    }
    server->stateMachine = sm;
}

int loopyServerRun(loopyServer *server) {
    if (!server || !server->platform) {
        return -1;
    }

    server->running = true;

    /* Notify startup */
    if (server->callback) {
        server->callback(server, LOOPY_SERVER_EVENT_STARTED, NULL,
                         server->userData);
    }

    /* Run platform */
    int result = loopyPlatformRun(server->platform);

    server->running = false;

    /* Notify shutdown */
    if (server->callback) {
        server->callback(server, LOOPY_SERVER_EVENT_STOPPED, NULL,
                         server->userData);
    }

    return result;
}

void loopyServerStop(loopyServer *server) {
    if (!server || !server->platform) {
        return;
    }
    loopyPlatformStop(server->platform);
}

void loopyServerDestroy(loopyServer *server) {
    if (!server) {
        return;
    }

    /* Every pending record is freed without its callback: the loop has
     * stopped, so no answer can be delivered, and no completion runs after
     * this point. */
    while (server->writes) {
        PendingWrite *w = server->writes;
        server->writes = w->next;
        loopyServerWriteFree(w);
    }
    while (server->reads) {
        PendingRead *r = server->reads;
        server->reads = r->next;
        free(r);
    }

    // Clean up kraft Raft state
    if (server->raft) {
        // Close log storage
        kvidxClose(KRAFT_ENTRIES(server->raft));

        // Free kraft state
        kraftStateFree(server->raft);
        server->raft = NULL;
    }

    if (server->platform) {
        loopyPlatformDestroy(server->platform);
    }

    free(server);
}

/* ============================================================================
 * Command Submission
 * ============================================================================
 */

uint64_t loopyServerSubmit(loopyServer *server, const void *data, size_t len,
                           loopyCommandCallback *cb, void *userData) {
    if (!server || !server->raft || !data || len == 0) {
        return 0;
    }
    kraftState *raft = server->raft;

    /* kraft's role, never the cache: a pass of the funnel may have stepped
     * this node down since the cache was written. */
    if (!IS_LEADER(raft->self)) {
        server->stats.commandsRejected++;
        return 0;
    }

    uint64_t index = 0;
    kraftRpc rpc = {0};
    if (kraftRpcPopulateEntryAppend(
            raft, &rpc, KRAFT_STORAGE_CMD_APPEND_ENTRIES, data, len)) {
        /* THE RECORD EXISTS BEFORE THE ACT THAT CAN APPLY IT.  The mint is
         * the durable maximum plus one, and currentIndex is that durable
         * tail between owner acts, so the entry's index is currentIndex + 1;
         * its term is the mint's leadership stamp (leaderTerm, the live
         * term only when leaderTerm is unset).  A sole voter commits and
         * applies inside the send, and the apply hook finds this record by
         * index and term. */
        const uint64_t expected = kraftNodeCurrentIndexRelaxed(raft->self) + 1;
        const kraftTerm term = raft->self->consensus.leaderTerm
                                   ? raft->self->consensus.leaderTerm
                                   : kraftNodeTermRelaxed(raft->self);
        PendingWrite *w = NULL;
        bool registered = true;
        if (cb) {
            w = loopyServerWriteAdd(server, expected, term, cb, userData);
            registered = w != NULL;
        }

        bool appended = false;
        if (registered) {
            const bool sent = kraftRpcLeaderSendRpc(raft, &rpc);
            /* After the send the tail names the appended entry; any other
             * tail means nothing was appended (kraft restates currentIndex
             * from storage on every refusal), so the record goes before a
             * later mint can reuse its index. */
            kraftRpcUniqueIndex tailIndex = 0;
            kraftTerm tailTerm = 0;
            kraftNodeLogTailLoad(raft->self, &tailIndex, &tailTerm);
            appended = sent && tailIndex == expected;
        }
        if (rpc.entry) {
            raft->internals.entry.release(&rpc);
        }
        if (appended) {
            index = expected;
        } else if (w) {
            loopyServerWriteRemove(server, w);
        }
    }

    if (index) {
        server->stats.commandsSubmitted++;
    } else {
        server->stats.commandsRejected++;
    }

    loopyServerSyncStateFromKraft(server);
    return index;
}

bool loopyServerIsLeader(const loopyServer *server) {
    if (!server || !server->raft) {
        return false;
    }
    return IS_LEADER(server->raft->self);
}

loopyServerRole loopyServerGetRole(const loopyServer *server) {
    if (!server) {
        return LOOPY_SERVER_ROLE_FOLLOWER;
    }
    return server->role;
}

uint64_t loopyServerGetLeaderId(const loopyServer *server) {
    if (!server || !server->raft) {
        return 0;
    }
    kraftNodeId leaderId = 0;
    (void)kraftLeaderIdSnapshot(server->raft, &leaderId);
    return leaderId;
}

void loopyServerSetResumeCallback(loopyServer *server,
                                  loopyServerResumeCallback *cb,
                                  void *userData) {
    if (!server) {
        return;
    }
    server->resume = cb;
    server->resumeUserData = cb ? userData : NULL;
}

/* ============================================================================
 * Read Queries
 * ============================================================================
 */

bool loopyServerReadLinearizable(loopyServer *server, loopyReadCallback *cb,
                                 void *userData) {
    if (!server || !server->raft || !cb) {
        return false;
    }

    PendingRead *r = calloc(1, sizeof(*r));
    if (!r) {
        return false;
    }
    r->cb = cb;
    r->userData = userData;
    r->arm = LOOPY_READ_ARMING;
    /* THE READ WINDOW IS KRAFT'S, ON KRAFT'S CLOCK: the same window kraft's
     * own sweep and its forward nesting use. */
    r->deadlineMs =
        kraftStateNowMs(server->raft) + KRAFT_READINDEX_TIMEOUT(server->raft);

    PendingRead **pp = &server->reads;
    while (*pp) {
        pp = &(*pp)->next;
    }
    *pp = r;
    server->stats.readsParked++;

    /* The funnel drives it now (a nested call returns at once, and the
     * running pass drives it). */
    loopyServerSyncStateFromKraft(server);
    return true;
}

/* ============================================================================
 * Properties
 * ============================================================================
 */

uint64_t loopyServerGetNodeId(const loopyServer *server) {
    if (!server) {
        return 0;
    }
    return server->nodeId;
}

uint64_t loopyServerGetClusterId(const loopyServer *server) {
    if (!server) {
        return 0;
    }
    return server->clusterId;
}

uint64_t loopyServerGetTerm(const loopyServer *server) {
    if (!server) {
        return 0;
    }
    return server->term;
}

uint64_t loopyServerGetCommitIndex(const loopyServer *server) {
    if (!server) {
        return 0;
    }
    return server->commitIndex;
}

uint64_t loopyServerGetLastApplied(const loopyServer *server) {
    if (!server) {
        return 0;
    }
    return server->lastApplied;
}

loopyPlatform *loopyServerGetPlatform(const loopyServer *server) {
    if (!server) {
        return NULL;
    }
    return server->platform;
}

void *loopyServerGetUserData(const loopyServer *server) {
    if (!server) {
        return NULL;
    }
    return server->userData;
}

void loopyServerSetUserData(loopyServer *server, void *userData) {
    if (!server) {
        return;
    }
    server->userData = userData;
}

void loopyServerSetCallback(loopyServer *server, loopyServerCallback *callback,
                            void *userData) {
    if (!server) {
        return;
    }
    server->callback = callback;
    server->userData = userData;
}

void loopyServerGetStats(const loopyServer *server, loopyServerStats *stats) {
    if (!stats) {
        return;
    }

    if (!server) {
        memset(stats, 0, sizeof(*stats));
        return;
    }

    *stats = server->stats;
}

/* ============================================================================
 * Cluster Management
 * ============================================================================
 */

bool loopyServerAddNode(loopyServer *server, uint64_t nodeId, const char *addr,
                        int port) {
    if (!server || nodeId == 0 || !addr || port <= 0) {
        return false;
    }

    /* Only leader can modify membership */
    if (!loopyServerIsLeader(server)) {
        return false;
    }

    /* NOT IMPLEMENTED.  A member is added through kraft's membership
     * change (kraftSubmitMembershipChange), which this example does not
     * wire.  It used to connect to the address and report success, telling
     * the client a member was added when the configuration was unchanged. */
    (void)nodeId;
    (void)addr;
    (void)port;
    return false;
}

bool loopyServerRemoveNode(loopyServer *server, uint64_t nodeId) {
    if (!server || nodeId == 0) {
        return false;
    }

    /* Only leader can modify membership */
    if (!loopyServerIsLeader(server)) {
        return false;
    }

    /* NOT IMPLEMENTED, for the same reason as loopyServerAddNode.  It used
     * to drop the connection and report success while the member stayed in
     * the configuration. */
    (void)nodeId;
    return false;
}

bool loopyServerTransferLeadership(loopyServer *server, uint64_t nodeId) {
    if (!server) {
        return false;
    }

    /* Must be leader to transfer */
    if (!loopyServerIsLeader(server)) {
        return false;
    }

    /* NOT IMPLEMENTED: kraft's leadership transfer (leadershipTransfer.h)
     * is not wired into this example. */
    (void)nodeId;
    return false;
}

/* ============================================================================
 * Internal: Platform Callback
 * ============================================================================
 */

static void platformCallback(loopyPlatform *platform, loopyPlatformEvent event,
                             loopySession *session, const void *data,
                             size_t len, void *userData) {
    loopyServer *server = (loopyServer *)userData;
    (void)platform;
    (void)session;
    (void)data;
    (void)len;

    switch (event) {
    case LOOPY_PLATFORM_EVENT_STARTED:
        /* Platform started */
        break;

    case LOOPY_PLATFORM_EVENT_STOPPED:
        /* Platform stopped */
        break;

    case LOOPY_PLATFORM_EVENT_PEER_JOINED:
        /* Peer connected and verified */
        if (server->callback) {
            server->callback(server, LOOPY_SERVER_EVENT_PEER_ADDED, session,
                             server->userData);
        }
        break;

    case LOOPY_PLATFORM_EVENT_PEER_LEFT:
        /* Peer disconnected */
        if (server->callback) {
            server->callback(server, LOOPY_SERVER_EVENT_PEER_REMOVED, session,
                             server->userData);
        }
        break;

    case LOOPY_PLATFORM_EVENT_MESSAGE:
        /* RPC message received from peer - route to kraft consensus */
        if (server->raft && session && data && len > 0) {
            // Get peer node ID from session
            const loopyNodeId *peerId = loopySessionGetPeerId(session);
            if (!peerId) {
                fprintf(stderr, "[RPC-RECV] No peer ID from session!\n");
                break;
            }

            fprintf(stderr, "[RPC-RECV] Got %zu bytes from node %" PRIu64 "\n",
                    len, peerId->nodeId);

            kraftNode *node =
                loopyServerFindKraftNode(server->raft, peerId->nodeId);

            if (!node) {
                fprintf(stderr,
                        "[RPC-RECV] WARNING: No kraft node for %" PRIu64 "\n",
                        peerId->nodeId);
                break;
            }

            if (node && node->client) {
                fprintf(stderr, "[RPC-RECV] Found node, adding to buffer\n");

                // Add incoming data to node's protocol buffer
                protoKitProcessPacketData(&g_loopyProtoKit_, &node->client->buf,
                                          (uint8_t *)data, len);

                fprintf(stderr, "[RPC-RECV] Processing RPCs from buffer...\n");

                // Process all complete RPCs in the buffer.  A frame the
                // codec refused for its content was consumed and the frames
                // behind it are intact, so the loop goes on to them.  Lost
                // framing ends the loop: the codec discarded the buffer,
                // and the next delivery (each carries one whole frame,
                // loopySessionSend) starts at a frame boundary again.
                kraftRpc rpc;
                memset(&rpc, 0, sizeof(rpc));
                kraftProtocolStatus protocolStatus;

                while (
                    (protocolStatus =
                         server->raft->internals.protocol.populateRpcFromClient(
                             server->raft, node, &rpc)) !=
                    KRAFT_PROTOCOL_STATUS_NO_RPC) {
                    if (protocolStatus == KRAFT_PROTOCOL_STATUS_PARSE_ERROR) {
                        kraftLogLine("[RPC-RECV] a frame from node %" PRIu64
                                     " was refused for its content and "
                                     "skipped\n",
                                     peerId->nodeId);
                        memset(&rpc, 0, sizeof(rpc));
                        continue;
                    }
                    if (protocolStatus != KRAFT_PROTOCOL_STATUS_RPC_POPULATED) {
                        kraftLogLine("[RPC-RECV] the framing from node %" PRIu64
                                     " was lost; its buffered bytes were "
                                     "discarded\n",
                                     peerId->nodeId);
                        break;
                    }
                    fprintf(stderr, "[RPC-RECV] Got complete RPC, cmd=%u\n",
                            rpc.cmd);

                    // CRITICAL: Set source node for RPC replies
                    rpc.src = node;

                    // Process RPC through kraft consensus engine
                    kraftRpcStatus rpcStatus;
                    fprintf(stderr, "[RPC-RECV] Calling kraftRpcProcess...\n");
                    if (!kraftRpcProcess(server->raft, &rpc, &rpcStatus)) {
                        fprintf(stderr,
                                "[RPC-RECV] RPC processing returned false, "
                                "status=%u\n",
                                rpcStatus);
                    }

                    // The decoded entry payload is ours (the wire codec
                    // copied it out of the receive buffer): release it
                    // once kraft has processed the frame.
                    if (rpc.entry) {
                        server->raft->internals.entry.release(&rpc);
                    }

                    // The funnel follows the call whatever it returned: a
                    // frame kraft refused can still have moved its role,
                    // its term or a forwarded read's reply.
                    loopyServerSyncStateFromKraft(server);

                    // Prepare for next RPC
                    memset(&rpc, 0, sizeof(rpc));
                }

                fprintf(stderr, "[RPC-RECV] Done processing all RPCs\n");
            }
        }
        break;

    case LOOPY_PLATFORM_EVENT_TIMER:
        /* Timer fired - trigger kraft consensus */
        if (data && server->raft) {
            loopyTimerType timerType = *(loopyTimerType *)data;

            if (timerType == LOOPY_TIMER_ELECTION) {
                server->stats.electionTimeouts++;
                fprintf(stderr,
                        "[TIMER] ELECTION timeout fired, calling vote\n");
                // Trigger kraft election (will use pre-vote if enabled)
                if (server->raft->internals.election.vote) {
                    bool result =
                        server->raft->internals.election.vote(server->raft);
                    fprintf(stderr, "[TIMER] Vote returned %d\n", result);
                    loopyServerSyncStateFromKraft(server);
                }

            } else if (timerType == LOOPY_TIMER_HEARTBEAT) {
                fprintf(stderr, "[TIMER] HEARTBEAT timer fired\n");
                // Trigger kraft heartbeat (leader only)
                if (server->raft->internals.election.sendHeartbeat) {
                    server->raft->internals.election.sendHeartbeat(
                        server->raft);
                    loopyServerSyncStateFromKraft(server);
                }

            } else if (timerType == LOOPY_TIMER_ELECTION_BACKOFF) {
                // Retry election after backoff
                if (server->raft->internals.election.vote) {
                    server->raft->internals.election.vote(server->raft);
                    loopyServerSyncStateFromKraft(server);
                }
            }
        }
        break;
    }
}
