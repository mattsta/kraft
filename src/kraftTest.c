#include "kraftTest.h"
#include "ctest.h"
#include "rpcLeader.h"

/* The allocator this harness mints from: the cluster fixture hands
 * kraft the kraftIp array it releases at kraftStateDestruct, and the
 * frames it queues are flex objects, so both ends name one allocator. */
#include "../deps/datakit/src/datakit.h"
#include "../deps/datakit/src/timeUtil.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ====================================================================
 * Random Number Generation (for deterministic testing)
 * ==================================================================== */
void testSeed(uint64_t seed) {
    srand(seed);
}

uint64_t testRandom(uint64_t min, uint64_t max) {
    if (min >= max) {
        return min;
    }
    return min + (rand() % (max - min + 1));
}

/* ====================================================================
 * Message Queue Management
 * ==================================================================== */
static void networkInitMessages(testNetwork *net) {
    net->messageCapacity = TEST_MAX_PENDING_MSGS;
    net->messages = zcalloc(net->messageCapacity, sizeof(testMessage));
    net->messageCount = 0;
}

static void networkFreeMessages(testNetwork *net) {
    for (uint32_t i = 0; i < net->messageCount; i++) {
        zfree(net->messages[i].data);
    }
    zfree(net->messages);
}

/* Insert message in time-sorted order */
static void networkQueueMessage(testNetwork *net, uint64_t deliveryTime,
                                uint8_t *data, size_t len, uint32_t from,
                                uint32_t to) {
    if (net->messageCount >= net->messageCapacity) {
        /* Grow queue */
        net->messageCapacity *= 2;
        net->messages =
            zrealloc(net->messages, net->messageCapacity * sizeof(testMessage));
    }

    testMessage msg = {.deliveryTime = deliveryTime,
                       .data = zmalloc(len),
                       .len = len,
                       .fromNode = from,
                       .toNode = to,
                       .dropped = false};
    memcpy(msg.data, data, len);

    /* Insert in sorted position */
    uint32_t insertPos = net->messageCount;
    for (uint32_t i = 0; i < net->messageCount; i++) {
        if (net->messages[i].deliveryTime > deliveryTime) {
            insertPos = i;
            break;
        }
    }

    /* Shift messages */
    if (insertPos < net->messageCount) {
        memmove(&net->messages[insertPos + 1], &net->messages[insertPos],
                (net->messageCount - insertPos) * sizeof(testMessage));
    }

    net->messages[insertPos] = msg;
    net->messageCount++;
    net->totalSent++;
}

static testMessage *networkDequeueMessage(testNetwork *net,
                                          uint64_t currentTime) {
    if (net->messageCount == 0) {
        return NULL;
    }

    /* Check if first message is ready */
    if (net->messages[0].deliveryTime > currentTime) {
        return NULL;
    }

    testMessage *msg = &net->messages[0];
    return msg;
}

static void networkRemoveFirstMessage(testNetwork *net) {
    if (net->messageCount == 0) {
        return;
    }

    zfree(net->messages[0].data);

    memmove(&net->messages[0], &net->messages[1],
            (net->messageCount - 1) * sizeof(testMessage));
    net->messageCount--;
}

/* ====================================================================
 * Test Network Callbacks (injected into Kraft nodes)
 * ==================================================================== */
/* Returns true for every frame the transport takes: the simulated
 * network's partitions and losses happen AFTER the transport took the
 * frame, exactly as a real network's do, so none of them is a send
 * refusal.  The ONE refusal is the transport's own: an addressee this
 * cluster holds no state for (a peer a configuration names that no node
 * of the test runs) has no leg, so the send is refused and counted and
 * nothing is queued — what the embedder's transport answers for a peer
 * it holds no entry for. */
static bool testNetworkSendRpc(kraftState *ks, kraftRpc *rpc, uint8_t *buf,
                               uint64_t len, kraftNode *node) {
    /* The harness ships the encoded bytes, never the decoded frame. */
    (void)rpc;
    testCluster *cluster = (testCluster *)ks->adapterState;

    /* Find the sender's and the addressee's positions in the cluster */
    uint32_t fromNode = UINT32_MAX;
    uint32_t toNode = UINT32_MAX;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].state == ks) {
            fromNode = i;
        }
        /* Match by nodeId since each node has separate kraftNode instances */
        if (cluster->nodes[i].state->self->nodeId == node->nodeId) {
            toNode = i;
        }
    }

    assert(fromNode != UINT32_MAX);
    if (toNode == UINT32_MAX) {
        cluster->network.totalUnrouted++;
        return false;
    }

    /* Check for partition */
    if (cluster->network.partition[fromNode][toNode]) {
        cluster->network.totalDropped++;
        return true;
    }

    /* Apply network conditions */
    bool drop = false;
    uint64_t delay = 0;

    switch (cluster->network.mode) {
    case TEST_NETWORK_LOSSY:
        if (((double)rand() / RAND_MAX) < cluster->network.dropRate) {
            drop = true;
        }
        break;
    case TEST_NETWORK_DELAYED:
    case TEST_NETWORK_REORDERING:
        delay =
            testRandom(cluster->network.minDelay, cluster->network.maxDelay);
        break;
    case TEST_NETWORK_RELIABLE:
    default:
        break;
    }

    if (drop) {
        cluster->network.totalDropped++;
        return true;
    }

    /* Queue message */
    uint64_t deliveryTime = cluster->currentTime + delay;
    networkQueueMessage(&cluster->network, deliveryTime, buf, len, fromNode,
                        toNode);

    cluster->nodes[fromNode].msgsSent++;
    return true;
}

/* Stub implementations for other callbacks */
static bool testServerBegin(kraftState *state, char *listenIP, int listenPort) {
    (void)state;
    (void)listenIP;
    (void)listenPort;
    return true;
}

static void testCallbackTimeout(kraftState *state, void *data) {
    (void)state;
    (void)data;
}

static bool testProtocolEncode(const kraftState *state, const kraftRpc *rpc,
                               uint8_t **buf, uint64_t *len) {
    (void)state;

    /* Serialize RPC metadata + flex data */
    size_t flexSize = rpc->entry ? flexBytes(rpc->entry) : 0;
    *len = sizeof(kraftRpc) + flexSize;
    *buf = zmalloc(*len);

    /* Copy RPC struct */
    memcpy(*buf, rpc, sizeof(kraftRpc));

    /* Copy flex data if present */
    if (flexSize > 0) {
        memcpy(*buf + sizeof(kraftRpc), rpc->entry, flexSize);
        /* Update entry pointer in serialized struct to indicate offset */
        kraftRpc *serialized = (kraftRpc *)*buf;
        serialized->entry =
            (flex *)(uintptr_t)sizeof(kraftRpc); /* Store as offset */
    }

    return true;
}

static void testProtocolFree(void *buf) {
    zfree(buf);
}

static kraftProtocolStatus
testProtocolPopulate(kraftState *state, kraftNode *node, kraftRpc *rpc) {
    /* The harness populates the frame itself, so nothing here is read. */
    (void)state;
    (void)node;
    (void)rpc;
    return KRAFT_PROTOCOL_STATUS_RPC_POPULATED;
}

static kraftApplyVerdict testDataApply(struct kraftState *state,
                                       const void *data, const uint64_t len) {
    /* For testing, we just track that it was called */
    (void)state;
    (void)data;
    (void)len;
    /* Test apply always durably consumes the entry (no persistence to fail). */
    return KRAFT_APPLY_APPLIED;
}

/* Entry encoding/decoding for testing */
/* Simple format: [idx:8][term:8][cmd:8][len:8][data:len] repeated */

static bool testEntryEncode(kraftRpc *rpc, kraftRpcUniqueIndex idx,
                            kraftTerm term, kraftStorageCmd originalCmd,
                            const void *entry, size_t len) {
    /* Allocate if needed */
    if (!rpc->entry) {
        rpc->entry = flexNew();
        rpc->resume = NULL;
        rpc->remaining = 0;
    }

    /* Encode: index, term, cmd, length, data to TAIL */
    flexPushUnsigned(&rpc->entry, idx, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&rpc->entry, term, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&rpc->entry, (uint64_t)originalCmd, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&rpc->entry, len, FLEX_ENDPOINT_TAIL);

    /* EXACT, as the product's codec (demo/entryCoder.c) appends: a payload
     * that spells a number must arrive as the bytes the leader stored,
     * which the follower appends and folds into its log chain digest. */
    if (len > 0 && entry) {
        flexPushBytesExact(&rpc->entry, entry, len, FLEX_ENDPOINT_TAIL);
    }

    rpc->len = flexBytes(rpc->entry);
    /* Count complete entries, not flex elements */
    rpc->remaining++;
    if (!rpc->resume) {
        rpc->resume = flexHead(rpc->entry);
    }

    return true;
}

static bool testEntryEncodeBulk(kraftRpc *rpc, kraftTerm term,
                                kraftStorageCmd originalCmd, const size_t count,
                                const kraftRpcUniqueIndex idx[],
                                const void *data[], const size_t len[]) {
    for (size_t i = 0; i < count; i++) {
        if (!testEntryEncode(rpc, idx[i], term, originalCmd, data[i], len[i])) {
            return false;
        }
    }
    return true;
}

static bool testEntryDecode(kraftRpc *rpc, kraftRpcUniqueIndex *idx,
                            kraftTerm *term, kraftStorageCmd *originalCmd,
                            uint8_t **entry, size_t *len) {
    if (!rpc->entry || !rpc->resume) {
        return false;
    }

    /* CRITICAL FIX: Use temporary variables for ALL parsed values.
     * Only copy to output parameters at the very end after ALL validation
     * passes. This prevents modifying caller's variables when decode fails
     * partway through parsing, which was causing entryIndex/entryTerm to
     * retain stale values from partially-decoded entries. */
    uint64_t idxVal, termVal, cmdVal, lenVal;
    uint8_t *entryVal = NULL;
    size_t lenValFinal = 0;

    /* Save resume pointer in case we need to restore on failure */
    void *savedResume = rpc->resume;

    if (!flexGetUnsigned(rpc->resume, &idxVal)) {
        return false;
    }
    rpc->resume = flexNext(rpc->entry, rpc->resume);
    if (!rpc->resume) {
        rpc->resume = savedResume;
        return false;
    }

    if (!flexGetUnsigned(rpc->resume, &termVal)) {
        rpc->resume = savedResume;
        return false;
    }
    rpc->resume = flexNext(rpc->entry, rpc->resume);
    if (!rpc->resume) {
        rpc->resume = savedResume;
        return false;
    }

    if (!flexGetUnsigned(rpc->resume, &cmdVal)) {
        rpc->resume = savedResume;
        return false;
    }
    rpc->resume = flexNext(rpc->entry, rpc->resume);
    if (!rpc->resume) {
        rpc->resume = savedResume;
        return false;
    }

    if (!flexGetUnsigned(rpc->resume, &lenVal)) {
        rpc->resume = savedResume;
        return false;
    }
    rpc->resume = flexNext(rpc->entry, rpc->resume);

    lenValFinal = (size_t)lenVal;

    if (lenValFinal > 0 && rpc->resume) {
        /* For bytes, we need to use databox approach */
        databox box;
        flexGetByType(rpc->resume, &box);
        if (box.type == DATABOX_BYTES || box.type == DATABOX_BYTES_EMBED) {
            entryVal = (uint8_t *)databoxBytes(&box);
            lenValFinal = box.len;
        } else {
            rpc->resume = savedResume;
            return false;
        }
        rpc->resume = flexNext(rpc->entry, rpc->resume);
    }

    /* The product's codec (demo/entryCoder.c) holds every entry to a
     * term above 0 except the genesis configuration at index 1; this
     * codec holds the same line, so a runner proof cannot pass what the
     * product would abort on. */
    assert(termVal > 0 ||
           (idxVal == 1 && cmdVal == KRAFT_STORAGE_CMD_CONFIG_GENESIS));

    /* SUCCESS: All validation passed. Now copy to output parameters. */
    *idx = (kraftRpcUniqueIndex)idxVal;
    *term = (kraftTerm)termVal;
    *originalCmd = (kraftStorageCmd)cmdVal;
    *len = lenValFinal;
    *entry = entryVal;

    rpc->remaining--;
    return true;
}

static void testEntryRelease(kraftRpc *rpc) {
    if (rpc->entry) {
        flexFree(rpc->entry);
        rpc->entry = NULL;
        rpc->resume = NULL;
        rpc->remaining = 0;
        rpc->len = 0;
    }
}

/* Timer management - stores timeout values in node structure */
static bool testTimerLeaderContact(kraftState *state, kraftTimerAction action) {
    testCluster *cluster = (testCluster *)state->adapterState;
    uint32_t position = UINT32_MAX;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].state == state) {
            position = i;
            break;
        }
    }

    assert(position != UINT32_MAX);
    testNode *node = &cluster->nodes[position];

    switch (action) {
    case KRAFT_TIMER_START:
    case KRAFT_TIMER_AGAIN:
        node->nextElectionTimeout =
            cluster->currentTime + testRandom(cluster->electionTimeoutMin,
                                              cluster->electionTimeoutMax);
        break;
    case KRAFT_TIMER_STOP:
        node->nextElectionTimeout = UINT64_MAX;
        break;
    }

    return true;
}

static bool testTimerHeartbeat(kraftState *state, kraftTimerAction action) {
    testCluster *cluster = (testCluster *)state->adapterState;
    uint32_t position = UINT32_MAX;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].state == state) {
            position = i;
            break;
        }
    }

    assert(position != UINT32_MAX);
    testNode *node = &cluster->nodes[position];

    switch (action) {
    case KRAFT_TIMER_START:
    case KRAFT_TIMER_AGAIN:
        node->nextHeartbeatTimeout =
            cluster->currentTime + cluster->heartbeatInterval;
        break;
    case KRAFT_TIMER_STOP:
        node->nextHeartbeatTimeout = UINT64_MAX;
        break;
    }

    return true;
}

static bool testTimerElectionBackoff(kraftState *state,
                                     kraftTimerAction action) {
    /* Reuse leader contact timer logic */
    return testTimerLeaderContact(state, action);
}

/* Build a configuration payload as whole member records
 * (kraftConfigPayloadBuild).  Caller owns the returned flex and frees
 * with flexFree.  Every fold parses it whole and seats each record
 * under testNodeIdForEndpoint's id. */
flex *testNetEncodeFlexRoles(const kraftIp *ips, const kraftMemberRole *roles,
                             size_t count) {
    kraftMemberRecord *records = zcalloc(count ? count : 1, sizeof(*records));
    assert(records);
    for (size_t i = 0; i < count; i++) {
        records[i].ip = ips[i];
        records[i].role = roles ? roles[i] : KRAFT_MEMBER_VOTER;
    }
    flex *f = kraftConfigPayloadBuild(records, count);
    zfree(records);
    return f;
}

flex *testNetEncodeFlex(const kraftIp *ips, size_t count) {
    return testNetEncodeFlexRoles(ips, NULL, count);
}

void testClusterMemberRecords(uint32_t nodeCount, uint64_t idBase,
                              kraftMemberRecord *out) {
    for (uint32_t j = 0; j < nodeCount; j++) {
        memset(&out[j], 0, sizeof(out[j]));
        testClusterMemberIps(1, idBase + j, &out[j].ip);
        out[j].role = KRAFT_MEMBER_VOTER;
    }
}

/* THE HARNESS'S IDENTITY DERIVATION: the inverse of its wire
 * convention (port = 7000 + id), bound on every state it builds, so
 * every fold seats a record under the id the harness seated its node
 * at.  Pure, and one function for every member of every cluster.  A
 * port at or below 7000 names nobody (id 0), and an entry naming one is
 * refused whole by the fold. */
kraftNodeId testNodeIdForEndpoint(const char *host, size_t hostLen, int port) {
    (void)host;
    (void)hostLen;
    return port > 7000 ? (kraftNodeId)(port - 7000) : 0;
}

/* ====================================================================
 * Raft Figure 2 persistent state — the harness's durable home
 *
 * Every RAFT-mode state this harness builds is an embedder WITH a
 * store, because that is the only posture kraft supports: a term or a
 * vote is acted on ONLY after it has been recorded somewhere that can
 * refuse.  The store is this node's own `persistedTermVote` slot —
 * per state, found the way every other callback in this file finds its
 * node (adapterState -> the cluster -> the entry whose state is ours),
 * and freed with the cluster because it lives inside it.
 *
 * Volatile is not a weaker contract here, it is the same one at this
 * harness's scale: the suite never restarts a node's process, so
 * process-lifetime memory survives everything a test can do to a node,
 * and what a test CAN do — zero the slot — is precisely the lost-store
 * case, which the restore path then reads as virgin.
 * ==================================================================== */
static testNode *testNodeForState(kraftState *state) {
    testCluster *cluster = (testCluster *)state->adapterState;
    if (!cluster) {
        return NULL;
    }
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].state == state) {
            return &cluster->nodes[i];
        }
    }
    return NULL;
}

static bool testPersistSaveTermVote(kraftState *state, kraftTerm term,
                                    kraftRunId votedFor) {
    testNode *node = testNodeForState(state);
    if (!node) {
        /* No slot to write into is a FAILED write, never a quiet
         * success — the whole point of the hook.  kraft rolls the
         * enclosing grant / candidacy / adoption back. */
        return false;
    }
    node->persistedTermVote.term = term;
    node->persistedTermVote.votedFor = votedFor;
    return true;
}

static bool testPersistLoadTermVote(kraftState *state, kraftTerm *term,
                                    kraftRunId *votedFor) {
    testNode *node = testNodeForState(state);
    if (!node) {
        return false;
    }
    /* A zeroed slot reports the virgin record (term 0 / vote 0), which
     * is what kraftStateRestorePersistentTermVote expects from a store
     * that has never been written. */
    *term = node->persistedTermVote.term;
    *votedFor = node->persistedTermVote.votedFor;
    return true;
}

/* ====================================================================
 * Cluster Management
 * ==================================================================== */
static testCluster *testClusterBuild_(uint32_t nodeCount, uint64_t idBase,
                                      bool fromGenesis);

testCluster *testClusterNew(uint32_t nodeCount) {
    return testClusterBuild_(nodeCount, TEST_CLUSTER_ID_BASE, false);
}

testCluster *testClusterNewWithIdBase(uint32_t nodeCount, uint64_t idBase) {
    return testClusterBuild_(nodeCount, idBase, false);
}

testCluster *testClusterNewGenesis(uint32_t nodeCount) {
    return testClusterBuild_(nodeCount, TEST_CLUSTER_ID_BASE, true);
}

/* The members of a harness cluster as one contiguous list, in the
 * address convention every node of it is built with: host `127.0.0.<id>`,
 * port `7000 + id`. */
void testClusterMemberIps(uint32_t nodeCount, uint64_t idBase, kraftIp *out) {
    for (uint32_t j = 0; j < nodeCount; j++) {
        const uint64_t id = idBase + j;
        memset(&out[j], 0, sizeof(out[j]));
        snprintf(out[j].ip, sizeof(out[j].ip), "127.0.0.%" PRIu64, id);
        out[j].port = (int)(7000 + id);
        out[j].family = KRAFT_IPv4;
        out[j].outbound = true;
    }
}

uint64_t testClusterNodeId(const testCluster *cluster, uint32_t position) {
    assert(position < cluster->nodeCount);
    return cluster->nodes[position].state->self->nodeId;
}

void testClusterNodeIds(const testCluster *cluster, uint64_t *out) {
    for (uint32_t p = 0; p < cluster->nodeCount; p++) {
        out[p] = testClusterNodeId(cluster, p);
    }
}

uint64_t testClusterIdAfter(const testCluster *cluster, uint64_t id,
                            uint32_t k) {
    for (uint32_t p = 0; p < cluster->nodeCount; p++) {
        if (testClusterNodeId(cluster, p) == id) {
            return testClusterNodeId(cluster, (p + k) % cluster->nodeCount);
        }
    }
    return 0;
}

/* THE SIMULATION'S CLOCK, installed in every state it builds
 * (kraftInternals.clock).  The harness's virtual microseconds, so every
 * kraft time read (contact, check-quorum, ReadIndex and transfer expiry,
 * the catch-up and apply budgets) moves with the simulation, never with
 * the host: a seed replays the same on any build and any load.  Relaxed
 * atomic, because reader threads (kraft-sim -R) read it too. */
static uint64_t testClusterClockNowUs_(void *ctx) {
    const testCluster *cluster = ctx;
    return __atomic_load_n(&cluster->currentTime, __ATOMIC_RELAXED);
}

/* Work that takes time inside the simulation (an apply that models a slow
 * state machine) advances the simulation's clock by its duration, so
 * every budget that measures it (kraftApplyCommitted' pass budget) sees it on
 * the same clock as everything else, and a seed still replays exactly. */
void testClusterClockAdvanceUs(testCluster *cluster, uint64_t us) {
    __atomic_fetch_add(&cluster->currentTime, us, __ATOMIC_RELAXED);
}

testCluster *testClusterOfState(const kraftState *state) {
    return state && state->internals.clock.nowUs == testClusterClockNowUs_
               ? (testCluster *)state->internals.clock.ctx
               : NULL;
}

/* `fromGenesis` false: every node's peers are seated directly, with no
 * log entry.  True: no peer is seated; each node writes the genesis
 * configuration entry naming all `nodeCount` members as the first entry
 * of its log, and its membership is that entry's fold. */
static testCluster *testClusterBuild_(uint32_t nodeCount, uint64_t idBase,
                                      bool fromGenesis) {
    assert(nodeCount <= TEST_MAX_NODES);
    assert(nodeCount >= 1);
    /* Base 0 would seat position 0 at the unset identity, a node kraft
     * cannot name.  Refused by building nothing, so the refusal holds
     * where the assert compiles out. */
    assert(idBase != 0);
    if (idBase == 0) {
        return NULL;
    }

    testCluster *cluster = zcalloc(1, sizeof(testCluster));
    cluster->nodeCount = nodeCount;
    cluster->idBase = idBase;
    cluster->currentLeader = UINT32_MAX;
    cluster->currentTerm = 0;

    /* Initialize network */
    networkInitMessages(&cluster->network);
    cluster->network.mode = TEST_NETWORK_RELIABLE;
    cluster->network.dropRate = 0.0;
    cluster->network.minDelay = 0;
    cluster->network.maxDelay = 0;

    /* Default timing configuration */
    cluster->electionTimeoutMin = 150000; /* 150ms */
    cluster->electionTimeoutMax = 300000; /* 300ms */
    cluster->heartbeatInterval = 50000;   /* 50ms */

    cluster->enableInvariantChecking = true;
    cluster->invariantCheckInterval = 10000; /* Check every 10ms */

    /* Create nodes */
    for (uint32_t i = 0; i < nodeCount; i++) {
        cluster->nodes[i].crashed = false;
        cluster->nodes[i].paused = false;
        cluster->nodes[i].nextElectionTimeout = UINT64_MAX;
        cluster->nodes[i].nextHeartbeatTimeout = UINT64_MAX;

        /* Create Kraft state, on the simulation's clock (installed before
         * kraftStateInitRaft, as the clock contract requires). */
        kraftState *state = kraftStateNew();
        state->internals.clock.nowUs = testClusterClockNowUs_;
        state->internals.clock.ctx = cluster;
        cluster->nodes[i].state = state;

        /* Set up cluster configuration.  kraftStateInitRaft COPIES the
         * array and its entries, so they live on this stack frame: every
         * simulated cluster built under asan checks that kraft keeps
         * nothing of the caller's. */
        kraftIp ipStore[TEST_MAX_NODES];
        kraftIp *ips[TEST_MAX_NODES];
        memset(ipStore, 0, sizeof(ipStore));
        for (uint32_t j = 0; j < nodeCount; j++) {
            ips[j] = &ipStore[j];
            snprintf(ips[j]->ip, sizeof(ips[j]->ip), "127.0.0.%" PRIu64,
                     idBase + j);
            ips[j]->port = (int)(7000 + idBase + j);
            ips[j]->family = KRAFT_IPv4;
            ips[j]->outbound = true;
        }

        kraftStateInitRaft(state, nodeCount, ips, 1, idBase + i);

        /* Add all other nodes to this node's cluster configuration.
         *
         * ONE MEMBERSHIP SECTION AROUND THE WHOLE SEED
         * (INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION), because
         * `kraftStateInitRaft` above already published this state's
         * FIRST view — the one naming self alone — and a bare
         * `vecPtrPush` here would leave that view standing while the
         * live OLD set grew to `nodeCount`.  Every view consumer would
         * then be deciding about a one-member cluster: the election
         * tally's threshold in particular becomes MAJORITY(1) == 1, and
         * this node's own self-ballot carries every round it opens.
         * The whole seed is ONE logical mutation, so it is ONE section
         * and ONE publication rather than `nodeCount - 1` of them. */
        kraftMembershipMutateBegin(state);
        for (uint32_t j = 0; !fromGenesis && j < nodeCount; j++) {
            if (j != i) { /* Don't add ourselves again */
                kraftNode *node = kraftNodeNew(NULL);
                node->clusterId = 1;
                node->nodeId = idBase + j;
                node->runId = idBase + j;
                node->isOurself = false;

                /* Add to old configuration THROUGH THE ONE FUNNEL into
                 * a verified set.  Every production seat by
                 * construction (the embedder's peer registration, the
                 * self seed) reaches the voter vec through
                 * kraftNodeForceVerify, which stamps KRAFT_NODE_VERIFIED;
                 * a harness seat goes through the same funnel so the
                 * simulator builds no node a production seat could not.
                 * Inside the section the funnel's contract requires. */
                kraftNodeForceVerify(_NODES_OLD(state), node);
            }
        }
        kraftMembershipMutateEnd(state);

        /* Initialize in-memory storage for testing */
        state->log.kvidx.interface = kvidxInterfaceSqlite3;
        kvidxOpen(KRAFT_ENTRIES(state), ":memory:", NULL);

        /* Inject test callbacks */
        state->adapterState = cluster;
        state->internals.rpc.sendRpc = testNetworkSendRpc;
        state->internals.server.begin = testServerBegin;
        state->internals.callbacks.timeout = testCallbackTimeout;
        state->internals.protocol.encodeRpc = testProtocolEncode;
        state->internals.protocol.freeRpc = testProtocolFree;
        state->internals.protocol.populateRpcFromClient = testProtocolPopulate;
        state->internals.data.apply = testDataApply;
        state->internals.timer.leaderContactTimer = testTimerLeaderContact;
        state->internals.timer.heartbeatTimer = testTimerHeartbeat;
        state->internals.timer.electionBackoffTimer = testTimerElectionBackoff;
        state->internals.election.vote = kraftRpcRequestVote;
        /* THE TIMER'S EXPIRY ENTRY, matching every other embedder: the
         * slot is reached only from a heartbeat-timer expiry, and that
         * is the one broadcast route that counts a cadence beat. */
        state->internals.election.sendHeartbeat = kraftRpcHeartbeatTimerFired;
        /* Figure 2 persistent state — wired BEFORE any timer can arm,
         * so the first campaign or vote grant this node ever runs
         * already persists-then-acts.  Mandatory: kraft refuses to act
         * on a term or a vote it had nowhere to record. */
        state->internals.persistState.saveTermVote = testPersistSaveTermVote;
        state->internals.persistState.loadTermVote = testPersistLoadTermVote;
        state->internals.entry.encode = testEntryEncode;
        state->internals.entry.encodeBulk = testEntryEncodeBulk;
        state->internals.entry.decode = testEntryDecode;
        state->internals.entry.release = testEntryRelease;
        /* THE IDENTITY DERIVATION, bound before the first fold: every
         * configuration entry is seated by it (no transport hook is
         * installed — the harness's network finds a peer by its id). */
        state->config.nodeIdForEndpoint = testNodeIdForEndpoint;

        if (fromGenesis) {
            /* The log is open and the derivation is bound, so the entry
             * can be written and folded.  No peer is seated yet, so the
             * fold creates each one. */
            kraftMemberRecord members[TEST_MAX_NODES];
            testClusterMemberRecords(nodeCount, idBase, members);
            flex *payload = kraftGenesisPayloadBuild(1, members, nodeCount);
            assert(payload);
            const kraftGenesisOutcome wrote = kraftStateBootstrapGenesis(
                state, (const uint8_t *)payload, flexBytes(payload));
            flexFree(payload);
            assert(wrote == KRAFT_GENESIS_WRITTEN);
            (void)wrote;
        }
    }

    /* Initialize invariant tracking structures */
    cluster->stateMachineHistory.commandHashes =
        zcalloc(1000, sizeof(uint64_t));
    cluster->stateMachineHistory.maxIndex = 0;
    cluster->stateMachineHistory.capacity = 1000;

    cluster->appendOnlyTracking.highWaterMark =
        zcalloc(TEST_MAX_NODES, sizeof(kraftRpcUniqueIndex));
    /* Allocate 2D array for per-node term tracking */
    cluster->appendOnlyTracking.highWaterTerm =
        zcalloc(TEST_MAX_NODES, sizeof(kraftTerm *));
    for (uint32_t i = 0; i < TEST_MAX_NODES; i++) {
        cluster->appendOnlyTracking.highWaterTerm[i] =
            zcalloc(10000, sizeof(kraftTerm));
    }
    cluster->appendOnlyTracking.highWaterNodeTerm =
        zcalloc(TEST_MAX_NODES, sizeof(kraftTerm));

    return cluster;
}

void testClusterFree(testCluster *cluster) {
    if (!cluster) {
        return;
    }

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].state) {
            /* Close storage before freeing state */
            kvidxClose(KRAFT_ENTRIES(cluster->nodes[i].state));
            kraftStateFree(cluster->nodes[i].state);
        }
    }

    /* Free invariant tracking structures */
    zfree(cluster->stateMachineHistory.commandHashes);
    zfree(cluster->appendOnlyTracking.highWaterMark);
    /* Free 2D highWaterTerm array */
    if (cluster->appendOnlyTracking.highWaterTerm) {
        for (uint32_t i = 0; i < TEST_MAX_NODES; i++) {
            zfree(cluster->appendOnlyTracking.highWaterTerm[i]);
        }
        zfree(cluster->appendOnlyTracking.highWaterTerm);
    }
    zfree(cluster->appendOnlyTracking.highWaterNodeTerm);

    /* Free performance profiling structures */
    zfree(cluster->perfMetrics.rpcLatency.samples);
    zfree(cluster->perfMetrics.commitLatency.samples);
    zfree(cluster->perfMetrics.electionLatency.samples);

    networkFreeMessages(&cluster->network);
    zfree(cluster);
}

void testClusterStart(testCluster *cluster) {
    /* Atomic: the states' clock (testClusterClockNowUs_) may read it from
     * a reader thread (kraft-sim -R). */
    __atomic_store_n(&cluster->currentTime, 0, __ATOMIC_RELAXED);

    /* Initialize election timeouts for all nodes */
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        testNode *node = &cluster->nodes[i];
        node->nextElectionTimeout = testRandom(cluster->electionTimeoutMin,
                                               cluster->electionTimeoutMax);
    }
}

/* ====================================================================
 * Simulation Engine
 * ==================================================================== */
static void processTimeouts(testCluster *cluster) {
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        testNode *node = &cluster->nodes[i];

        if (node->crashed || node->paused) {
            continue;
        }

        kraftState *state = node->state;

        /* Check election timeout */
        if (node->nextElectionTimeout <= cluster->currentTime &&
            node->nextElectionTimeout != UINT64_MAX) {
            node->electionsStarted++;
            cluster->totalElections++;

            /* Trigger election (pre-vote if enabled, otherwise direct vote) */
            if (state->config.enablePreVote) {
                kraftRpcRequestPreVote(state);
            } else {
                kraftRpcRequestVote(state);
            }

            /* Reset timeout */
            node->nextElectionTimeout =
                cluster->currentTime + testRandom(cluster->electionTimeoutMin,
                                                  cluster->electionTimeoutMax);
        }

        /* Check heartbeat timeout (leader only).
         *
         * THIS IS THE SIMULATED HEARTBEAT TIMER'S EXPIRY, so it enters
         * through the beat-counting entry point exactly as a real
         * embedder's timer does.  The simulation's clock is installed as
         * every state's (testClusterClockNowUs_, at the state's
         * construction above), so the catch-up backstop's millisecond
         * arm and its beat arm both run on `cluster->currentTime`; this
         * entry point is what drives the beat arm, on the simulated
         * timer's own expiry.
         *
         * THE SIMULATED SLOT CONSUMES ON FIRE, as the embedder's does:
         * it is cleared before the fire and armed again only by kraft's
         * own START or AGAIN (testTimerHeartbeat), so a pass that leaves
         * its leader leading without re-arming is seen here exactly as
         * the product sees it.  Clearing BEFORE the fire is
         * load-bearing: a due left in the past would be taken as the
         * next event by testClusterTick and move currentTime backwards
         * to it. */
        if (IS_LEADER(state->self) &&
            node->nextHeartbeatTimeout <= cluster->currentTime &&
            node->nextHeartbeatTimeout != UINT64_MAX) {
            node->nextHeartbeatTimeout = UINT64_MAX;
            kraftRpcHeartbeatTimerFired(state);
        }
    }
}

/* Delivery of every due message.  The sim has no incarnations and no
 * restart reset: a recovered node is the same process, and recover
 * delivers its pre-crash messages, so a sim reset on recover, if one is
 * ever added, must purge the recovered node's in-flight messages first,
 * or the sim delivers what the transport's restart edge forbids. */
/* THE HARNESS'S SELF-RETIRE LEVEL — kraft's reference embedder applying
 * the one rule every embedder owns (kraft.h, the retire latch): a
 * NOT_A_MEMBER reply delivered to `node` is counted, and when it proves
 * the node is not a member of a committed configuration it holds or
 * must reach (kraftStateExcludedByRefusal, on the reply's excluding
 * epoch, its digest and the refuser's committed term that rides
 * `leaderCommit` on a named reply), the node latches its retire
 * and folds an open END that excludes it (the commit transition a lost
 * farewell would have run).  No step-down and no timer stop: the latch
 * lowers eligibility, and the ineligible entry then sends no probe.
 * Run on the sim thread, every simulated state's owner, after kraft
 * processed the reply.  A node already ineligible is left alone, which
 * keeps the retire one-shot. */
static void testNodeSelfRetireLevel_(testNode *node, const kraftRpc *rpc) {
    if ((uint64_t)rpc->cmd != KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER &&
        (uint64_t)rpc->cmd != KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER) {
        return;
    }
    node->notAMemberDelivered++;
    const kraftViewConfigEpoch excluding = rpc->excludingEpoch;
    const uint64_t excludingDigest = rpc->previousDigest;
    const kraftTerm committedTerm = (kraftTerm)rpc->leaderCommit;
    if (!kraftStateSelfVoterEligible(node->state) ||
        !kraftStateExcludedByRefusal(node->state, excluding, excludingDigest,
                                     committedTerm)) {
        return;
    }
    kraftStateSelfRetireLatch(node->state);
    (void)kraftRpcCompleteOpenEndPhaseSelfRemoved(node->state);
    node->selfRetiredByRefusal++;
}

/* THE HARNESS'S ADOPTION into `node`'s known-peers table: an object for
 * `id`, built as kraft's fold builds a fresh member, adopted when the
 * state holds no object for `id`.  Its two producers are a sender whose
 * frame kraft answers (processMessages, by kraftRpcCmdSenderNeed) and the
 * leader the simulation's directory reports
 * (testClusterDirectoryAdoptLeader).  Returns the
 * adopted object, or NULL when the table refused it (the id is already
 * held, or it is this node's own). */
static kraftNode *testNodeAdoptPeer_(testNode *node, kraftNodeId id) {
    kraftNode *fresh = kraftNodeNew(kraftClientNew(node->state, NULL));
    fresh->clusterId = 1;
    fresh->nodeId = id;
    fresh->runId = id;
    fresh->isOurself = false;
    fresh->status = KRAFT_NODE_VERIFIED;
    if (kraftStateKnownPeerAdopt(node->state, fresh)) {
        return fresh;
    }
    kraftNodeFree(node->state, fresh);
    return NULL;
}

static void processMessages(testCluster *cluster) {
    while (true) {
        testMessage *msg =
            networkDequeueMessage(&cluster->network, cluster->currentTime);
        if (!msg) {
            break;
        }

        testNode *toNode = &cluster->nodes[msg->toNode];

        if (!toNode->crashed && !toNode->paused) {
            /* Deserialize and process */
            kraftRpc rpc = {0};
            memcpy(&rpc, msg->data, sizeof(kraftRpc));
            /* The intake instant is process-local and never on the wire:
             * this harness's codec copies the whole struct, so the copy
             * states none (0 = the frame is handed over as it arrives). */
            rpc.intakeUs = 0;

            /* Deserialize flex data if present */
            if (rpc.entry) {
                uintptr_t offset = (uintptr_t)rpc.entry;
                size_t flexSize = msg->len - offset;
                /* A flex is a datakit object: every flex API that
                 * grows one reallocs through the datakit allocator, so
                 * the copy is minted there too. */
                flex *flexData = zmalloc(flexSize);
                memcpy(flexData, msg->data + offset, flexSize);
                rpc.entry = flexData;
                rpc.resume = flexHead(rpc.entry);
            }

            /* Set source node - find the receiver's kraftNode instance for the
             * sender */
            rpc.src = NULL;
            const uint64_t senderNodeId =
                cluster->nodes[msg->fromNode].state->self->nodeId;

            if (senderNodeId == toNode->state->self->nodeId) {
                rpc.src = toNode->state->self;
            } else {
                /* The receiver's own object for the sender: a run of its
                 * configuration, or the known-peers table.  A sender
                 * known nowhere is created and kept in the table only
                 * for a frame kraft answers to it (an ADDRESS frame,
                 * kraftRpcCmdSenderNeed), as an embedder adopts at its
                 * handoff; any other frame from it is served with no
                 * object.  The adopted id needs no zero guard: the
                 * sender is always a node this cluster built, seated at
                 * its base (at least 1) plus its position, so it is
                 * never the unset id. */
                rpc.src = kraftStateResolvePeer(toNode->state, senderNodeId);
                if (!rpc.src && kraftRpcCmdSenderNeed(rpc.cmd) ==
                                    KRAFT_RPC_SENDER_NEEDS_ADDRESS) {
                    rpc.src = testNodeAdoptPeer_(toNode, senderNodeId);
                }
            }

            /* A reply from a sender this state holds no record for is
             * DROPPED, exactly as an embedder's adapter drops it — the
             * RECORD class's contract (kraftRpcCmdSenderNeed); a NOTHING
             * frame from such a sender is dispatched with `rpc.src`
             * NULL. */
            if (!rpc.src && kraftRpcCmdSenderNeed(rpc.cmd) ==
                                KRAFT_RPC_SENDER_NEEDS_RECORD) {
                cluster->unresolvedReplyDropped++;
            } else {
                kraftRpcStatus status;
                kraftRpcProcess(toNode->state, &rpc, &status);
                testNodeSelfRetireLevel_(toNode, &rpc);
            }

            /* Free deserialized flex data */
            if (rpc.entry) {
                zfree(rpc.entry);
            }

            toNode->msgsReceived++;
            cluster->network.totalDelivered++;
        }

        networkRemoveFirstMessage(&cluster->network);
    }
}

void testClusterTick(testCluster *cluster, uint64_t microseconds) {
    uint64_t targetTime = cluster->currentTime + microseconds;

    while (cluster->currentTime < targetTime) {
        /* Find next event time */
        uint64_t nextEvent = targetTime;

        /* Check for pending messages */
        if (cluster->network.messageCount > 0) {
            nextEvent = cluster->network.messages[0].deliveryTime;
            if (nextEvent > targetTime) {
                nextEvent = targetTime;
            }
        }

        /* Check for timeouts */
        for (uint32_t i = 0; i < cluster->nodeCount; i++) {
            if (!cluster->nodes[i].crashed && !cluster->nodes[i].paused) {
                if (cluster->nodes[i].nextElectionTimeout < nextEvent) {
                    nextEvent = cluster->nodes[i].nextElectionTimeout;
                }
                /* Only consider heartbeat timeout if node is actually a leader
                 */
                if (IS_LEADER(cluster->nodes[i].state->self) &&
                    cluster->nodes[i].nextHeartbeatTimeout < nextEvent) {
                    nextEvent = cluster->nodes[i].nextHeartbeatTimeout;
                }
            }
        }

        /* Advance time to next event, FORWARD ONLY: work inside an event
         * may itself advance the clock (testClusterClockAdvanceUs, a slow
         * apply), and an event whose time has passed then fires on this
         * pass, as on a real loop that fell behind.  The clock contract
         * forbids it going backwards.  Atomic: every state's clock reads
         * it (testClusterClockNowUs_), reader threads included. */
        if (nextEvent > cluster->currentTime) {
            __atomic_store_n(&cluster->currentTime, nextEvent,
                             __ATOMIC_RELAXED);
        }

        /* Process events */
        processTimeouts(cluster);
        processMessages(cluster);

        /* Check invariants periodically */
        if (cluster->enableInvariantChecking &&
            cluster->currentTime - cluster->lastInvariantCheck >=
                cluster->invariantCheckInterval) {
            testClusterCheckInvariants(cluster);
            cluster->lastInvariantCheck = cluster->currentTime;
        }
    }
}

void testClusterRunUntil(testCluster *cluster, bool (*condition)(testCluster *),
                         uint64_t maxTime) {
    uint64_t startTime = cluster->currentTime;

    while (!condition(cluster)) {
        testClusterTick(cluster, 1000); /* Tick in 1ms increments */

        if (cluster->currentTime - startTime >= maxTime) {
            fprintf(stderr,
                    "NOTICE: Condition not met within %" PRIu64
                    " us - continuing anyway\n",
                    maxTime);
            fprintf(stderr, "  (This is not an error - consider increasing "
                            "timeout if this happens frequently)\n");
            fflush(stderr);
            break;
        }
    }
}

static bool hasLeader(testCluster *cluster) {
    return testClusterGetLeader(cluster) != UINT32_MAX;
}

void testClusterRunUntilLeaderElected(testCluster *cluster, uint64_t maxTime) {
    testClusterRunUntil(cluster, hasLeader, maxTime);
}

void testClusterRunUntilQuiet(testCluster *cluster, uint64_t quietPeriod) {
    const uint64_t startTime = cluster->currentTime;
    uint64_t lastActivity = cluster->currentTime;
    uint64_t lastMessageCount = cluster->network.totalDelivered;

    /* A healthy cluster with an elected leader delivers heartbeats every
     * heartbeatInterval, so when quietPeriod exceeds that interval the
     * network NEVER goes message-quiet and a pure quiet-wait spins
     * forever.  Bound the total simulated wait: by the time the bound is
     * reached the cluster has run many heartbeat/ack rounds at steady
     * state, which is exactly the "settled" condition callers want. */
    const uint64_t maxTotal = quietPeriod * 25;

    while (cluster->currentTime - lastActivity < quietPeriod) {
        testClusterTick(cluster, 1000);

        if (cluster->network.totalDelivered != lastMessageCount) {
            lastActivity = cluster->currentTime;
            lastMessageCount = cluster->network.totalDelivered;
        }

        if (cluster->currentTime - startTime >= maxTotal) {
            break;
        }
    }
}

/* ====================================================================
 * State Inspection
 * ==================================================================== */
uint32_t testClusterGetLeader(testCluster *cluster) {
    uint32_t leader = UINT32_MAX;
    kraftTerm leaderTerm = 0;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        if (IS_LEADER(state->self)) {
            if (state->self->consensus.term > leaderTerm) {
                leader = i;
                leaderTerm = state->self->consensus.term;
            } else if (state->self->consensus.term == leaderTerm &&
                       leader != UINT32_MAX) {
                /* Multiple leaders in same term! */
                fprintf(stderr, "ERROR: Multiple leaders in term %" PRIu64 "\n",
                        leaderTerm);
                return UINT32_MAX;
            }
        }
    }

    return leader;
}

/* THE SIMULATION'S DIRECTORY: the leader testClusterGetLeader names is
 * the leader an embedder's directory reports, and every node whose state
 * holds no object for it keeps one in its known-peers table (kraft.h,
 * `knownPeers`), so its probe asks that leader even when its own
 * configuration names no current member.  An address only: what a probe
 * learns stays the leader's committed configuration. */
void testClusterDirectoryAdoptLeader(testCluster *cluster) {
    const uint32_t leader = testClusterGetLeader(cluster);
    if (leader == UINT32_MAX) {
        return;
    }
    const kraftNodeId leaderId = cluster->nodes[leader].state->self->nodeId;
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        testNode *node = &cluster->nodes[i];
        if (i == leader || node->crashed ||
            kraftStateResolvePeer(node->state, leaderId)) {
            continue;
        }
        (void)testNodeAdoptPeer_(node, leaderId);
    }
}

uint64_t testClusterGetMaxTerm(testCluster *cluster) {
    kraftTerm maxTerm = 0;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftTerm term = cluster->nodes[i].state->self->consensus.term;
        if (term > maxTerm) {
            maxTerm = term;
        }
    }

    return maxTerm;
}

bool testClusterHasConsistentLeader(testCluster *cluster) {
    uint32_t leader = testClusterGetLeader(cluster);
    if (leader == UINT32_MAX) {
        return false;
    }

    /* Check that all nodes agree */
    kraftTerm leaderTerm = cluster->nodes[leader].state->self->consensus.term;

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (i == leader || cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        if (IS_LEADER(state->self) &&
            state->self->consensus.term == leaderTerm) {
            return false; /* Another leader in same term */
        }
    }

    return true;
}

/* ====================================================================
 * Invariant Checking
 * ==================================================================== */

/* THE HARNESS READS EVERY LOG UNDER `logReadLock`, the contract kraft.h
 * states at the lock: the kvidx sqlite adapter returns row data as
 * pointers into a shared prepared-statement buffer that the NEXT call on
 * the same instance, from any thread, overwrites.  These checkers run on
 * the simulation thread while other threads may read the same log (the
 * kraft-sim off-thread readers call kraftLogReadEntryTermCmd, which locks);
 * an unlocked read here then compares another row's bytes and reports a
 * violation that never happened.  So: lock, read, copy out what is
 * needed, unlock — exactly the shape the contract prescribes. */
static bool testLogMaxKey(kraftState *st, kraftRpcUniqueIndex *max) {
    pthread_mutex_lock(&st->logReadLock);
    const bool ok = kvidxReadMaxKey(KRAFT_ENTRIES(st), max) == KVIDX_OK;
    pthread_mutex_unlock(&st->logReadLock);
    return ok;
}

/* (term, cmd, len) of the entry at `idx`; the payload is not read. */
static bool testLogGetScalars(kraftState *st, kraftRpcUniqueIndex idx,
                              kraftTerm *term, uint64_t *cmd, size_t *len) {
    const uint8_t *data = NULL;
    uint64_t t = 0, c = 0;
    size_t n = 0;
    pthread_mutex_lock(&st->logReadLock);
    const bool ok =
        kvidxRead(KRAFT_ENTRIES(st), idx, &t, &c, &data, &n) == KVIDX_OK;
    pthread_mutex_unlock(&st->logReadLock);
    *term = t;
    *cmd = c;
    *len = n;
    return ok;
}

/* As above, plus a private zmalloc'd copy of the payload (NULL when
 * empty) that the caller releases with zfree. */
static bool testLogGetCopy(kraftState *st, kraftRpcUniqueIndex idx,
                           kraftTerm *term, uint64_t *cmd, uint8_t **copy,
                           size_t *len) {
    const uint8_t *data = NULL;
    uint64_t t = 0, c = 0;
    size_t n = 0;
    uint8_t *out = NULL;
    pthread_mutex_lock(&st->logReadLock);
    const bool ok =
        kvidxRead(KRAFT_ENTRIES(st), idx, &t, &c, &data, &n) == KVIDX_OK;
    if (ok && n > 0) {
        out = zmalloc(n);
        memcpy(out, data, n);
    }
    pthread_mutex_unlock(&st->logReadLock);
    *term = t;
    *cmd = c;
    *len = ok ? n : 0;
    *copy = out;
    return ok;
}

bool testInvariantElectionSafety(testCluster *cluster) {
    /* At most one leader per term */

    uint32_t leaderCount[1000] = {0}; /* Assume max 1000 terms */
    uint32_t leaderNodes[1000] = {0}; /* Track which node is leader */

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        if (IS_LEADER(state->self)) {
            kraftTerm term = state->self->consensus.term;
            if (term < 1000) {
                if (leaderCount[term] == 0) {
                    leaderNodes[term] = i;
                }
                leaderCount[term]++;

                if (leaderCount[term] > 1) {
                    fprintf(
                        stderr,
                        "INVARIANT VIOLATION: Multiple leaders in term %" PRIu64
                        "\n",
                        term);
                    fprintf(
                        stderr,
                        "  Node %u and Node %u both think they are leader\n",
                        leaderNodes[term], i);
                    fprintf(stderr,
                            "  Node %u: votedFor=%" PRIu64 ", votes(old)=%u\n",
                            leaderNodes[term],
                            (uint64_t)KRAFT_VOTED_FOR(
                                cluster->nodes[leaderNodes[term]].state),
                            kraftElectionTallyCountOld(
                                cluster->nodes[leaderNodes[term]].state));
                    fprintf(stderr,
                            "  Node %u: votedFor=%" PRIu64 ", votes(old)=%u\n",
                            i, (uint64_t)KRAFT_VOTED_FOR(state),
                            kraftElectionTallyCountOld(state));
                    return false;
                }
            }
        }
    }

    return true;
}

/* ====================================================================
 * Leader Append-Only Invariant
 *
 * Raft Safety Property #2:
 * "A leader never overwrites or deletes entries in its log;
 *  it only appends new entries."
 *
 * Implementation:
 * Track the highest log index for each node when it's a leader.
 * If a node becomes leader again, verify all previously logged
 * entries are still present with same terms.
 *
 * A LOG IS ITS CUT BOUND PLUS ITS BODY (Raft §7): compaction behind the
 * member's own store floor removes no entry from the log, it moves the
 * prefix into the bound.  So an index at or below a CUT bound is held —
 * the one AT the bound by the bound's own (index, term), every one below
 * it as the covered, committed prefix — and the high-water mark is the
 * log's last index, `max(body max, bound)`.  A SEAT bound holds nothing
 * (a seat never leads).
 * ==================================================================== */
bool testInvariantLeaderAppendOnly(testCluster *cluster) {
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;

        /* Get current max index for this node: the body's, or the CUT
         * bound when the body does not pass it. */
        kraftRpcUniqueIndex currentMax = 0;
        testLogMaxKey(state, &currentMax);
        const kraftRpcUniqueIndex cutBound =
            state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT
                ? state->snapshot.lastIncludedIndex
                : 0;
        if (currentMax < cutBound) {
            currentMax = cutBound;
        }

        /* If this node is a leader, check against historical high water mark */
        if (IS_LEADER(state->self)) {
            /* Check if this node's term has changed since last check.
             * If so, reset high water mark - this is a new leadership period.
             * Also clear the global highWaterTerm entries for this node's
             * range. */
            kraftTerm prevNodeTerm =
                cluster->appendOnlyTracking.highWaterNodeTerm[i];
            if (prevNodeTerm != state->self->consensus.term) {
                kraftRpcUniqueIndex prevMax =
                    cluster->appendOnlyTracking.highWaterMark[i];
                D("Node %u term changed from %" PRIu64 " to %" PRIu64
                  ", resetting high water mark (was %" PRIu64 ")",
                  i, prevNodeTerm, state->self->consensus.term, prevMax);

                /* Clear highWaterTerm for this node's previous range */
                for (kraftRpcUniqueIndex idx = 1; idx <= prevMax && idx < 10000;
                     idx++) {
                    cluster->appendOnlyTracking.highWaterTerm[i][idx] = 0;
                }

                cluster->appendOnlyTracking.highWaterMark[i] = 0;
                cluster->appendOnlyTracking.highWaterNodeTerm[i] =
                    state->self->consensus.term;
            }

            kraftRpcUniqueIndex previousMax =
                cluster->appendOnlyTracking.highWaterMark[i];

            /* Verify all entries up to previous max still exist */
            for (kraftRpcUniqueIndex idx = 1; idx <= previousMax; idx++) {
                kraftTerm oldTerm =
                    cluster->appendOnlyTracking.highWaterTerm[i][idx];
                if (oldTerm == 0) {
                    continue; /* Not tracked yet */
                }

                kraftTerm currentTerm = 0;
                size_t len;
                uint64_t cmd;

                /* Below the CUT bound: the covered prefix, held. */
                if (idx < cutBound) {
                    continue;
                }
                /* At it: the bound's own (index, term) is the entry. */
                bool exists;
                if (idx == cutBound) {
                    exists = true;
                    currentTerm = state->snapshot.lastIncludedTerm;
                } else {
                    exists =
                        testLogGetScalars(state, idx, &currentTerm, &cmd, &len);
                }

                if (!exists) {
                    fprintf(stderr,
                            "INVARIANT VIOLATION: Leader Append-Only\n");
                    fprintf(stderr,
                            "  Node %u (leader) deleted entry at index %" PRIu64
                            "\n",
                            i, idx);
                    fprintf(stderr,
                            "  Entry existed in term %" PRIu64
                            " but is now missing\n",
                            oldTerm);
                    return false;
                }

                if (currentTerm != oldTerm) {
                    fprintf(stderr,
                            "INVARIANT VIOLATION: Leader Append-Only\n");
                    fprintf(
                        stderr,
                        "  Node %u (leader) modified entry at index %" PRIu64
                        "\n",
                        i, idx);
                    fprintf(stderr,
                            "  Term changed from %" PRIu64 " to %" PRIu64 "\n",
                            oldTerm, currentTerm);

                    /* DEBUG: Dump node state */
                    fprintf(stderr, "\nDEBUG: Node %u state:\n", i);
                    fprintf(stderr, "  Term: %" PRIu64 "\n",
                            state->self->consensus.term);
                    fprintf(stderr,
                            "  PreviousMax: %" PRIu64 ", CurrentMax: %" PRIu64
                            "\n",
                            previousMax, currentMax);
                    fprintf(stderr, "  Commit index: %" PRIu64 "\n",
                            state->commitIndex);
                    fprintf(stderr,
                            "  Current index: %" PRIu64
                            ", Current term: %" PRIu64 "\n",
                            state->self->consensus.currentIndex,
                            state->self->consensus.currentTerm);

                    /* Dump first 10 log entries */
                    fprintf(stderr, "  First 10 log entries:\n");
                    for (kraftRpcUniqueIndex logIdx = 1;
                         logIdx <= 10 && logIdx <= currentMax; logIdx++) {
                        kraftTerm logTerm;
                        size_t logLen;
                        uint64_t logCmd;
                        bool logExists = testLogGetScalars(
                            state, logIdx, &logTerm, &logCmd, &logLen);
                        fprintf(stderr,
                                "    [%" PRIu64 "]: exists=%d, term=%" PRIu64
                                ", highWaterTerm=%" PRIu64 "\n",
                                logIdx, logExists, logExists ? logTerm : 0,
                                logIdx < 10000 ? cluster->appendOnlyTracking
                                                     .highWaterTerm[i][logIdx]
                                               : 0);
                    }

                    uint32_t oldNodesCount =
                        vecPtrCount(NODES_OLD_NODES(state));
                    uint32_t newNodesCount =
                        vecPtrCount(NODES_NEW_NODES(state));
                    uint32_t votesOldCount = kraftElectionTallyCountOld(state);
                    uint32_t votesNewCount = kraftElectionTallyCountNew(state);

                    fprintf(stderr, "  OLD nodes: %u\n", oldNodesCount);
                    fprintf(stderr, "  NEW nodes: %u\n", newNodesCount);
                    fprintf(stderr, "  Votes OLD: %u, Votes NEW: %u\n",
                            votesOldCount, votesNewCount);

                    return false;
                }
            }

            /* Update tracking for this leader */
            if (currentMax > previousMax) {
                cluster->appendOnlyTracking.highWaterMark[i] = currentMax;

                /* Record terms for new entries */
                for (kraftRpcUniqueIndex idx = previousMax + 1;
                     idx <= currentMax; idx++) {
                    kraftTerm term;
                    size_t len;
                    uint64_t cmd;

                    if (testLogGetScalars(state, idx, &term, &cmd, &len)) {
                        if (idx < 10000) {   /* Bounded tracking */
                            if (idx <= 10) { /* Debug first 10 entries */
                                D("Node %u: Recording highWaterTerm[%" PRIu64
                                  "] = %" PRIu64 " (was %" PRIu64 ")",
                                  i, idx, term,
                                  cluster->appendOnlyTracking
                                      .highWaterTerm[i][idx]);
                            }
                            cluster->appendOnlyTracking.highWaterTerm[i][idx] =
                                term;
                        }
                    }
                }
            }
        }
    }

    return true;
}

bool testInvariantLogMatching(testCluster *cluster) {
    /* If two logs contain entry with same index and term,
     * all preceding entries must be identical */

    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        for (uint32_t j = i + 1; j < cluster->nodeCount; j++) {
            if (cluster->nodes[j].crashed) {
                continue;
            }

            kraftState *state1 = cluster->nodes[i].state;
            kraftState *state2 = cluster->nodes[j].state;

            /* Compare logs */
            kraftRpcUniqueIndex maxIdx;
            if (!testLogMaxKey(state1, &maxIdx)) {
                continue;
            }

            for (kraftRpcUniqueIndex idx = 1; idx <= maxIdx; idx++) {
                kraftTerm term1, term2;
                uint8_t *entry1 = NULL, *entry2 = NULL;
                size_t len1, len2;
                uint64_t cmd1, cmd2;

                bool exists1 =
                    testLogGetCopy(state1, idx, &term1, &cmd1, &entry1, &len1);
                bool exists2 =
                    testLogGetCopy(state2, idx, &term2, &cmd2, &entry2, &len2);

                /* Terms match - entries must be identical */
                const bool mismatch =
                    exists1 && exists2 && term1 == term2 &&
                    (len1 != len2 ||
                     (len1 > 0 && memcmp(entry1, entry2, len1) != 0));
                zfree(entry1);
                zfree(entry2);
                if (mismatch) {
                    fprintf(stderr,
                            "INVARIANT VIOLATION: Log Matching failed "
                            "at index %" PRIu64 "\n",
                            idx);
                    return false;
                }
            }
        }
    }

    return true;
}

/* ====================================================================
 * Leader Completeness Invariant
 *
 * Raft Safety Property #4:
 * "If a log entry is committed in a given term, then that entry will
 *  be present in the logs of the leaders for all higher-numbered terms."
 *
 * Implementation:
 * For each node, track entries that have been committed (replicated to
 * majority). Verify that all future leaders contain these entries.
 * ==================================================================== */
bool testInvariantLeaderCompleteness(testCluster *cluster) {
    /* Build set of committed entries across all nodes */
    struct {
        kraftRpcUniqueIndex index;
        kraftTerm term;
        uint64_t commandHash;
    } committedEntries[1000];
    uint32_t committedCount = 0;

    /* Collect committed entries from all nodes */
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        kraftRpcUniqueIndex commitIdx = state->commitIndex;

        /* Get all committed entries */
        for (kraftRpcUniqueIndex idx = 1; idx <= commitIdx && idx <= 1000;
             idx++) {
            kraftTerm term;
            size_t len;
            uint64_t cmd;

            if (testLogGetScalars(state, idx, &term, &cmd, &len)) {
                /* Check if we've already recorded this */
                bool found = false;
                for (uint32_t c = 0; c < committedCount; c++) {
                    if (committedEntries[c].index == idx) {
                        /* Verify term matches */
                        if (committedEntries[c].term != term) {
                            fprintf(stderr, "INVARIANT VIOLATION: Committed "
                                            "entries have different terms\n");
                            fprintf(stderr,
                                    "  Index %" PRIu64 ": term %" PRIu64
                                    " vs %" PRIu64 "\n",
                                    idx, committedEntries[c].term, term);
                            return false;
                        }
                        found = true;
                        break;
                    }
                }

                if (!found && committedCount < 1000) {
                    committedEntries[committedCount].index = idx;
                    committedEntries[committedCount].term = term;
                    /* Simple hash of entry data */
                    committedEntries[committedCount].commandHash = cmd;
                    committedCount++;
                }
            }
        }
    }

    /* Verify all leaders contain all committed entries from earlier terms */
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        if (!IS_LEADER(state->self)) {
            continue;
        }

        kraftTerm leaderTerm = state->self->consensus.term;

        /* Check that leader contains all committed entries from prior terms */
        for (uint32_t c = 0; c < committedCount; c++) {
            if (committedEntries[c].term < leaderTerm) {
                kraftTerm term;
                size_t len;
                uint64_t cmd;

                /* Entry is "present" if it's in the log OR was included in a
                 * snapshot. When log compaction occurs, entries at or below
                 * snapshot.lastIncludedIndex are removed from the log but
                 * are still considered part of the leader's state. */
                bool inSnapshot = committedEntries[c].index <=
                                  state->snapshot.lastIncludedIndex;
                bool exists =
                    inSnapshot ||
                    testLogGetScalars(state, committedEntries[c].index, &term,
                                      &cmd, &len);

                if (!exists) {
                    fprintf(stderr,
                            "INVARIANT VIOLATION: Leader Completeness\n");
                    fprintf(stderr,
                            "  Leader (node %u, term %" PRIu64
                            ") missing committed entry\n",
                            i, leaderTerm);
                    fprintf(stderr,
                            "  Missing: index %" PRIu64 ", term %" PRIu64 "\n",
                            committedEntries[c].index,
                            committedEntries[c].term);
                    fprintf(stderr,
                            "  Snapshot lastIncludedIndex: %" PRIu64 "\n",
                            state->snapshot.lastIncludedIndex);

                    /* Dump all nodes' state to help debug */
                    fprintf(stderr, "\nAll nodes state:\n");
                    for (uint32_t n = 0; n < cluster->nodeCount; n++) {
                        if (cluster->nodes[n].crashed) {
                            fprintf(stderr, "  Node %u: CRASHED\n", n);
                            continue;
                        }
                        kraftState *nstate = cluster->nodes[n].state;
                        kraftRpcUniqueIndex maxIdx = 0;
                        testLogMaxKey(nstate, &maxIdx);

                        kraftTerm nterm = 0;
                        size_t nlen;
                        uint64_t ncmd;
                        bool nexists =
                            testLogGetScalars(nstate, committedEntries[c].index,
                                              &nterm, &ncmd, &nlen);
                        fprintf(
                            stderr,
                            "  Node %u: term=%" PRIu64 ", commitIdx=%" PRIu64
                            ", maxIdx=%" PRIu64 ", snapshotIdx=%" PRIu64
                            ", role=%s, hasEntry=%d, entryTerm=%" PRIu64 "\n",
                            n, nstate->self->consensus.term,
                            nstate->commitIndex, maxIdx,
                            nstate->snapshot.lastIncludedIndex,
                            kraftRoles[nstate->self->consensus.role], nexists,
                            nterm);
                        /* Dump full log for debugging */
                        if (maxIdx > 0 && maxIdx <= 20) {
                            D("    Log entries for node %u:", n);
                            for (uint64_t logIdx = 1; logIdx <= maxIdx;
                                 logIdx++) {
                                kraftTerm logTerm = 0;
                                uint64_t logCmd;
                                size_t logLen;
                                if (testLogGetScalars(nstate, logIdx, &logTerm,
                                                      &logCmd, &logLen)) {
                                    D("      [%" PRIu64 ":t%" PRIu64 "]",
                                      logIdx, logTerm);
                                } else {
                                    D("      [%" PRIu64 ":MISSING]", logIdx);
                                }
                            }
                        }
                    }
                    return false;
                }

                /* Skip term verification for entries in snapshot - we can't
                 * retrieve the term from compacted log entries. The snapshot
                 * metadata only stores the lastIncludedTerm, not individual
                 * entry terms. Trust that snapshot was correctly created. */
                if (!inSnapshot && term != committedEntries[c].term) {
                    fprintf(stderr,
                            "INVARIANT VIOLATION: Leader Completeness\n");
                    fprintf(
                        stderr,
                        "  Leader has different term for committed entry\n");
                    fprintf(stderr,
                            "  Index %" PRIu64 ": expected term %" PRIu64
                            ", got %" PRIu64 "\n",
                            committedEntries[c].index, committedEntries[c].term,
                            term);
                    fprintf(stderr,
                            "\nDEBUG: Leader node %u, term %" PRIu64
                            ", commitIndex %" PRIu64 "\n",
                            i, leaderTerm, state->commitIndex);

                    /* Dump all nodes' state for this index */
                    fprintf(stderr, "All nodes state for index %" PRIu64 ":\n",
                            committedEntries[c].index);
                    for (uint32_t n = 0; n < cluster->nodeCount; n++) {
                        if (cluster->nodes[n].crashed) {
                            fprintf(stderr, "  Node %u: CRASHED\n", n);
                            continue;
                        }
                        kraftState *nstate = cluster->nodes[n].state;
                        kraftRpcUniqueIndex maxIdx = 0;
                        testLogMaxKey(nstate, &maxIdx);

                        kraftTerm nterm;
                        size_t nlen;
                        uint64_t ncmd;
                        bool nexists =
                            testLogGetScalars(nstate, committedEntries[c].index,
                                              &nterm, &ncmd, &nlen);
                        fprintf(stderr,
                                "  Node %u: term=%" PRIu64
                                ", commitIdx=%" PRIu64 ", maxIdx=%" PRIu64
                                ", role=%s, exists=%d, entryTerm=%" PRIu64 "\n",
                                n, nstate->self->consensus.term,
                                nstate->commitIndex, maxIdx,
                                kraftRoles[nstate->self->consensus.role],
                                nexists, nexists ? nterm : 0);

                        /* Show first few entries for leader */
                        if (n == i) {
                            fprintf(stderr,
                                    "    Leader's log (first 10 entries):\n");
                            for (kraftRpcUniqueIndex idx = 1;
                                 idx <= 10 && idx <= maxIdx; idx++) {
                                kraftTerm eterm;
                                size_t elen;
                                uint64_t ecmd;
                                bool eexists = testLogGetScalars(
                                    nstate, idx, &eterm, &ecmd, &elen);
                                fprintf(stderr,
                                        "      [%" PRIu64
                                        "]: exists=%d, term=%" PRIu64 "\n",
                                        idx, eexists, eexists ? eterm : 0);
                            }
                        }
                    }
                    return false;
                }
            }
        }
    }

    return true;
}

/* ====================================================================
 * State Machine Safety Invariant
 *
 * Raft Safety Property #5:
 * "If a server has applied a log entry at a given index to its state
 *  machine, no other server will ever apply a different log entry for
 *  the same index."
 *
 * Implementation:
 * Track the command hash for each applied log index globally.
 * Verify that all nodes apply the same command at each index.
 * ==================================================================== */
bool testInvariantStateMachineSafety(testCluster *cluster) {
    /* Ensure tracking array is large enough */
    for (uint32_t i = 0; i < cluster->nodeCount; i++) {
        if (cluster->nodes[i].crashed) {
            continue;
        }

        kraftState *state = cluster->nodes[i].state;
        kraftRpcUniqueIndex lastApplied = state->lastApplied;

        /* Expand tracking array if needed.  The loop below indexes
         * commandHashes[lastApplied], so the array needs lastApplied + 1
         * slots: grow when lastApplied == capacity too, or that write
         * lands one past the end and the next read compares against
         * whatever the heap holds there. */
        if (lastApplied >= cluster->stateMachineHistory.capacity) {
            uint32_t newCapacity = lastApplied + 1000;
            cluster->stateMachineHistory.commandHashes =
                zrealloc(cluster->stateMachineHistory.commandHashes,
                         newCapacity * sizeof(uint64_t));
            /* Zero new entries */
            for (uint32_t j = cluster->stateMachineHistory.capacity;
                 j < newCapacity; j++) {
                cluster->stateMachineHistory.commandHashes[j] = 0;
            }
            cluster->stateMachineHistory.capacity = newCapacity;
        }

        /* Check all applied entries */
        for (kraftRpcUniqueIndex idx = 1; idx <= lastApplied; idx++) {
            /* Skip entries in snapshot (already applied) */
            if (idx <= state->snapshot.lastIncludedIndex) {
                continue;
            }

            kraftTerm term;
            uint8_t *entry = NULL;
            size_t len;
            uint64_t cmd;

            if (testLogGetCopy(state, idx, &term, &cmd, &entry, &len)) {
                /* Compute simple hash of command */
                uint64_t hash = cmd;
                for (size_t b = 0; b < len && b < 64; b++) {
                    hash ^= ((uint64_t)entry[b]) << (b % 8);
                }
                zfree(entry);

                if (cluster->stateMachineHistory.commandHashes[idx] == 0) {
                    /* First time seeing this index - record it */
                    cluster->stateMachineHistory.commandHashes[idx] = hash;
                    if (idx > cluster->stateMachineHistory.maxIndex) {
                        cluster->stateMachineHistory.maxIndex = idx;
                    }
                } else {
                    /* Verify it matches what we saw before */
                    if (cluster->stateMachineHistory.commandHashes[idx] !=
                        hash) {
                        fprintf(stderr,
                                "INVARIANT VIOLATION: State Machine Safety\n");
                        fprintf(stderr,
                                "  Node %u applied different command at index "
                                "%" PRIu64 "\n",
                                i, idx);
                        fprintf(
                            stderr, "  Expected hash: %016" PRIx64 "\n",
                            cluster->stateMachineHistory.commandHashes[idx]);
                        fprintf(stderr, "  Got hash:      %016" PRIx64 "\n",
                                hash);
                        fprintf(stderr,
                                "  Term: %" PRIu64 ", Cmd: %" PRIu64
                                ", Len: %zu\n",
                                term, cmd, len);
                        return false;
                    }
                }
            }
        }
    }

    return true;
}

/* ====================================================================
 * Performance Profiling & Benchmarking
 *
 * Comprehensive performance measurement system for analyzing Raft
 * protocol performance characteristics.
 * ==================================================================== */

/* Real elapsed host time for the profiler (datakit's monotonic clock),
 * as opposed to the cluster's virtual `currentTime`. */
uint64_t testGetWallTimeUs(void) {
    return timeUtilMonotonicUs();
}

void testPerfEnable(testCluster *cluster) {
    cluster->perfMetrics.enabled = true;
    cluster->perfMetrics.profilingStartTime = cluster->currentTime;

    /* Allocate sample arrays if not already allocated */
    if (!cluster->perfMetrics.rpcLatency.samples) {
        cluster->perfMetrics.rpcLatency.samples =
            zcalloc(10000, sizeof(uint64_t));
        cluster->perfMetrics.rpcLatency.capacity = 10000;
        cluster->perfMetrics.rpcLatency.min = UINT64_MAX;
    }

    if (!cluster->perfMetrics.commitLatency.samples) {
        cluster->perfMetrics.commitLatency.samples =
            zcalloc(10000, sizeof(uint64_t));
        cluster->perfMetrics.commitLatency.capacity = 10000;
        cluster->perfMetrics.commitLatency.min = UINT64_MAX;
    }

    if (!cluster->perfMetrics.electionLatency.samples) {
        cluster->perfMetrics.electionLatency.samples =
            zcalloc(1000, sizeof(uint64_t));
        cluster->perfMetrics.electionLatency.capacity = 1000;
        cluster->perfMetrics.electionLatency.min = UINT64_MAX;
    }
}

void testPerfDisable(testCluster *cluster) {
    cluster->perfMetrics.enabled = false;
    cluster->perfMetrics.profilingEndTime = cluster->currentTime;
}

static void recordLatencySample(struct testLatencySamples *latency,
                                uint64_t sample) {
    if (latency->count < latency->capacity) {
        latency->samples[latency->count++] = sample;
        latency->sum += sample;
        if (sample < latency->min) {
            latency->min = sample;
        }
        if (sample > latency->max) {
            latency->max = sample;
        }
    }
}

void testPerfRecordRpcLatency(testCluster *cluster, uint64_t latencyUs) {
    if (!cluster->perfMetrics.enabled) {
        return;
    }
    recordLatencySample(&cluster->perfMetrics.rpcLatency, latencyUs);
    cluster->perfMetrics.rpcProcessed++;
}

void testPerfRecordCommitLatency(testCluster *cluster, uint64_t latencyUs) {
    if (!cluster->perfMetrics.enabled) {
        return;
    }
    recordLatencySample(&cluster->perfMetrics.commitLatency, latencyUs);
    cluster->perfMetrics.commandsCommitted++;
}

void testPerfRecordElectionLatency(testCluster *cluster, uint64_t latencyUs) {
    if (!cluster->perfMetrics.enabled) {
        return;
    }
    recordLatencySample(&cluster->perfMetrics.electionLatency, latencyUs);
}

/* Comparison function for qsort */
static int compareUint64(const void *a, const void *b) {
    uint64_t ia = *(const uint64_t *)a;
    uint64_t ib = *(const uint64_t *)b;
    return (ia > ib) - (ia < ib);
}

/* Calculate percentile from sorted samples */
static uint64_t calculatePercentile(uint64_t *samples, uint32_t count,
                                    double percentile) {
    if (count == 0) {
        return 0;
    }

    /* Sort samples if needed */
    uint64_t *sorted = zmalloc(count * sizeof(uint64_t));
    memcpy(sorted, samples, count * sizeof(uint64_t));
    qsort(sorted, count, sizeof(uint64_t), compareUint64);

    uint32_t index = (uint32_t)((percentile / 100.0) * (count - 1));
    uint64_t result = sorted[index];
    zfree(sorted);
    return result;
}

testPerfStats testPerfGetStats(testCluster *cluster) {
    testPerfStats stats = {0};

    uint64_t durationUs =
        cluster->perfMetrics.profilingEndTime > 0
            ? cluster->perfMetrics.profilingEndTime -
                  cluster->perfMetrics.profilingStartTime
            : cluster->currentTime - cluster->perfMetrics.profilingStartTime;

    stats.durationUs = durationUs;
    double durationSec = durationUs / 1000000.0;

    /* RPC statistics */
    if (cluster->perfMetrics.rpcLatency.count > 0) {
        stats.rpcAvgLatencyUs = cluster->perfMetrics.rpcLatency.sum /
                                cluster->perfMetrics.rpcLatency.count;
        stats.rpcMinLatencyUs = cluster->perfMetrics.rpcLatency.min;
        stats.rpcMaxLatencyUs = cluster->perfMetrics.rpcLatency.max;
        stats.rpcP50LatencyUs =
            calculatePercentile(cluster->perfMetrics.rpcLatency.samples,
                                cluster->perfMetrics.rpcLatency.count, 50.0);
        stats.rpcP95LatencyUs =
            calculatePercentile(cluster->perfMetrics.rpcLatency.samples,
                                cluster->perfMetrics.rpcLatency.count, 95.0);
        stats.rpcP99LatencyUs =
            calculatePercentile(cluster->perfMetrics.rpcLatency.samples,
                                cluster->perfMetrics.rpcLatency.count, 99.0);
    }

    stats.totalRpcs = cluster->perfMetrics.rpcProcessed;
    if (durationSec > 0) {
        stats.rpcThroughput =
            (uint64_t)(cluster->perfMetrics.rpcProcessed / durationSec);
    }

    /* Commit statistics */
    if (cluster->perfMetrics.commitLatency.count > 0) {
        stats.commitAvgLatencyUs = cluster->perfMetrics.commitLatency.sum /
                                   cluster->perfMetrics.commitLatency.count;
        stats.commitMinLatencyUs = cluster->perfMetrics.commitLatency.min;
        stats.commitMaxLatencyUs = cluster->perfMetrics.commitLatency.max;
        stats.commitP50LatencyUs =
            calculatePercentile(cluster->perfMetrics.commitLatency.samples,
                                cluster->perfMetrics.commitLatency.count, 50.0);
        stats.commitP95LatencyUs =
            calculatePercentile(cluster->perfMetrics.commitLatency.samples,
                                cluster->perfMetrics.commitLatency.count, 95.0);
        stats.commitP99LatencyUs =
            calculatePercentile(cluster->perfMetrics.commitLatency.samples,
                                cluster->perfMetrics.commitLatency.count, 99.0);
    }

    stats.totalCommits = cluster->perfMetrics.commandsCommitted;
    if (durationSec > 0) {
        stats.commitThroughput =
            (uint64_t)(cluster->perfMetrics.commandsCommitted / durationSec);
    }

    /* Election statistics */
    if (cluster->perfMetrics.electionLatency.count > 0) {
        stats.electionAvgLatencyUs = cluster->perfMetrics.electionLatency.sum /
                                     cluster->perfMetrics.electionLatency.count;
        stats.electionMinLatencyUs = cluster->perfMetrics.electionLatency.min;
        stats.electionMaxLatencyUs = cluster->perfMetrics.electionLatency.max;
    }

    stats.totalElections = cluster->totalElections;

    /* Network statistics */
    stats.networkThroughputBytesPerSec =
        durationSec > 0
            ? (uint64_t)(cluster->perfMetrics.bytesTransferred / durationSec)
            : 0;
    stats.messagesPerSecond =
        durationSec > 0
            ? (uint64_t)(cluster->network.totalDelivered / durationSec)
            : 0;

    return stats;
}

void testPerfPrintReport(testCluster *cluster) {
    testPerfStats stats = testPerfGetStats(cluster);

    printf("\n");
    printf("==================================================================="
           "=\n");
    printf("Performance Report\n");
    printf("==================================================================="
           "=\n");
    printf("Test Duration: %.3f seconds (%" PRIu64 " us)\n",
           stats.durationUs / 1000000.0, stats.durationUs);
    printf("\n");

    /* RPC Performance */
    printf("RPC Performance:\n");
    printf("  Total RPCs:        %" PRIu64 "\n", stats.totalRpcs);
    printf("  Throughput:        %" PRIu64 " RPCs/sec\n", stats.rpcThroughput);
    if (stats.rpcAvgLatencyUs > 0) {
        printf("  Latency (avg):     %" PRIu64 " us\n", stats.rpcAvgLatencyUs);
        printf("  Latency (min):     %" PRIu64 " us\n", stats.rpcMinLatencyUs);
        printf("  Latency (max):     %" PRIu64 " us\n", stats.rpcMaxLatencyUs);
        printf("  Latency (p50):     %" PRIu64 " us\n", stats.rpcP50LatencyUs);
        printf("  Latency (p95):     %" PRIu64 " us\n", stats.rpcP95LatencyUs);
        printf("  Latency (p99):     %" PRIu64 " us\n", stats.rpcP99LatencyUs);
    }
    printf("\n");

    /* Commit Performance */
    printf("Commit Performance:\n");
    printf("  Total Commits:     %" PRIu64 "\n", stats.totalCommits);
    printf("  Throughput:        %" PRIu64 " commits/sec\n",
           stats.commitThroughput);
    if (stats.commitAvgLatencyUs > 0) {
        printf("  Latency (avg):     %" PRIu64 " us\n",
               stats.commitAvgLatencyUs);
        printf("  Latency (min):     %" PRIu64 " us\n",
               stats.commitMinLatencyUs);
        printf("  Latency (max):     %" PRIu64 " us\n",
               stats.commitMaxLatencyUs);
        printf("  Latency (p50):     %" PRIu64 " us\n",
               stats.commitP50LatencyUs);
        printf("  Latency (p95):     %" PRIu64 " us\n",
               stats.commitP95LatencyUs);
        printf("  Latency (p99):     %" PRIu64 " us\n",
               stats.commitP99LatencyUs);
    }
    printf("\n");

    /* Election Performance */
    printf("Election Performance:\n");
    printf("  Total Elections:   %" PRIu64 "\n", stats.totalElections);
    if (stats.electionAvgLatencyUs > 0) {
        printf("  Latency (avg):     %" PRIu64 " us (%.3f ms)\n",
               stats.electionAvgLatencyUs, stats.electionAvgLatencyUs / 1000.0);
        printf("  Latency (min):     %" PRIu64 " us (%.3f ms)\n",
               stats.electionMinLatencyUs, stats.electionMinLatencyUs / 1000.0);
        printf("  Latency (max):     %" PRIu64 " us (%.3f ms)\n",
               stats.electionMaxLatencyUs, stats.electionMaxLatencyUs / 1000.0);
    }
    printf("\n");

    /* Network Performance */
    printf("Network Performance:\n");
    printf("  Messages Sent:     %" PRIu64 "\n", cluster->network.totalSent);
    printf("  Messages Dropped:  %" PRIu64 "\n", cluster->network.totalDropped);
    printf("  Messages Delivered:%" PRIu64 "\n",
           cluster->network.totalDelivered);
    printf("  Throughput:        %" PRIu64 " msgs/sec\n",
           stats.messagesPerSecond);
    printf("  Bandwidth:         %" PRIu64 " bytes/sec (%.2f KB/s)\n",
           stats.networkThroughputBytesPerSec,
           stats.networkThroughputBytesPerSec / 1024.0);
    printf("\n");

    printf("==================================================================="
           "=\n");
}

void testPerfReset(testCluster *cluster) {
    /* Reset all counters and samples */
    cluster->perfMetrics.rpcLatency.count = 0;
    cluster->perfMetrics.rpcLatency.sum = 0;
    cluster->perfMetrics.rpcLatency.min = UINT64_MAX;
    cluster->perfMetrics.rpcLatency.max = 0;

    cluster->perfMetrics.commitLatency.count = 0;
    cluster->perfMetrics.commitLatency.sum = 0;
    cluster->perfMetrics.commitLatency.min = UINT64_MAX;
    cluster->perfMetrics.commitLatency.max = 0;

    cluster->perfMetrics.electionLatency.count = 0;
    cluster->perfMetrics.electionLatency.sum = 0;
    cluster->perfMetrics.electionLatency.min = UINT64_MAX;
    cluster->perfMetrics.electionLatency.max = 0;

    cluster->perfMetrics.rpcProcessed = 0;
    cluster->perfMetrics.commandsCommitted = 0;
    cluster->perfMetrics.bytesTransferred = 0;

    cluster->perfMetrics.appendEntriesCount = 0;
    cluster->perfMetrics.requestVoteCount = 0;
    cluster->perfMetrics.snapshotCount = 0;

    cluster->perfMetrics.profilingStartTime = cluster->currentTime;
    cluster->perfMetrics.profilingEndTime = 0;
}

/* ====================================================================
 * Comprehensive Invariant Checking
 *
 * Verifies all 5 Raft safety properties:
 * 1. Election Safety - at most one leader per term
 * 2. Leader Append-Only - leaders never delete/modify entries
 * 3. Log Matching - matching entries imply identical histories
 * 4. Leader Completeness - committed entries in all future leaders
 * 5. State Machine Safety - same command at same index on all nodes
 * ==================================================================== */
void testClusterCheckInvariants(testCluster *cluster) {
    if (!cluster->enableInvariantChecking) {
        return;
    }

    /* Check all 5 Raft safety properties */
    if (!testInvariantElectionSafety(cluster)) {
        fprintf(stderr, "Fatal: Election Safety violated\n");
        assert(false);
    }

    if (!testInvariantLeaderAppendOnly(cluster)) {
        fprintf(stderr, "Fatal: Leader Append-Only violated\n");
        assert(false);
    }

    if (!testInvariantLogMatching(cluster)) {
        fprintf(stderr, "Fatal: Log Matching violated\n");
        assert(false);
    }

    if (!testInvariantLeaderCompleteness(cluster)) {
        fprintf(stderr, "Fatal: Leader Completeness violated\n");
        assert(false);
    }

    if (!testInvariantStateMachineSafety(cluster)) {
        fprintf(stderr, "Fatal: State Machine Safety violated\n");
        assert(false);
    }
}

/* ====================================================================
 * Node Control
 * ==================================================================== */
void testNodeCrash(testCluster *cluster, uint32_t position) {
    assert(position < cluster->nodeCount);
    cluster->nodes[position].crashed = true;
}

void testNodeRecover(testCluster *cluster, uint32_t position) {
    assert(position < cluster->nodeCount);
    cluster->nodes[position].crashed = false;

    /* When a node recovers from a crash, it should come back as a follower.
     * This simulates a node restart where it loses its volatile state. */
    kraftState *state = cluster->nodes[position].state;
    if (!IS_FOLLOWER(state->self)) {
        BECOME(FOLLOWER, state->self);
        state->leader = NULL;

        /* Stop leader-specific timers */
        state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_STOP);

        /* Start follower-specific timers */
        state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_START);
        state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_STOP);
    }

    /* CRITICAL: Restate the log tail from storage after recovery.
     * On restart, the restated tail is stale (volatile state lost).
     * Without this refresh, the node will compare votes against stale values,
     * potentially granting votes to candidates with older logs and violating
     * Leader Completeness (Raft Safety Property #4).  Bound outside any
     * assert, so an NDEBUG build still refreshes; the restart's store is
     * healthy, so the refresh answers true. */
    const bool tailRefreshed = kraftStateRefreshLogTail(state);
    assert(tailRefreshed);
    (void)tailRefreshed;

    /* Reset timeouts */
    cluster->nodes[position].nextElectionTimeout =
        cluster->currentTime +
        testRandom(cluster->electionTimeoutMin, cluster->electionTimeoutMax);
}

void testNodePause(testCluster *cluster, uint32_t position) {
    assert(position < cluster->nodeCount);
    cluster->nodes[position].paused = true;
}

void testNodeResume(testCluster *cluster, uint32_t position) {
    assert(position < cluster->nodeCount);
    cluster->nodes[position].paused = false;
}

/* ====================================================================
 * Network Control
 * ==================================================================== */
void testNetworkSetMode(testCluster *cluster, testNetworkMode mode) {
    cluster->network.mode = mode;
}

void testNetworkSetDropRate(testCluster *cluster, double rate) {
    cluster->network.dropRate = rate;
}

void testNetworkSetDelay(testCluster *cluster, uint64_t minUs, uint64_t maxUs) {
    cluster->network.minDelay = minUs;
    cluster->network.maxDelay = maxUs;
}

void testNetworkPartition(testCluster *cluster, uint32_t *group1,
                          uint32_t group1Size, uint32_t *group2,
                          uint32_t group2Size) {
    /* Block communication between group1 and group2 */
    for (uint32_t i = 0; i < group1Size; i++) {
        for (uint32_t j = 0; j < group2Size; j++) {
            cluster->network.partition[group1[i]][group2[j]] = true;
            cluster->network.partition[group2[j]][group1[i]] = true;
        }
    }
}

void testNetworkHeal(testCluster *cluster) {
    memset(cluster->network.partition, 0, sizeof(cluster->network.partition));
}

/* ====================================================================
 * Client Operations
 * ==================================================================== */
bool testClusterSubmitCommand(testCluster *cluster, const void *data,
                              size_t len) {
    uint32_t leader = testClusterGetLeader(cluster);
    if (leader == UINT32_MAX) {
        return false; /* No leader */
    }

    kraftState *state = cluster->nodes[leader].state;

    /* Create RPC with entry */
    kraftRpc rpc = {0};

    /* Populate entry with the command data */
    bool populated = kraftRpcPopulateEntryAppend(
        state, &rpc, KRAFT_STORAGE_CMD_APPEND_ENTRIES, data, len);

    if (!populated) {
        return false;
    }

    /* Send RPC to all followers (leader will also persist locally) */
    bool sent = kraftRpcLeaderSendRpc(state, &rpc);

    /* Clean up RPC resources if needed */
    if (rpc.entry) {
        state->internals.entry.release(&rpc);
    }

    return sent;
}

bool testClusterAwaitCommit(testCluster *cluster, kraftRpcUniqueIndex index,
                            uint64_t timeout) {
    uint64_t startTime = cluster->currentTime;

    while (cluster->currentTime - startTime < timeout) {
        /* Check if majority of nodes have committed the index */
        uint32_t committedCount = 0;

        for (uint32_t i = 0; i < cluster->nodeCount; i++) {
            if (cluster->nodes[i].crashed) {
                continue;
            }

            if (cluster->nodes[i].state->commitIndex >= index) {
                committedCount++;
            }
        }

        if (committedCount >= (cluster->nodeCount / 2) + 1) {
            return true;
        }

        testClusterTick(cluster, 10000); /* Tick 10ms */
    }

    return false; /* Timeout */
}
