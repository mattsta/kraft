/* kraftSim — randomized consistency simulator over the kraftTest harness.
 *
 * WHAT IT ADDS OVER THE OTHER FUZZERS
 *
 * The kraft-fuzz family checks the Raft safety invariants on a fixed
 * membership.  kraft's reworked core is mostly about what happens when
 * membership MOVES (joint consensus, learners, rollback) and when state is
 * READ FROM OTHER THREADS (published views, reader holds).  This tool
 * drives both, and checks what an embedder actually relies on rather than
 * only the internal invariants:
 *
 *   1. MEMBERSHIP CHURN.  The leader is asked, through the real
 *      kraftSubmitMembershipChange API, to add or remove one member at a
 *      time (sometimes itself) while crashes, partitions, drops and
 *      delays continue.  Every submit outcome is counted.
 *
 *   2. ACKNOWLEDGED-WRITE LINEARIZABILITY.  Every write carries a unique
 *      payload.  A write is ACKNOWLEDGED when the node that accepted it
 *      reports commitIndex >= its index while its log still holds the
 *      write's term there (Log Matching: same (index, term) is the same
 *      entry).  At the end the cluster is healed and settled, and:
 *        - DURABILITY: every acknowledged write is present, byte-for-byte,
 *          at its index on every member that committed that index;
 *        - REAL-TIME ORDER: if write A was acknowledged before write B was
 *          submitted, A's index is below B's (linearizability of a log of
 *          writes: the order is the index order, and it respects real
 *          time);
 *        - EXACTLY-ONCE: no payload appears at two indices;
 *        - LIVENESS: after a full heal the final members commit a fresh
 *          write within the settle window.
 *
 *   3. OFF-THREAD READERS (--readers N).  N threads continuously call the
 *      read APIs kraft documents as safe off the state's owner thread
 *      (published membership view, configuration epoch, membership
 *      generation, joint-open, leader id snapshot, relaxed commit /
 *      applied / term loads, log entry lookups under logReadLock) while
 *      the simulation mutates the states.  They check monotonicity of
 *      what must be monotone (membership generation, commitIndex,
 *      lastApplied — there are no restarts here).  Run under the tsan
 *      profile to find data races in those contracts.
 *
 *   4. REMOVED NODES RETIRE.  After the settle, every node outside the
 *      leader's final baseline that is not crashed or paused must be
 *      ineligible to campaign, or the run fails; the simulation's
 *      directory names the current leader to every node, so a node whose
 *      own view names no final member still asks one and is told.  A
 *      node outside it that holds the leader's final configuration entry
 *      itself (its epoch and digest) must have retired on the first name
 *      (the harness's self-retire level), and so must a node whose own
 *      epoch lies under the leader's committed term.
 *
 *   5. A LEADER WITHOUT CONTACT STEPS DOWN.  After every step, a
 *      non-crashed leader whose contact survey (kraftQuorumSurveyContact,
 *      check-quorum's own verdict over one election maximum) reads no
 *      majority must not still lead at that term more than one election
 *      maximum after the survey first read so: check-quorum deposes it at
 *      its first beat past the window.  A majority reading, a new term or
 *      a lost seat clears the watch.  The simulator never arms the
 *      check-quorum hold.
 *
 * Every simulation decision draws from the harness RNG (testRandom), and
 * reader threads never draw from it.  One virtual clock drives every
 * state, kraft's core included, so a seed replays exactly on the same
 * build; runs with readers vary only in what the readers observe.
 *
 * Exit status: 0 all checks passed, 1 a check failed, 2 usage error.
 */

#include "kraftTest.h"

#include "kraft.h"
#include "rpc.h"

#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ====================================================================
 * Configuration and results
 * ==================================================================== */

typedef struct simConfig {
    uint32_t nodes;          /* cluster positions (universe of members) */
    uint64_t ops;            /* simulation steps */
    uint64_t seed;           /* harness RNG seed */
    uint32_t readers;        /* off-thread reader threads */
    uint32_t churnPct;       /* weight of membership-change steps */
    uint32_t faultPct;       /* weight of crash/recover/partition steps */
    uint32_t minMembers;     /* never shrink the configuration below this */
    uint64_t settleUs;       /* virtual time allowed for final convergence */
    uint64_t checkEvery;     /* invariant check cadence, in steps */
    bool dropUnknownMembers; /* transport fault: a node sends nothing to a
                              * member it did not hold before the fold
                              * that named it (simSendRpc) */
    uint64_t selftestDivergenceAt; /* self-test: seat a phantom voter on one
                                    * node at this step; View Agreement must
                                    * catch it (0: off) */
    int unnameableMember; /* identity fault: position whose member record
                           * one other node cannot name (-1: none) */
    bool verbose;
    const char *jsonPath;
} simConfig;

typedef enum simWriteState {
    SIM_WRITE_PENDING = 0,
    SIM_WRITE_ACKED,
    SIM_WRITE_SUPERSEDED, /* another entry committed at its index */
} simWriteState;

typedef struct simWrite {
    uint64_t seq;
    kraftRpcUniqueIndex idx;
    kraftTerm term;
    uint32_t origin; /* position of the node that accepted it */
    uint64_t submitUs;
    uint64_t ackUs;
    simWriteState state;
} simWrite;

typedef struct simStats {
    uint64_t steps;
    uint64_t submitsTried;
    uint64_t submitsAccepted;
    uint64_t acked;
    uint64_t superseded;
    uint64_t pendingAtEnd;
    uint64_t crashes;
    uint64_t recoveries;
    uint64_t partitions;
    uint64_t heals;
    uint64_t invariantChecks;
    uint64_t membershipTried;
    uint64_t membershipOutcome[16];
    uint64_t readerIterations;
    uint64_t maxCommitIndex;
    uint64_t unreachableSends;     /* sends the transport fault refused */
    uint64_t configRefusedAtStart; /* kraftConfigPayloadRefusedTotal() then */
    bool divergenceInjected;
    bool divergenceDetected;
    /* THE SETTLE'S REMOVED NODES (simSettleRemoved): nodes outside the
     * leader's final baseline, not crashed, at the settle's end. */
    uint64_t removedQuiet;      /* ineligible: folded its removal or latched */
    uint64_t removedHeldTheEnd; /* held the final entry itself, retired */
    uint64_t settleWindowOpen;  /* the leader's final view was not a
                                 * baseline, so no node was judged */
} simStats;

#define SIM_MAX_FAILURES 32

typedef struct simFailures {
    uint32_t count;
    char what[SIM_MAX_FAILURES][256];
} simFailures;

/* ====================================================================
 * Shared state for the run
 * ==================================================================== */

enum { SIM_TRACE_POINTS = 64 };

typedef struct simRun {
    simConfig cfg;
    testCluster *cluster;
    simWrite *writes;
    uint64_t writeCount;
    uint64_t writeCap;
    simStats stats;
    simFailures failures;
    pthread_mutex_t failLock;

    /* reader threads */
    atomic_bool stopReaders;
    atomic_uint_fast64_t readerIterations;

    /* THE CHECK-QUORUM WATCH (header, item 5), one per position: the
     * term at which the position's survey first read no majority while
     * it led, and the virtual time of that first reading. */
    struct simContactWatch {
        bool armed;
        kraftTerm term;
        uint64_t sinceUs;
    } *contactWatch;

    /* THE TRAJECTORY, for replay comparison across builds and variants
     * (kraft-validate determinism): at SIM_TRACE_POINTS evenly spaced
     * steps, and once after the settle, one digest of every node's state
     * (simStateDigest).  The final digests show THAT two replays of a
     * seed differ; the first differing trace point shows WHERE, and
     * catches a difference that converges again before the end. */
    struct simTracePoint {
        uint64_t step;
        uint64_t us; /* the virtual clock */
        uint64_t digest;
    } trace[SIM_TRACE_POINTS + 1];
    uint32_t traceCount;
    uint64_t traceEvery;
} simRun;

/* ====================================================================
 * THE TRANSPORT FAULT (--drop-unknown-members)
 *
 * A node's transport cannot reach a member it did not hold before the
 * fold that named it: while a round is open on the sending node, it
 * sends nothing to a member that round added — one in its NODES_NEW and
 * not in its NODES_OLD (a table object is in no run, so the fault never
 * refuses a probe to one).  The member is still seated by kraft, so
 * it counts in every quorum, tally and commit denominator on that node
 * and is credited nothing from it: the posture an embedder whose
 * connect fails produces.  Once the round's END commits on the node the
 * member is in its baseline and is reached again.
 * ==================================================================== */
static kraftSendRpcFn *simInnerSend = NULL;
static simRun *simFaultRun = NULL;
/* THE FAULT HEALS WITH EVERYTHING ELSE.  It models connects that have not
 * come up; a full heal (simSettle) is where they do.  Left on, it is a
 * permanent one-way partition on links an election may need, and Raft
 * promises liveness only once connectivity returns, so the liveness check
 * would be demanding something no correct implementation provides. */
static bool simFaultLive = false;

static bool simMemberAddedByOpenRound(kraftState *state, kraftNode *node) {
    kraftMembershipReadBegin(state);
    const bool added = node && node != state->self &&
                       vecPtrContains(NODES_NEW_NODES(state), node) &&
                       !vecPtrContains(NODES_OLD_NODES(state), node);
    kraftMembershipReadEnd(state);
    return added;
}

static bool simSendRpc(kraftState *state, kraftRpc *rpc, uint8_t *buf,
                       uint64_t len, kraftNode *node) {
    if (simFaultLive && simMemberAddedByOpenRound(state, node)) {
        simFaultRun->stats.unreachableSends++;
        /* Sent into nothing, as a connect that never came up: the frame
         * is not refused to the sender, it simply never arrives. */
        return true;
    }
    return simInnerSend(state, rpc, buf, len, node);
}

/* ====================================================================
 * THE IDENTITY FAULT (--unnameable-member P)
 *
 * One node's identity derivation (config.nodeIdForEndpoint) cannot name
 * the member at position P: it returns 0, the unset id, for that
 * member's endpoint.  It models an embedder whose endpoint-to-id mapping
 * has a gap or a bug on one host.  kraft's contract for this is that an
 * entry a state cannot name whole "seats nothing and decides nothing"
 * there (kraftConfigPayloadRefusedTotal): that node keeps its previous
 * configuration, and every safety invariant must still hold.  The fault
 * is installed after the genesis fold, so it bites on the first
 * membership change that names P.  The impaired node is position
 * (P + 1) % nodes.
 * ==================================================================== */
static kraftNodeId simUnnameableId = 0;

static kraftNodeId simNodeIdForEndpointImpaired(const char *host,
                                                size_t hostLen, int port) {
    const kraftNodeId id = testNodeIdForEndpoint(host, hostLen, port);
    return id == simUnnameableId ? 0 : id;
}

static uint32_t simImpairedPosition(const simRun *run) {
    return ((uint32_t)run->cfg.unnameableMember + 1) % run->cluster->nodeCount;
}

static void simInstallIdentityFault(simRun *run) {
    simUnnameableId =
        testClusterNodeId(run->cluster, (uint32_t)run->cfg.unnameableMember);
    kraftState *impaired = run->cluster->nodes[simImpairedPosition(run)].state;
    impaired->config.nodeIdForEndpoint = simNodeIdForEndpointImpaired;
}

static void simInstallTransportFault(simRun *run) {
    simFaultRun = run;
    simFaultLive = true;
    for (uint32_t i = 0; i < run->cluster->nodeCount; i++) {
        kraftState *state = run->cluster->nodes[i].state;
        simInnerSend = state->internals.rpc.sendRpc;
        state->internals.rpc.sendRpc = simSendRpc;
    }
}

static void simFail(simRun *run, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void simFail(simRun *run, const char *fmt, ...) {
    pthread_mutex_lock(&run->failLock);
    if (run->failures.count < SIM_MAX_FAILURES) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(run->failures.what[run->failures.count],
                  sizeof(run->failures.what[0]), fmt, ap);
        va_end(ap);
        fprintf(stderr, "[SIM] FAILURE: %s\n",
                run->failures.what[run->failures.count]);
    }
    run->failures.count++;
    pthread_mutex_unlock(&run->failLock);
}

static bool simFailed(simRun *run) {
    pthread_mutex_lock(&run->failLock);
    const bool failed = run->failures.count > 0;
    pthread_mutex_unlock(&run->failLock);
    return failed;
}

/* ====================================================================
 * Payloads
 * ==================================================================== */

static int simPayload(const simRun *run, uint64_t seq, char *buf, size_t len) {
    return snprintf(buf, len, "sim:%" PRIu64 ":%" PRIu64, run->cfg.seed, seq);
}

/* Parse a payload this run wrote; false for anything else (config
 * entries, no-ops, genesis). */
static bool simPayloadSeq(const simRun *run, const uint8_t *data, size_t len,
                          uint64_t *seq) {
    char prefix[48];
    const int plen =
        snprintf(prefix, sizeof(prefix), "sim:%" PRIu64 ":", run->cfg.seed);
    if (!data || len <= (size_t)plen || len > 64 ||
        memcmp(data, prefix, (size_t)plen) != 0) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = (size_t)plen; i < len; i++) {
        if (data[i] < '0' || data[i] > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(data[i] - '0');
    }
    *seq = v;
    return true;
}

/* ====================================================================
 * Cluster helpers
 * ==================================================================== */

static uint32_t simCrashedCount(const simRun *run) {
    uint32_t n = 0;
    for (uint32_t p = 0; p < run->cluster->nodeCount; p++) {
        n += run->cluster->nodes[p].crashed ? 1 : 0;
    }
    return n;
}

/* Position of the node with id `id`, or UINT32_MAX. */
static uint32_t simPositionOf(const simRun *run, uint64_t id) {
    for (uint32_t p = 0; p < run->cluster->nodeCount; p++) {
        if (testClusterNodeId(run->cluster, p) == id) {
            return p;
        }
    }
    return UINT32_MAX;
}

/* The baseline membership as the leader's published view states it, as a
 * bitmask over positions.  Owner thread. */
static uint32_t simMembersOf(const simRun *run, kraftState *st) {
    uint32_t mask = 0;
    KRAFT_MEMBERSHIP_HOLD(hold, st);
    const size_t rows = kraftMembershipHoldRows(&hold);
    for (size_t r = 0; r < rows && r < hold.view->oldCount; r++) {
        const uint32_t p = simPositionOf(run, hold.view->members[r].nodeId);
        if (p != UINT32_MAX) {
            mask |= 1u << p;
        }
    }
    return mask;
}

static uint32_t simPopcount(uint32_t m) {
    return (uint32_t)__builtin_popcount(m);
}

/* ====================================================================
 * Operations
 * ==================================================================== */

static void simRecordWrite(simRun *run, uint64_t seq, uint32_t origin,
                           kraftRpcUniqueIndex idx, kraftTerm term) {
    if (run->writeCount == run->writeCap) {
        run->writeCap = run->writeCap ? run->writeCap * 2 : 1024;
        run->writes = zrealloc(run->writes, run->writeCap * sizeof(simWrite));
    }
    run->writes[run->writeCount++] = (simWrite){
        .seq = seq,
        .idx = idx,
        .term = term,
        .origin = origin,
        .submitUs = run->cluster->currentTime,
        .state = SIM_WRITE_PENDING,
    };
}

static void simSubmit(simRun *run) {
    const uint32_t leader = testClusterGetLeader(run->cluster);
    run->stats.submitsTried++;
    if (leader == UINT32_MAX) {
        return;
    }
    kraftState *st = run->cluster->nodes[leader].state;
    const uint64_t seq = run->stats.submitsTried;
    char buf[64];
    const int len = simPayload(run, seq, buf, sizeof(buf));
    const kraftRpcUniqueIndex before = kraftNodeCurrentIndexRelaxed(st->self);
    if (!testClusterSubmitCommand(run->cluster, buf, (size_t)len)) {
        return;
    }
    const kraftRpcUniqueIndex idx = kraftNodeCurrentIndexRelaxed(st->self);
    if (idx <= before) {
        return; /* accepted but not appended here: nothing to track */
    }
    run->stats.submitsAccepted++;
    simRecordWrite(run, seq, leader, idx, kraftNodeTermRelaxed(st->self));
}

/* Advance acknowledgements: a pending write is ACKED when its origin node
 * has committed its index while still holding the write's term there; it
 * is SUPERSEDED when the origin committed a different entry there. */
static void simAdvanceAcks(simRun *run) {
    for (uint64_t i = 0; i < run->writeCount; i++) {
        simWrite *w = &run->writes[i];
        if (w->state != SIM_WRITE_PENDING) {
            continue;
        }
        kraftState *st = run->cluster->nodes[w->origin].state;
        if (kraftStateCommitIndexRelaxed(st) < w->idx) {
            continue;
        }
        kraftTerm t = 0;
        uint64_t cmd = 0;
        if (kraftLogReadEntryTermCmd(st, w->idx, &t, &cmd) != KVIDX_OK) {
            /* compacted, not held, or a failed read: undecided from here */
            continue;
        }
        if (t == w->term) {
            w->state = SIM_WRITE_ACKED;
            w->ackUs = run->cluster->currentTime;
            run->stats.acked++;
        } else {
            w->state = SIM_WRITE_SUPERSEDED;
            run->stats.superseded++;
        }
    }
}

static void simCrashOrRecover(simRun *run) {
    testCluster *c = run->cluster;
    const uint32_t p = (uint32_t)testRandom(0, c->nodeCount - 1);
    if (c->nodes[p].crashed) {
        testNodeRecover(c, p);
        run->stats.recoveries++;
        return;
    }
    /* Keep a majority of the universe alive. */
    if (simCrashedCount(run) + 1 > (c->nodeCount - 1) / 2) {
        return;
    }
    testNodeCrash(c, p);
    run->stats.crashes++;
}

static void simPartitionOrHeal(simRun *run) {
    testCluster *c = run->cluster;
    if (c->network.mode == TEST_NETWORK_PARTITIONED || testRandom(0, 2) == 0) {
        testNetworkHeal(c);
        run->stats.heals++;
        return;
    }
    uint32_t g1[TEST_MAX_NODES], g2[TEST_MAX_NODES];
    uint32_t n1 = 0, n2 = 0;
    const uint32_t minority = (uint32_t)testRandom(1, (c->nodeCount - 1) / 2);
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        if (n1 < minority && testRandom(0, 1) == 0) {
            g1[n1++] = p;
        } else {
            g2[n2++] = p;
        }
    }
    if (n1 == 0 || n2 == 0) {
        return;
    }
    testNetworkPartition(c, g1, n1, g2, n2);
    run->stats.partitions++;
}

static void simNetworkWeather(simRun *run) {
    testCluster *c = run->cluster;
    switch (testRandom(0, 2)) {
    case 0:
        testNetworkSetDropRate(c, (double)testRandom(0, 20) / 100.0);
        break;
    case 1:
        testNetworkSetDelay(c, testRandom(0, 2000), testRandom(2000, 40000));
        break;
    default:
        testNetworkSetDropRate(c, 0.0);
        testNetworkSetDelay(c, 0, 1000);
        break;
    }
}

static void simMembershipChange(simRun *run) {
    testCluster *c = run->cluster;
    const uint32_t leader = testClusterGetLeader(c);
    if (leader == UINT32_MAX) {
        return;
    }
    kraftState *st = c->nodes[leader].state;
    const uint32_t current = simMembersOf(run, st);
    if (current == 0) {
        return;
    }

    uint32_t next = current;
    const uint32_t count = simPopcount(current);
    const bool canShrink = count > run->cfg.minMembers;
    const bool canGrow = count < c->nodeCount;
    const bool shrink = canShrink && (!canGrow || testRandom(0, 1) == 0);
    if (!canShrink && !canGrow) {
        return;
    }
    if (shrink) {
        /* Remove one member; the leader itself one time in eight. */
        uint32_t victim;
        if (testRandom(0, 7) == 0) {
            victim = leader;
        } else {
            do {
                victim = (uint32_t)testRandom(0, c->nodeCount - 1);
            } while (!(current & (1u << victim)));
        }
        next &= ~(1u << victim);
    } else {
        uint32_t add;
        do {
            add = (uint32_t)testRandom(0, c->nodeCount - 1);
        } while (current & (1u << add));
        next |= 1u << add;
    }

    kraftIp all[TEST_MAX_NODES];
    testClusterMemberIps(c->nodeCount, c->idBase, all);
    kraftIp chosen[TEST_MAX_NODES];
    size_t n = 0;
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        if (next & (1u << p)) {
            chosen[n++] = all[p];
        }
    }
    flex *payload = testNetEncodeFlex(chosen, n);
    if (!payload) {
        simFail(run, "could not encode a %zu-member configuration", n);
        return;
    }
    const kraftMembershipSubmitOutcome o = kraftSubmitMembershipChange(
        st, (const uint8_t *)payload, flexBytes(payload));
    flexFree(payload);
    run->stats.membershipTried++;
    if ((unsigned)o < 16) {
        run->stats.membershipOutcome[o]++;
    }
    if (run->cfg.verbose) {
        printf("[SIM] t=%" PRIu64
               " membership %s %u -> %u members: outcome %d\n",
               c->currentTime, shrink ? "shrink" : "grow", count,
               simPopcount(next), (int)o);
    }
}

static const char *simRoleName(kraftRole role) {
    switch (role) {
    case KRAFT_LEADER:
        return "LEADER";
    case KRAFT_CANDIDATE:
        return "CANDIDATE";
    case KRAFT_PRE_CANDIDATE:
        return "PRE-CANDIDATE";
    case KRAFT_FOLLOWER:
        return "FOLLOWER";
    default:
        return "?";
    }
}

/* FORENSICS: everything an implementer needs to judge a violation, for
 * every node, at the instant it was detected.  Owner thread. */
static void simDumpCluster(const simRun *run, FILE *out) {
    testCluster *c = run->cluster;
    fprintf(out,
            "[SIM] ---- cluster state at step %" PRIu64 " t=%" PRIu64
            "us (seed %" PRIu64 ") ----\n",
            run->stats.steps, c->currentTime, run->cfg.seed);
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        kraftState *st = c->nodes[p].state;
        kraftTerm tailTerm = 0;
        uint64_t tailCmd = 0;
        const kraftRpcUniqueIndex tail = kraftNodeCurrentIndexRelaxed(st->self);
        /* A diagnostic line: an unread tail term prints as 0. */
        (void)kraftLogReadEntryTermCmd(st, tail, &tailTerm, &tailCmd);
        kraftNodeId leaderId = 0;
        const bool knowsLeader = kraftLeaderIdSnapshot(st, &leaderId);
        fprintf(out,
                "[SIM]  pos=%u id=%" PRIu64 " %s role=%s term=%" PRIu64
                " votedFor=%" PRIu64 " commit=%" PRIu64 " applied=%" PRIu64
                " tail=%" PRIu64 "@t%" PRIu64 " leader=%s%" PRIu64 "\n",
                p, testClusterNodeId(c, p),
                c->nodes[p].crashed ? "CRASHED" : "live",
                simRoleName(kraftNodeRoleRelaxed(st->self)),
                kraftNodeTermRelaxed(st->self), (uint64_t)KRAFT_VOTED_FOR(st),
                kraftStateCommitIndexRelaxed(st),
                kraftStateLastAppliedRelaxed(st), tail, tailTerm,
                knowsLeader ? "" : "none/", knowsLeader ? leaderId : 0);

        KRAFT_MEMBERSHIP_HOLD(hold, st);
        if (!hold.view) {
            fprintf(out, "[SIM]      view: none published\n");
            continue;
        }
        const kraftMembershipView *v = hold.view;
        fprintf(out,
                "[SIM]      view gen=%" PRIu64 " epoch=(t%" PRIu64 ",i%" PRIu64
                ") joint start=%" PRIu64 " end=%" PRIu64 " old=[",
                v->generation, v->viewConfigEpochTerm, v->viewConfigEpochIndex,
                v->jointStartIndex, v->jointEndIndex);
        for (uint32_t r = 0; r < v->oldCount; r++) {
            fprintf(out, "%s%" PRIu64 "%s", r ? " " : "", v->members[r].nodeId,
                    v->members[r].role == KRAFT_MEMBER_VOTER ? "" : "(L)");
        }
        fprintf(out, "] new=[");
        for (uint32_t r = 0; r < v->newCount; r++) {
            const kraftMembershipMember *m = &v->members[v->oldCount + r];
            fprintf(out, "%s%" PRIu64 "%s", r ? " " : "", m->nodeId,
                    m->role == KRAFT_MEMBER_VOTER ? "" : "(L)");
        }
        fprintf(out, "]\n");
    }
}

/* VIEW AGREEMENT: two nodes whose published views stand at the same
 * configuration epoch hold the same configuration FOR THAT EPOCH'S ENTRY:
 * the same members with the same roles.  The epoch names a log entry, and
 * Log Matching makes that entry the same bytes everywhere, so any
 * difference means a node seated something the entry does not say
 * (the divergence behind two leaders per term).
 *
 * The comparison is of the entry's configuration, NOT of the whole view:
 * the view also carries the commit PHASE.  A node holding a round's END
 * uncommitted still shows the END window (OLD = the pre-round set, NEW =
 * the entry's set), while a node that committed it shows the closed
 * baseline (OLD = the entry's set).  Both are correct at one epoch.  So
 * the entry's configuration is NEW while a window is open at the epoch
 * and OLD once it is closed.  Owner thread; views read under their hold. */
typedef struct simViewKey {
    bool have;
    kraftTerm epochTerm;
    kraftRpcUniqueIndex epochIndex;
    bool windowOpen;
    uint64_t voters, learners; /* the entry's configuration, id bitmasks */
} simViewKey;

static uint64_t simIdBit(const simRun *run, kraftNodeId id) {
    const uint32_t p = simPositionOf(run, id);
    return p == UINT32_MAX ? (1ull << 63) : (1ull << p);
}

static simViewKey simViewKeyOf(const simRun *run, kraftState *st) {
    simViewKey k = {0};
    KRAFT_MEMBERSHIP_HOLD(hold, st);
    const kraftMembershipView *v = hold.view;
    if (!v) {
        return k;
    }
    k.have = true;
    k.epochTerm = v->viewConfigEpochTerm;
    k.epochIndex = v->viewConfigEpochIndex;
    k.windowOpen = v->jointStartIndex != 0 || v->jointEndIndex != 0;
    const uint32_t from = k.windowOpen ? v->oldCount : 0;
    const uint32_t to = k.windowOpen ? v->oldCount + v->newCount : v->oldCount;
    for (uint32_t r = from; r < to; r++) {
        const kraftMembershipMember *m = &v->members[r];
        const uint64_t bit = simIdBit(run, m->nodeId);
        *(m->role == KRAFT_MEMBER_VOTER ? &k.voters : &k.learners) |= bit;
    }
    return k;
}

static bool simViewAgreement(simRun *run) {
    testCluster *c = run->cluster;
    simViewKey keys[TEST_MAX_NODES < 64 ? TEST_MAX_NODES : 64];
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        keys[p] = simViewKeyOf(run, c->nodes[p].state);
    }
    /* A STOPPED NODE decides nothing.  kraft's contract for an entry a
     * state cannot name whole (kraftConfigPayloadRefusedTotal): it seats
     * nothing, empties its baseline and moves its epoch to that entry.
     * Such a node holds no competing configuration, so it is not compared
     * below; what must hold instead is that it never leads. */
    bool stopped[TEST_MAX_NODES < 64 ? TEST_MAX_NODES : 64] = {false};
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        const simViewKey *k = &keys[p];
        stopped[p] =
            k->have && k->epochIndex != 0 && k->voters == 0 && k->learners == 0;
        if (stopped[p] && !c->nodes[p].crashed &&
            IS_LEADER(c->nodes[p].state->self)) {
            fprintf(stderr,
                    "INVARIANT VIOLATION: View Agreement — position %u holds "
                    "no configuration at epoch (t%" PRIu64 ",i%" PRIu64
                    ") yet leads\n",
                    p, k->epochTerm, k->epochIndex);
            return false;
        }
    }
    for (uint32_t a = 0; a < c->nodeCount; a++) {
        for (uint32_t b = a + 1; b < c->nodeCount; b++) {
            const simViewKey *x = &keys[a], *y = &keys[b];
            if (stopped[a] || stopped[b]) {
                continue;
            }
            if (!x->have || !y->have || x->epochTerm != y->epochTerm ||
                x->epochIndex != y->epochIndex || x->epochIndex == 0) {
                continue;
            }
            if (x->voters != y->voters || x->learners != y->learners) {
                fprintf(stderr,
                        "INVARIANT VIOLATION: View Agreement — positions %u "
                        "and %u stand at epoch (t%" PRIu64 ",i%" PRIu64
                        ") but hold different configurations for it "
                        "(voters 0x%" PRIx64 " vs 0x%" PRIx64
                        ", learners 0x%" PRIx64 " vs 0x%" PRIx64
                        ", by position bit)\n",
                        a, b, x->epochTerm, x->epochIndex, x->voters, y->voters,
                        x->learners, y->learners);
                return false;
            }
        }
    }
    return true;
}

static bool simViewAgreementCheck(testCluster *c);
static simRun *simCheckRun = NULL;
static bool simViewAgreementCheck(testCluster *c) {
    (void)c;
    return simViewAgreement(simCheckRun);
}

/* A LOST CHAIN NEVER LEADS: no live position is LEADER while its log
 * derivation is lost (kraftStateLogDerivationLost).  Read between steps,
 * where no kraft log bracket stands. */
static bool simNoLostLeaderCheck(testCluster *c) {
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        const kraftState *s = c->nodes[p].state;
        if (!c->nodes[p].crashed && IS_LEADER(s->self) &&
            kraftStateLogDerivationLost(s)) {
            fprintf(stderr,
                    "INVARIANT VIOLATION: No Lost Leader — position %u leads "
                    "at term %" PRIu64 " with its log derivation lost\n",
                    p, (uint64_t)kraftNodeTermRelaxed(s->self));
            return false;
        }
    }
    return true;
}

static bool simCheckInvariants(simRun *run) {
    simCheckRun = run;
    testCluster *c = run->cluster;
    run->stats.invariantChecks++;
    struct {
        bool (*fn)(testCluster *);
        const char *name;
    } checks[] = {
        {testInvariantElectionSafety, "election safety"},
        {testInvariantLogMatching, "log matching"},
        {testInvariantLeaderCompleteness, "leader completeness"},
        {testInvariantStateMachineSafety, "state machine safety"},
        {simViewAgreementCheck, "view agreement"},
        {simNoLostLeaderCheck, "no lost leader"},
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        if (!checks[i].fn(c)) {
            if (checks[i].fn == simViewAgreementCheck &&
                run->stats.divergenceInjected) {
                /* The self-test's expected outcome: the checker caught
                 * the divergence it was handed. */
                run->stats.divergenceDetected = true;
                return false;
            }
            simFail(run, "%s violated at step %" PRIu64 " (t=%" PRIu64 "us)",
                    checks[i].name, run->stats.steps, c->currentTime);
            simDumpCluster(run, stderr);
            return false;
        }
    }
    return true;
}

/* SELF-TEST OF THE VIEW AGREEMENT CHECK.  Seat a voter no configuration
 * entry names into one node's baseline, through kraft's own membership
 * API, in one section — exactly what an embedder seating outside a fold
 * would do.  The node's epoch does not move, so the next View Agreement
 * check must find it disagreeing with a peer at the same epoch.  A
 * checker that cannot catch this cannot be trusted to catch two leaders
 * in one term. */
static bool simInjectViewDivergence(simRun *run) {
    testCluster *c = run->cluster;
    /* A MEANINGFUL TARGET: a node that shares its epoch with another node
     * right now, so the very next check has something to compare it
     * against.  (A fixed victim could be alone at its epoch, and its next
     * fold correctly unseats the phantom before any comparison.) */
    uint32_t victim = UINT32_MAX;
    for (uint32_t p = 0; p < c->nodeCount && victim == UINT32_MAX; p++) {
        const simViewKey kp = simViewKeyOf(run, c->nodes[p].state);
        if (!kp.have || kp.epochIndex == 0 || (kp.voters | kp.learners) == 0) {
            continue;
        }
        for (uint32_t q = 0; q < c->nodeCount; q++) {
            const simViewKey kq = simViewKeyOf(run, c->nodes[q].state);
            if (q != p && kq.have && kq.epochTerm == kp.epochTerm &&
                kq.epochIndex == kp.epochIndex && (kq.voters | kq.learners)) {
                victim = p;
                break;
            }
        }
    }
    if (victim == UINT32_MAX) {
        return false; /* try again next step */
    }
    kraftState *st = c->nodes[victim].state;
    /* Into the set that IS the epoch's configuration: NEW while a window
     * is open, the baseline otherwise (simViewKeyOf's rule). */
    const bool windowOpen = simViewKeyOf(run, st).windowOpen;
    kraftNode *phantom = kraftNodeNew(kraftClientNew(st, NULL));
    phantom->clusterId = 1;
    phantom->nodeId = 900000 + victim; /* no position derives this id */
    phantom->runId = phantom->nodeId;
    phantom->isOurself = false;
    kraftMembershipMutateBegin(st);
    kraftNodeForceVerify(windowOpen ? _NODES_NEW(st) : _NODES_OLD(st), phantom);
    kraftMembershipMutateEnd(st);
    run->stats.divergenceInjected = true;
    printf("[SIM] self-test: seated phantom voter %" PRIu64
           " in the %s set of position %u at step %" PRIu64 "\n",
           phantom->nodeId, windowOpen ? "NEW" : "baseline", victim,
           run->stats.steps);
    return true;
}

/* ====================================================================
 * Off-thread readers
 * ==================================================================== */

typedef struct simReader {
    simRun *run;
    uint32_t id;
    pthread_t thread;
} simReader;

static void *simReaderMain(void *arg) {
    simReader *rd = arg;
    simRun *run = rd->run;
    testCluster *c = run->cluster;
    uint64_t lastGen[TEST_MAX_NODES] = {0};
    kraftRpcUniqueIndex lastCommit[TEST_MAX_NODES] = {0};
    kraftRpcUniqueIndex lastApplied[TEST_MAX_NODES] = {0};
    uint64_t rng = 0x9E3779B97F4A7C15ull * (rd->id + 1);
    uint64_t iterations = 0;

    while (!atomic_load_explicit(&run->stopReaders, memory_order_acquire)) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        const uint32_t p = (uint32_t)(rng % c->nodeCount);
        kraftState *st = c->nodes[p].state;

        const uint64_t gen = kraftMembershipGeneration(st);
        if (gen < lastGen[p]) {
            simFail(run,
                    "reader %u: membership generation of node %u went "
                    "backwards (%" PRIu64 " -> %" PRIu64 ")",
                    rd->id, p, lastGen[p], gen);
        }
        lastGen[p] = gen;

        const kraftRpcUniqueIndex commit = kraftStateCommitIndexRelaxed(st);
        if (commit < lastCommit[p]) {
            simFail(run,
                    "reader %u: commitIndex of node %u went backwards "
                    "(%" PRIu64 " -> %" PRIu64 ")",
                    rd->id, p, lastCommit[p], commit);
        }
        lastCommit[p] = commit;

        const kraftRpcUniqueIndex applied = kraftStateLastAppliedRelaxed(st);
        if (applied < lastApplied[p]) {
            simFail(run,
                    "reader %u: lastApplied of node %u went backwards "
                    "(%" PRIu64 " -> %" PRIu64 ")",
                    rd->id, p, lastApplied[p], applied);
        }
        lastApplied[p] = applied;

        (void)kraftStateViewConfigEpoch(st);
        (void)kraftStateJointOpenPublished(st);
        (void)kraftNodeTermRelaxed(st->self);
        kraftNodeId leaderId = 0;
        (void)kraftLeaderIdSnapshot(st, &leaderId);

        {
            KRAFT_MEMBERSHIP_HOLD(hold, st);
            const size_t rows = kraftMembershipHoldRows(&hold);
            uint32_t voters = 0;
            for (size_t r = 0; r < rows; r++) {
                voters += hold.view->members[r].role == KRAFT_MEMBER_VOTER;
            }
            if (hold.view && hold.view->generation > gen + (1ull << 40)) {
                simFail(run, "reader %u: implausible view generation", rd->id);
            }
            (void)voters;
        }

        if (commit > 0) {
            kraftTerm t = 0;
            uint64_t cmd = 0;
            /* The reader exercises the lock and the read only; its answer
             * is not judged here. */
            (void)kraftLogReadEntryTermCmd(st, commit, &t, &cmd);
        }
        iterations++;
    }
    atomic_fetch_add(&run->readerIterations, iterations);
    return NULL;
}

/* ====================================================================
 * Final checks
 * ==================================================================== */

static int simCmpSubmit(const void *a, const void *b) {
    const simWrite *x = *(simWrite *const *)a, *y = *(simWrite *const *)b;
    return x->submitUs < y->submitUs ? -1 : x->submitUs > y->submitUs;
}

static int simCmpAck(const void *a, const void *b) {
    const simWrite *x = *(simWrite *const *)a, *y = *(simWrite *const *)b;
    return x->ackUs < y->ackUs ? -1 : x->ackUs > y->ackUs;
}

/* Real-time order: for acked A, B with A.ack < B.submit, A.idx < B.idx. */
static void simCheckRealTimeOrder(simRun *run) {
    uint64_t n = 0;
    simWrite **bySubmit = zcalloc(run->writeCount + 1, sizeof(simWrite *));
    simWrite **byAck = zcalloc(run->writeCount + 1, sizeof(simWrite *));
    for (uint64_t i = 0; i < run->writeCount; i++) {
        if (run->writes[i].state == SIM_WRITE_ACKED) {
            bySubmit[n] = &run->writes[i];
            byAck[n] = &run->writes[i];
            n++;
        }
    }
    qsort(bySubmit, n, sizeof(simWrite *), simCmpSubmit);
    qsort(byAck, n, sizeof(simWrite *), simCmpAck);
    uint64_t j = 0;
    const simWrite *maxBefore = NULL;
    for (uint64_t i = 0; i < n; i++) {
        const simWrite *b = bySubmit[i];
        while (j < n && byAck[j]->ackUs < b->submitUs) {
            if (!maxBefore || byAck[j]->idx > maxBefore->idx) {
                maxBefore = byAck[j];
            }
            j++;
        }
        if (maxBefore && maxBefore->idx >= b->idx) {
            simFail(run,
                    "real-time order: write %" PRIu64 " acked at t=%" PRIu64
                    " (index %" PRIu64 ") precedes write %" PRIu64
                    " submitted at t=%" PRIu64 " but holds index %" PRIu64,
                    maxBefore->seq, maxBefore->ackUs, maxBefore->idx, b->seq,
                    b->submitUs, b->idx);
            break;
        }
    }
    zfree(bySubmit);
    zfree(byAck);
}

/* Durability and exactly-once, against every node's committed prefix. */
static void simCheckDurability(simRun *run) {
    testCluster *c = run->cluster;
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        kraftState *st = c->nodes[p].state;
        const kraftRpcUniqueIndex commit = kraftStateCommitIndexRelaxed(st);
        if (commit > run->stats.maxCommitIndex) {
            run->stats.maxCommitIndex = commit;
        }

        /* Every acked write at or below this node's commit is here. */
        for (uint64_t i = 0; i < run->writeCount; i++) {
            const simWrite *w = &run->writes[i];
            if (w->state != SIM_WRITE_ACKED || w->idx > commit) {
                continue;
            }
            uint64_t term = 0, cmd = 0, seq = 0;
            const uint8_t *data = NULL;
            size_t len = 0;
            pthread_mutex_lock(&st->logReadLock);
            const bool have = kvidxRead(KRAFT_ENTRIES(st), w->idx, &term, &cmd,
                                        &data, &len) == KVIDX_OK;
            const bool parsed = have && simPayloadSeq(run, data, len, &seq);
            pthread_mutex_unlock(&st->logReadLock);
            if (!have) {
                if (w->idx <= st->snapshot.lastIncludedIndex) {
                    continue; /* compacted: covered by the snapshot */
                }
                simFail(run,
                        "durability: node %u committed index %" PRIu64
                        " but holds no entry for acked write %" PRIu64,
                        p, w->idx, w->seq);
            } else if (term != w->term || !parsed || seq != w->seq) {
                simFail(run,
                        "durability: node %u index %" PRIu64
                        " holds term %" PRIu64 " seq %" PRIu64
                        " but acked write %" PRIu64 " (term %" PRIu64
                        ") was committed there",
                        p, w->idx, term, parsed ? seq : 0, w->seq, w->term);
            }
        }

        /* Exactly-once over this node's committed prefix. */
        uint8_t *seen = zcalloc(run->stats.submitsTried + 2, 1);
        for (kraftRpcUniqueIndex idx = st->snapshot.lastIncludedIndex + 1;
             idx <= commit; idx++) {
            uint64_t term = 0, cmd = 0, seq = 0;
            const uint8_t *data = NULL;
            size_t len = 0;
            pthread_mutex_lock(&st->logReadLock);
            const bool have = kvidxRead(KRAFT_ENTRIES(st), idx, &term, &cmd,
                                        &data, &len) == KVIDX_OK;
            const bool parsed = have && simPayloadSeq(run, data, len, &seq);
            pthread_mutex_unlock(&st->logReadLock);
            if (!parsed || seq > run->stats.submitsTried) {
                continue;
            }
            if (seen[seq]) {
                simFail(run,
                        "exactly-once: node %u holds write %" PRIu64
                        " at two committed indices (second at %" PRIu64 ")",
                        p, seq, idx);
                break;
            }
            seen[seq] = 1;
        }
        zfree(seen);
    }
}

/* THE REMOVED NODES AT THE SETTLE'S END (header, item 4).  `delivered`
 * holds each node's NOT_A_MEMBER deliveries at the tail's start, so a
 * delivery counted here arrived over the tail, with every partition
 * healed and the final leader live. */
static void simSettleRemoved(simRun *run, const uint64_t *delivered) {
    testCluster *c = run->cluster;
    const uint32_t leader = testClusterGetLeader(c);
    if (leader == UINT32_MAX) {
        return; /* liveness already failed; no final view to judge by */
    }
    kraftState *lst = c->nodes[leader].state;
    if (lst->jointConsensusStartIndex != 0 ||
        lst->jointConsensusEndIndex != 0) {
        run->stats.settleWindowOpen++;
        return;
    }
    const uint32_t final = simMembersOf(run, lst);
    const kraftViewConfigEpoch finalEpoch = kraftStateViewConfigEpoch(lst);
    const uint64_t finalDigest = kraftStateViewConfigEpochDigest(lst);
    /* The final leader's committed term: the term of its entry at its
     * commit index, 0 where its log names no position there. */
    kraftTerm finalCommittedTerm = 0;
    {
        kraftTerm t = 0;
        uint64_t d = 0;
        pthread_mutex_lock(&lst->logReadLock);
        if (kraftLogReadPositionAtLocked(lst, kraftStateCommitIndexRelaxed(lst),
                                         &t, &d) == KVIDX_OK) {
            finalCommittedTerm = t;
        }
        pthread_mutex_unlock(&lst->logReadLock);
    }
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        const testNode *node = &c->nodes[p];
        if ((final & (1u << p)) || node->crashed || node->paused) {
            continue;
        }
        kraftState *st = node->state;
        const bool eligible = kraftStateSelfVoterEligible(st);
        const kraftViewConfigEpoch own = kraftStateViewConfigEpoch(st);
        const bool heldTheEnd =
            finalDigest != 0 && own.term == finalEpoch.term &&
            own.index == finalEpoch.index &&
            kraftStateViewConfigEpochDigest(st) == finalDigest;
        if (heldTheEnd) {
            if (eligible) {
                simFail(run,
                        "a departing member holding its END was never "
                        "retired: position %u holds the final entry "
                        "(%" PRIu64 ",%" PRIu64 ") and is still eligible",
                        p, (uint64_t)own.term, (uint64_t)own.index);
            } else {
                run->stats.removedHeldTheEnd++;
            }
            continue;
        }
        if (!eligible) {
            run->stats.removedQuiet++;
            continue;
        }
        /* An eligible removed node fails the run; whether its own log
         * holds the final entry, and whether the final leader's committed
         * term lies above its own epoch's, classify the red:
         *   - "holds the final entry: no" is a defect in the requester's
         *     reading of a name its log lacks;
         *   - "yes" with own newer than the final epoch and "committed
         *     term above own: yes" is a defect in the committed-term
         *     reading (INV-A-NEWER-COMMITTED-TERM-DECIDES);
         *   - "committed term above own: no" after the settle's committed
         *     write is a defect in the settle: the final leader's
         *     own-term commit passes every dead own;
         *   - "yes" at an equal epoch is a leader stating no digest
         *     there. */
        pthread_mutex_lock(&st->logReadLock);
        const bool holdsFinal =
            kraftLogReadStatesPairLocked(st, finalEpoch.index,
                                         finalEpoch.term) == KVIDX_OK;
        pthread_mutex_unlock(&st->logReadLock);
        simFail(run,
                "a removed node is still eligible at the settle's end: "
                "position %u, told %" PRIu64 " time(s) over the tail, own "
                "epoch (%" PRIu64 ",%" PRIu64 "), final epoch (%" PRIu64
                ",%" PRIu64 "), holds the final entry: %s, final committed "
                "term %" PRIu64 ", committed term above own: %s",
                p, node->notAMemberDelivered - delivered[p], (uint64_t)own.term,
                (uint64_t)own.index, (uint64_t)finalEpoch.term,
                (uint64_t)finalEpoch.index, holdsFinal ? "yes" : "no",
                (uint64_t)finalCommittedTerm,
                finalCommittedTerm > own.term ? "yes" : "no");
    }
}

/* Heal everything, recover everyone, and require the final membership to
 * commit one more write: the liveness half of the run. */
static void simSettle(simRun *run) {
    testCluster *c = run->cluster;
    testNetworkHeal(c);
    testNetworkSetDropRate(c, 0.0);
    testNetworkSetDelay(c, 0, 1000);
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        if (c->nodes[p].crashed) {
            testNodeRecover(c, p);
        }
    }

    const uint64_t deadline = c->currentTime + run->cfg.settleUs;
    /* Non-member refusals during the settle window alone: the signal that
     * separates a membership wedge from an ordinary failed election. */
    simFaultLive = false; /* the transport fault heals here (see above) */
    const uint64_t refusedBefore =
        kraftPreVoteRefusedNonMemberTotal() + kraftVoteRefusedNonMemberTotal();
    bool committed = false;
    uint64_t probeSeq = 0;
    while (c->currentTime < deadline && !committed) {
        testClusterTick(c, 50000);
        testClusterDirectoryAdoptLeader(c);
        simAdvanceAcks(run);
        if (probeSeq == 0 && testClusterGetLeader(c) != UINT32_MAX) {
            const uint64_t before = run->writeCount;
            simSubmit(run);
            if (run->writeCount > before) {
                probeSeq = run->writes[run->writeCount - 1].seq;
            }
        }
        if (probeSeq) {
            const simWrite *w = &run->writes[run->writeCount - 1];
            if (w->seq == probeSeq && w->state == SIM_WRITE_ACKED) {
                committed = true;
            } else if (w->seq == probeSeq && w->state == SIM_WRITE_SUPERSEDED) {
                probeSeq = 0; /* lost to a leader change: try again */
            }
        }
    }
    /* Let followers catch up to the final commit: the settle's TAIL, at
     * least six of the harness's election timeouts, so every removed
     * node still campaigning probes its view over it. */
    uint64_t delivered[TEST_MAX_NODES] = {0};
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        delivered[p] = c->nodes[p].notAMemberDelivered;
    }
    for (int i = 0; i < 40; i++) {
        testClusterTick(c, 50000);
        testClusterDirectoryAdoptLeader(c);
    }
    simAdvanceAcks(run);
    simSettleRemoved(run, delivered);
    if (!committed) {
        simFail(run,
                "liveness: after a full heal no write committed within "
                "%" PRIu64 "us (leader position %u; %" PRIu64
                " (pre-)votes refused as NOT_A_MEMBER during the window)",
                run->cfg.settleUs, testClusterGetLeader(c),
                kraftPreVoteRefusedNonMemberTotal() +
                    kraftVoteRefusedNonMemberTotal() - refusedBefore);
        simDumpCluster(run, stderr);
    }
}

/* ====================================================================
 * Driver
 * ==================================================================== */

/* THE CHECK-QUORUM ORACLE (header, item 5), read after every step's
 * tick on the sim thread, every state's owner. */
static void simCheckLeaderContact(simRun *run) {
    testCluster *c = run->cluster;
    const uint64_t nowUs = c->currentTime;
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        struct simContactWatch *w = &run->contactWatch[p];
        kraftState *st = c->nodes[p].state;
        if (c->nodes[p].crashed || c->nodes[p].paused || !IS_LEADER(st->self)) {
            w->armed = false;
            continue;
        }
        const uint64_t windowMs = kraftElectionTimeoutMaxMs(st);
        kraftQuorumContactSurvey survey;
        kraftQuorumSurveyContact(st, windowMs, &survey);
        if (survey.majorityInEverySet) {
            w->armed = false;
            continue;
        }
        const kraftTerm term = kraftNodeTermRelaxed(st->self);
        if (!w->armed || w->term != term) {
            *w = (struct simContactWatch){
                .armed = true, .term = term, .sinceUs = nowUs};
            continue;
        }
        if (nowUs - w->sinceUs > windowMs * 1000ULL) {
            simFail(run,
                    "check-quorum: position %u still leads at term %" PRIu64
                    " %" PRIu64 "ms after its survey first read no majority "
                    "(window %" PRIu64 "ms; voters=%" PRIu32 " silent=%" PRIu32
                    " unknown=%" PRIu32 ")",
                    p, (uint64_t)term, (nowUs - w->sinceUs) / UINT64_C(1000),
                    windowMs, survey.voters, survey.silentVoters,
                    survey.unknownVoters);
            w->armed = false;
        }
    }
}

static void simStep(simRun *run) {
    const uint32_t churn = run->cfg.churnPct;
    const uint32_t fault = run->cfg.faultPct;
    const uint64_t r = testRandom(0, 99);
    if (r < churn) {
        simMembershipChange(run);
    } else if (r < churn + fault / 2) {
        simCrashOrRecover(run);
    } else if (r < churn + fault * 3 / 4) {
        simPartitionOrHeal(run);
    } else if (r < churn + fault) {
        simNetworkWeather(run);
    } else if (r < churn + fault + 45) {
        simSubmit(run);
    }
    testClusterTick(run->cluster, testRandom(1000, 60000));
    testClusterDirectoryAdoptLeader(run->cluster);
    simAdvanceAcks(run);
    simCheckLeaderContact(run);
}

/* One 64-bit digest of the cluster's state: per position its id, crash
 * flag, term, role, commit index, last applied and the chain digest at
 * its commit (which folds every committed entry), and the virtual clock.
 * Reads only what the simulation thread owns, so reader threads cannot
 * change it. */
static uint64_t simMix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= h >> 31;
    h *= 0xbf58476d1ce4e5b9ULL;
    return h ^ (h >> 29);
}

static uint64_t simStateDigest(const simRun *run) {
    const testCluster *c = run->cluster;
    uint64_t h = simMix(0, c->currentTime);
    for (uint32_t p = 0; p < c->nodeCount; p++) {
        kraftState *st = c->nodes[p].state;
        const kraftRpcUniqueIndex commit = kraftStateCommitIndexRelaxed(st);
        h = simMix(h, (uint64_t)st->self->nodeId);
        h = simMix(h, c->nodes[p].crashed ? 1 : 0);
        h = simMix(h, (uint64_t)kraftNodeTermRelaxed(st->self));
        h = simMix(h, (uint64_t)kraftNodeRoleRelaxed(st->self));
        h = simMix(h, (uint64_t)commit);
        h = simMix(h, (uint64_t)kraftStateLastAppliedRelaxed(st));
        h = simMix(h, kraftLogChainViewDigestAt(st, commit));
    }
    return h;
}

static void simTrace(simRun *run) {
    if (run->traceCount < SIM_TRACE_POINTS + 1) {
        run->trace[run->traceCount++] =
            (struct simTracePoint){.step = run->stats.steps,
                                   .us = run->cluster->currentTime,
                                   .digest = simStateDigest(run)};
    }
}

static void simWriteJson(const simRun *run, const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[SIM] cannot write %s\n", path);
        return;
    }
    const simStats *s = &run->stats;
    fprintf(f,
            "{\"tool\":\"kraft-sim\",\"seed\":%" PRIu64 ",\"nodes\":%u,"
            "\"ops\":%" PRIu64 ",\"readers\":%u,\"churnPct\":%u,"
            "\"faultPct\":%u,\"passed\":%s,\"failures\":%u,",
            run->cfg.seed, run->cfg.nodes, run->cfg.ops, run->cfg.readers,
            run->cfg.churnPct, run->cfg.faultPct,
            run->failures.count ? "false" : "true", run->failures.count);
    fprintf(f,
            "\"stats\":{\"steps\":%" PRIu64 ",\"submitsTried\":%" PRIu64
            ",\"submitsAccepted\":%" PRIu64 ",\"acked\":%" PRIu64
            ",\"superseded\":%" PRIu64 ",\"pendingAtEnd\":%" PRIu64
            ",\"crashes\":%" PRIu64 ",\"recoveries\":%" PRIu64
            ",\"partitions\":%" PRIu64 ",\"heals\":%" PRIu64
            ",\"invariantChecks\":%" PRIu64 ",\"membershipTried\":%" PRIu64
            ",\"readerIterations\":%" PRIu64 ",\"maxCommitIndex\":%" PRIu64
            ",\"membershipOutcome\":[",
            s->steps, s->submitsTried, s->submitsAccepted, s->acked,
            s->superseded, s->pendingAtEnd, s->crashes, s->recoveries,
            s->partitions, s->heals, s->invariantChecks, s->membershipTried,
            s->readerIterations, s->maxCommitIndex);
    for (int i = 0; i <= KRAFT_MEMBERSHIP_SUBMIT_NO_VOTER; i++) {
        fprintf(f, "%s%" PRIu64, i ? "," : "", s->membershipOutcome[i]);
    }
    fprintf(f,
            "],\"kraftCounters\":{\"prevoteRefusedNonMember\":%" PRIu64
            ",\"voteRefusedNonMember\":%" PRIu64
            ",\"nonMemberRefusalsObserved\":%" PRIu64
            ",\"committedConflicts\":%" PRIu64
            /* The disruptive-server defences (§9.6 and Figure 2's
             * vote-grant rule), live in the simulator since testMode was
             * deleted: a run with partitions that never counts them is
             * itself a finding. */
            ",\"prevoteRefusedLeaderLive\":%" PRIu64
            ",\"prevoteRefusedSelfLeader\":%" PRIu64
            ",\"electionConversionDeclined\":%" PRIu64 "}",
            kraftPreVoteRefusedNonMemberTotal(),
            kraftVoteRefusedNonMemberTotal(),
            kraftNonMemberRefusalsObservedTotal(),
            kraftLogForkCommittedConflictTotal(),
            kraftPreVoteRefusedLeaderLiveTotal(),
            kraftPreVoteRefusedSelfLeaderTotal(),
            kraftElectionConversionDeclinedTotal());
    /* THE SETTLE'S REMOVED NODES and the harness's self-retire level
     * (header, item 4): a churn run whose removed nodes were told reads
     * removedQuiet and selfRetiredByRefusal non-zero. */
    uint64_t notAMemberDelivered = 0;
    uint64_t selfRetiredByRefusal = 0;
    for (uint32_t p = 0; p < run->cluster->nodeCount; p++) {
        notAMemberDelivered += run->cluster->nodes[p].notAMemberDelivered;
        selfRetiredByRefusal += run->cluster->nodes[p].selfRetiredByRefusal;
    }
    fprintf(f,
            ",\"settle\":{\"removedQuiet\":%" PRIu64
            ",\"removedHeldTheEnd\":%" PRIu64 ",\"settleWindowOpen\":%" PRIu64
            ",\"notAMemberDelivered\":%" PRIu64
            ",\"selfRetiredByRefusal\":%" PRIu64 "}",
            s->removedQuiet, s->removedHeldTheEnd, s->settleWindowOpen,
            notAMemberDelivered, selfRetiredByRefusal);
    /* THE TRAJECTORY (simRun.trace).  Digests are strings: a JSON number
     * reader may not hold 64 bits exactly. */
    fprintf(f, "},\"trace\":[");
    for (uint32_t i = 0; i < run->traceCount; i++) {
        fprintf(f,
                "%s{\"step\":%" PRIu64 ",\"us\":%" PRIu64
                ",\"digest\":\"%016" PRIx64 "\"}",
                i ? "," : "", run->trace[i].step, run->trace[i].us,
                run->trace[i].digest);
    }
    fprintf(f, "]");
    /* THE FINAL STATE OF EVERY NODE, for replay comparison (a seed must
     * replay, since the simulator drives kraft's clock).  Counts can agree
     * while logs differ; the
     * chain digest at commit cannot, since it folds every committed
     * entry's (index, term, cmd, payload hash). */
    fprintf(f, ",\"nodeDigest\":[");
    for (uint32_t p = 0; p < run->cluster->nodeCount; p++) {
        kraftState *st = run->cluster->nodes[p].state;
        const kraftRpcUniqueIndex commit = kraftStateCommitIndexRelaxed(st);
        fprintf(f,
                "%s{\"position\":%u,\"nodeId\":%" PRIu64 ",\"crashed\":%s"
                ",\"term\":%" PRIu64 ",\"role\":\"%s\",\"commitIndex\":%" PRIu64
                ",\"lastApplied\":%" PRIu64 ",\"chainDigestAtCommit\":%" PRIu64
                "}",
                p ? "," : "", p, (uint64_t)st->self->nodeId,
                run->cluster->nodes[p].crashed ? "true" : "false",
                (uint64_t)kraftNodeTermRelaxed(st->self),
                kraftRoles[kraftNodeRoleRelaxed(st->self)], (uint64_t)commit,
                (uint64_t)kraftStateLastAppliedRelaxed(st),
                kraftLogChainViewDigestAt(st, commit));
    }
    fprintf(f, "],\"failureDetail\":[");
    const uint32_t shown = run->failures.count < SIM_MAX_FAILURES
                               ? run->failures.count
                               : SIM_MAX_FAILURES;
    for (uint32_t i = 0; i < shown; i++) {
        fputc(i ? ',' : '"', f);
        if (i) {
            fputc('"', f);
        }
        for (const char *ch = run->failures.what[i]; *ch; ch++) {
            if (*ch == '"' || *ch == '\\') {
                fputc('\\', f);
            }
            fputc(*ch, f);
        }
        fputc('"', f);
    }
    fprintf(f, "]}\n");
    fclose(f);
}

static void simUsage(const char *prog) {
    printf("Usage: %s [options]\n\n", prog);
    printf("  -n, --nodes N      cluster positions, 3-%d (default 5)\n",
           TEST_MAX_NODES);
    printf("  -o, --ops N        simulation steps (default 20000)\n");
    printf("  -s, --seed N       RNG seed (default: time)\n");
    printf("  -R, --readers N    off-thread reader threads (default 0)\n");
    printf("  -c, --churn PCT    membership-change weight, 0-20 (default 3)\n");
    printf(
        "  -f, --faults PCT   crash/partition/weather weight (default 10)\n");
    printf("  -m, --min N        minimum configuration size (default 3)\n");
    printf("  -S, --settle MS    virtual ms allowed to converge (default "
           "30000)\n");
    printf(
        "  -C, --check-every N  check invariants every N steps (default 20)\n");
    printf(
        "      --drop-unknown-members  transport fault: a node sends nothing\n"
        "                     to a member it did not hold before the fold "
        "that\n"
        "                     named it (an unaddressable seat)\n");
    printf("      --unnameable-member P  identity fault: node (P+1)%%n cannot "
           "name\n"
           "                     the member at position P (nodeIdForEndpoint "
           "-> 0)\n");
    printf("      --selftest-view-divergence N  seat a phantom voter at step N "
           "and\n"
           "                     pass only if View Agreement detects it\n");
    printf("      --json FILE    write a JSON result\n");
    printf("  -v, --verbose      log membership changes\n");
}

int main(int argc, char **argv) {
    simRun run = {0};
    run.cfg = (simConfig){
        .nodes = 5,
        .ops = 20000,
        .seed = (uint64_t)testGetWallTimeUs(),
        .readers = 0,
        .churnPct = 3,
        .faultPct = 10,
        .minMembers = 3,
        .settleUs = 30000000ull,
        .checkEvery = 20,
        .unnameableMember = -1,
    };

    static const struct option longOpts[] = {
        {"nodes", required_argument, 0, 'n'},
        {"ops", required_argument, 0, 'o'},
        {"seed", required_argument, 0, 's'},
        {"readers", required_argument, 0, 'R'},
        {"churn", required_argument, 0, 'c'},
        {"faults", required_argument, 0, 'f'},
        {"min", required_argument, 0, 'm'},
        {"settle", required_argument, 0, 'S'},
        {"check-every", required_argument, 0, 'C'},
        {"drop-unknown-members", no_argument, 0, 'D'},
        {"unnameable-member", required_argument, 0, 'U'},
        {"selftest-view-divergence", required_argument, 0, 'T'},
        {"json", required_argument, 0, 'J'},
        {"verbose", no_argument, 0, 'v'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0},
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "n:o:s:R:c:f:m:S:C:vh", longOpts,
                              NULL)) != -1) {
        switch (opt) {
        case 'n':
            run.cfg.nodes = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'o':
            run.cfg.ops = strtoull(optarg, NULL, 10);
            break;
        case 's':
            run.cfg.seed = strtoull(optarg, NULL, 10);
            break;
        case 'R':
            run.cfg.readers = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'c':
            run.cfg.churnPct = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'f':
            run.cfg.faultPct = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'm':
            run.cfg.minMembers = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'S':
            run.cfg.settleUs = strtoull(optarg, NULL, 10) * 1000ull;
            break;
        case 'C':
            run.cfg.checkEvery = strtoull(optarg, NULL, 10);
            break;
        case 'D':
            run.cfg.dropUnknownMembers = true;
            break;
        case 'U':
            run.cfg.unnameableMember = atoi(optarg);
            break;
        case 'T':
            run.cfg.selftestDivergenceAt = strtoull(optarg, NULL, 10);
            break;
        case 'J':
            run.cfg.jsonPath = optarg;
            break;
        case 'v':
            run.cfg.verbose = true;
            break;
        case 'h':
            simUsage(argv[0]);
            return 0;
        default:
            simUsage(argv[0]);
            return 2;
        }
    }
    if (run.cfg.nodes < 3 || run.cfg.nodes > TEST_MAX_NODES ||
        run.cfg.nodes > 31 || run.cfg.churnPct > 20 ||
        run.cfg.churnPct + run.cfg.faultPct > 55 || run.cfg.minMembers < 1 ||
        run.cfg.minMembers > run.cfg.nodes || run.cfg.checkEvery == 0 ||
        run.cfg.unnameableMember >= (int)run.cfg.nodes) {
        simUsage(argv[0]);
        return 2;
    }

    printf("[SIM] seed=%" PRIu64 " nodes=%u ops=%" PRIu64
           " readers=%u churn=%u%% faults=%u%%%s\n",
           run.cfg.seed, run.cfg.nodes, run.cfg.ops, run.cfg.readers,
           run.cfg.churnPct, run.cfg.faultPct,
           run.cfg.dropUnknownMembers ? " DROP-UNKNOWN-MEMBERS" : "");
    if (run.cfg.unnameableMember >= 0) {
        printf("[SIM] identity fault: position %d unnameable on position %u\n",
               run.cfg.unnameableMember,
               ((uint32_t)run.cfg.unnameableMember + 1) % run.cfg.nodes);
    }

    pthread_mutex_init(&run.failLock, NULL);
    testSeed(run.cfg.seed);
    run.cluster = testClusterNewGenesis(run.cfg.nodes);
    if (!run.cluster) {
        fprintf(stderr, "[SIM] cannot create cluster\n");
        return 2;
    }
    run.contactWatch =
        zcalloc(run.cluster->nodeCount, sizeof(*run.contactWatch));
    testClusterStart(run.cluster);
    /* The harness checks invariants inside its tick and ABORTS on a
     * violation, before anything can be recorded.  This tool checks the
     * same invariants itself (every --check-every steps) and dumps the
     * whole cluster when one fails, so turn the harness's copy off. */
    run.cluster->enableInvariantChecking = false;
    /* kraft seats every member a configuration names; the transport is
     * the embedder's.  Under the fault, every state's send runs through
     * the filter (simSendRpc), so a member a node could not reach stays a
     * seat that counts in every denominator and is credited nothing. */
    if (run.cfg.dropUnknownMembers) {
        simInstallTransportFault(&run);
    }
    if (run.cfg.unnameableMember >= 0) {
        simInstallIdentityFault(&run);
    }
    run.stats.configRefusedAtStart = kraftConfigPayloadRefusedTotal();
    testClusterRunUntilLeaderElected(run.cluster, 10000000ull);

    simReader readers[64];
    const uint32_t nReaders = run.cfg.readers < 64 ? run.cfg.readers : 64;
    for (uint32_t i = 0; i < nReaders; i++) {
        readers[i] = (simReader){.run = &run, .id = i};
        pthread_create(&readers[i].thread, NULL, simReaderMain, &readers[i]);
    }

    /* Rounded up, so the run's points number at most SIM_TRACE_POINTS and
     * the post-settle point always fits. */
    run.traceEvery = (run.cfg.ops + SIM_TRACE_POINTS - 1) / SIM_TRACE_POINTS;
    if (run.traceEvery == 0) {
        run.traceEvery = 1;
    }
    for (run.stats.steps = 0; run.stats.steps < run.cfg.ops;
         run.stats.steps++) {
        simStep(&run);
        if ((run.stats.steps + 1) % run.traceEvery == 0) {
            simTrace(&run);
        }
        if (run.cfg.selftestDivergenceAt && !run.stats.divergenceInjected &&
            run.stats.steps >= run.cfg.selftestDivergenceAt &&
            simInjectViewDivergence(&run)) {
            /* Checked at once: the divergence must be caught by the very
             * next View Agreement evaluation, not by luck later. */
            (void)simCheckInvariants(&run);
            break;
        }
        if (run.stats.steps % run.cfg.checkEvery == 0 &&
            !simCheckInvariants(&run)) {
            break;
        }
        if (simFailed(&run)) {
            break;
        }
    }

    if (run.cfg.selftestDivergenceAt) {
        /* Self-test mode: the run exists only to prove View Agreement
         * detects a seat the log does not name. */
        if (!run.stats.divergenceInjected) {
            simFail(&run, "self-test: no two nodes ever shared an epoch, so no "
                          "divergence could be injected");
        } else if (!run.stats.divergenceDetected) {
            simFail(&run, "self-test: an injected view divergence was NOT "
                          "detected by View Agreement");
        } else {
            printf("[SIM] self-test: View Agreement detected the injected "
                   "divergence\n");
        }
    } else if (!simFailed(&run)) {
        simSettle(&run);
        simTrace(&run);
        if (simCheckInvariants(&run)) {
            simCheckDurability(&run);
            simCheckRealTimeOrder(&run);
        }
    }

    /* A FAULT THAT NEVER FIRED PROVES NOTHING: a run configured with one
     * must show it took effect, or the pass is vacuous. */
    if (!simFailed(&run) && run.cfg.dropUnknownMembers &&
        run.stats.unreachableSends == 0) {
        simFail(&run, "vacuous: --drop-unknown-members never refused a send");
    }
    if (!simFailed(&run) && run.cfg.unnameableMember >= 0 &&
        kraftConfigPayloadRefusedTotal() == run.stats.configRefusedAtStart) {
        simFail(&run, "vacuous: --unnameable-member never made a node refuse "
                      "a configuration entry");
    }

    atomic_store_explicit(&run.stopReaders, true, memory_order_release);
    for (uint32_t i = 0; i < nReaders; i++) {
        pthread_join(readers[i].thread, NULL);
    }
    run.stats.readerIterations = atomic_load(&run.readerIterations);
    for (uint64_t i = 0; i < run.writeCount; i++) {
        run.stats.pendingAtEnd += run.writes[i].state == SIM_WRITE_PENDING;
    }

    const simStats *s = &run.stats;
    printf("[SIM] steps=%" PRIu64 " submits=%" PRIu64 "/%" PRIu64
           " acked=%" PRIu64 " superseded=%" PRIu64 " pending=%" PRIu64
           " maxCommit=%" PRIu64 "\n",
           s->steps, s->submitsAccepted, s->submitsTried, s->acked,
           s->superseded, s->pendingAtEnd, s->maxCommitIndex);
    printf("[SIM] crashes=%" PRIu64 " recoveries=%" PRIu64
           " partitions=%" PRIu64 " heals=%" PRIu64 " invariantChecks=%" PRIu64
           " readerIterations=%" PRIu64 " unreachableSends=%" PRIu64 "\n",
           s->crashes, s->recoveries, s->partitions, s->heals,
           s->invariantChecks, s->readerIterations, s->unreachableSends);
    /* kraft's own process-wide counters: the same signals a production
     * embedder can read, so a sim failure can be matched to production. */
    printf("[SIM] kraft counters: prevote_refused_non_member=%" PRIu64
           " vote_refused_non_member=%" PRIu64
           " non_member_refusals_observed=%" PRIu64
           " committed_conflicts=%" PRIu64 "\n",
           kraftPreVoteRefusedNonMemberTotal(),
           kraftVoteRefusedNonMemberTotal(),
           kraftNonMemberRefusalsObservedTotal(),
           kraftLogForkCommittedConflictTotal());
    uint64_t notAMemberDelivered = 0;
    uint64_t selfRetiredByRefusal = 0;
    for (uint32_t p = 0; p < run.cluster->nodeCount; p++) {
        notAMemberDelivered += run.cluster->nodes[p].notAMemberDelivered;
        selfRetiredByRefusal += run.cluster->nodes[p].selfRetiredByRefusal;
    }
    printf("[SIM] removed at settle: quiet=%" PRIu64 " held_the_end=%" PRIu64
           " window_open=%" PRIu64 "; not_a_member_delivered=%" PRIu64
           " self_retired_by_refusal=%" PRIu64 "\n",
           s->removedQuiet, s->removedHeldTheEnd, s->settleWindowOpen,
           notAMemberDelivered, selfRetiredByRefusal);
    printf("[SIM] membership tried=%" PRIu64 " outcomes:", s->membershipTried);
    for (int i = 0; i <= KRAFT_MEMBERSHIP_SUBMIT_NO_VOTER; i++) {
        printf(" %d=%" PRIu64, i, s->membershipOutcome[i]);
    }
    printf("\n");

    if (run.cfg.jsonPath) {
        simWriteJson(&run, run.cfg.jsonPath);
    }

    const bool passed = run.failures.count == 0;
    char unnameableArg[48] = "";
    if (run.cfg.unnameableMember >= 0) {
        snprintf(unnameableArg, sizeof(unnameableArg),
                 " --unnameable-member %d", run.cfg.unnameableMember);
    }
    char selftestArg[48] = "";
    if (run.cfg.selftestDivergenceAt) {
        snprintf(selftestArg, sizeof(selftestArg),
                 " --selftest-view-divergence %" PRIu64,
                 run.cfg.selftestDivergenceAt);
    }
    printf("[SIM] RESULT: %s  (reproduce: -s %" PRIu64 " -n %u -o %" PRIu64
           " -R %u -c %u -f %u -m %u -C %" PRIu64 "%s%s%s)\n",
           passed ? "PASSED" : "FAILED", run.cfg.seed, run.cfg.nodes,
           run.cfg.ops, run.cfg.readers, run.cfg.churnPct, run.cfg.faultPct,
           run.cfg.minMembers, run.cfg.checkEvery,
           run.cfg.dropUnknownMembers ? " --drop-unknown-members" : "",
           unnameableArg, selftestArg);

    testClusterFree(run.cluster);
    zfree(run.contactWatch);
    zfree(run.writes);
    pthread_mutex_destroy(&run.failLock);
    return passed ? 0 : 1;
}
