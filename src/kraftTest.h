#ifndef KRAFT_TEST_H
#define KRAFT_TEST_H

#include "kraft.h"
#include "rpc.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

/* ====================================================================
 * Kraft Distributed Systems Test Harness
 *
 * This test framework simulates a complete Raft cluster in-process
 * with full control over:
 *   - Network behavior (delays, drops, partitions, reordering)
 *   - Node crashes and recoveries
 *   - Time progression
 *   - Deterministic execution for reproduc able bugs
 *
 * Design Philosophy:
 *   - All communication goes through simulated network
 *   - All timing controlled by virtual clock
 *   - No actual threads (single-threaded deterministic execution)
 *   - All state fully inspectable for assertions
 * ==================================================================== */

#define TEST_MAX_NODES 1000
#define TEST_MAX_PENDING_MSGS 10000

/* The kraft id of the node at position 0 of every cluster testClusterNew
 * and testClusterNewGenesis build; the node at position `p` is seated at
 * id `TEST_CLUSTER_ID_BASE + p`.  At least 1: 0 is kraft's unset
 * identity, which names no node, so no sim node is ever seated at it.
 * Named once, and overridable at compile time, so a build at a different
 * base shows every test that computes an id from a position instead of
 * asking the cluster for it. */
#ifndef TEST_CLUSTER_ID_BASE
#define TEST_CLUSTER_ID_BASE 1
#endif

typedef struct testMessage {
    uint64_t deliveryTime; /* Virtual time when msg should be delivered */
    uint8_t *data;
    size_t len;
    uint32_t fromNode;
    uint32_t toNode;
    bool dropped;
} testMessage;

typedef enum testNetworkMode {
    TEST_NETWORK_RELIABLE,    /* No drops, no delays */
    TEST_NETWORK_LOSSY,       /* Random packet loss */
    TEST_NETWORK_DELAYED,     /* Random delays */
    TEST_NETWORK_REORDERING,  /* Messages can arrive out of order */
    TEST_NETWORK_PARTITIONED, /* Specific nodes can't communicate */
} testNetworkMode;

typedef struct testNetwork {
    testNetworkMode mode;

    /* Configuration */
    double dropRate;   /* 0.0 - 1.0 */
    uint64_t minDelay; /* microseconds */
    uint64_t maxDelay; /* microseconds */

    /* Partition configuration: partition[i][j] = true means i->j blocked */
    bool partition[TEST_MAX_NODES][TEST_MAX_NODES];

    /* Message queue (priority queue by deliveryTime) */
    testMessage *messages;
    uint32_t messageCount;
    uint32_t messageCapacity;

    /* Statistics */
    uint64_t totalSent;
    uint64_t totalDropped;
    uint64_t totalDelivered;
    /* Sends REFUSED because the addressee is a configured peer this
     * cluster holds no state for (a learner a round names that the test
     * never built): the transport's answer for a peer it has no entry
     * for — refused, counted, nothing queued. */
    uint64_t totalUnrouted;
} testNetwork;

typedef struct testNode {
    kraftState *state;
    bool crashed;
    bool paused; /* For simulating slow nodes */

    /* Timing */
    uint64_t nextElectionTimeout;
    uint64_t nextHeartbeatTimeout;

    /* Statistics */
    uint64_t msgsReceived;
    uint64_t msgsSent;
    uint64_t electionsStarted;
    uint64_t timesLeader;
    /* THE HARNESS'S SELF-RETIRE LEVEL (processMessages): NOT_A_MEMBER
     * replies (vote or pre-vote) delivered to this node, and the times
     * one of them retired it (kraftStateExcludedByRefusal, then the
     * latch and the open END's fold). */
    uint64_t notAMemberDelivered;
    uint64_t selfRetiredByRefusal;

    /* THIS NODE'S DURABLE HOME for Raft Figure 2's persistent state
     * (currentTerm, votedFor).  Process-lifetime memory, which IS a
     * durable home for a harness that never restarts a node's process:
     * the property the contract turns on is that a value written here
     * is the value read back, and that a write which cannot land can
     * SAY SO.  A RAFT-mode state with no store wired is no longer a
     * supported posture — kraftStatePersistTermVote fail-stops it —
     * because "the write reported success" and "the write happened"
     * must be one statement for election safety to survive anything.
     *
     * A test that wants restart semantics zeroes these two fields
     * before re-seeding its state; that is exactly what a lost store
     * looks like to kraftStateRestorePersistentTermVote. */
    struct {
        kraftTerm term;
        kraftRunId votedFor;
    } persistedTermVote;
} testNode;

typedef struct testCluster {
    testNode nodes[TEST_MAX_NODES];
    uint32_t nodeCount;

    /* The kraft id the node at position 0 was seated at; position `p`
     * was seated at `idBase + p`.  The builders' input: every other
     * reader asks testClusterNodeId, which reads the seated id back. */
    uint64_t idBase;

    testNetwork network;

    /* Virtual clock (microseconds) */
    uint64_t currentTime;

    /* Test configuration */
    uint32_t electionTimeoutMin;
    uint32_t electionTimeoutMax;
    uint32_t heartbeatInterval;

    /* Cluster state tracking */
    uint32_t currentLeader; /* Position of the current leader in `nodes`,
                             * or UINT32_MAX if none */
    uint64_t currentTerm;

    /* Invariant checking */
    bool enableInvariantChecking;
    uint64_t invariantCheckInterval;
    uint64_t lastInvariantCheck;

    /* State Machine Safety Tracking:
     * For each log index, track what command was applied.
     * This allows verifying no two nodes apply different commands at same
     * index. */
    struct {
        uint64_t *commandHashes;      /* Hash of command at each index */
        kraftRpcUniqueIndex maxIndex; /* Highest index tracked */
        uint32_t capacity;            /* Allocated capacity */
    } stateMachineHistory;

    /* Leader Append-Only Tracking:
     * Track each leader's log evolution to ensure monotonic growth. */
    struct {
        kraftRpcUniqueIndex *highWaterMark; /* Max index seen for each node */
        kraftTerm **highWaterTerm;    /* Per-node term tracking [node][index] */
        kraftTerm *highWaterNodeTerm; /* Node's term when high water was set */
    } appendOnlyTracking;

    /* Statistics */
    uint64_t totalElections;
    uint64_t splitVotes;
    uint64_t leaderChanges;

    /* Performance Profiling:
     * Track operation latencies and throughput for performance analysis. */
    struct {
        bool enabled;

        /* Latency tracking (microseconds) — named so helpers can take it by ptr
         */
        struct testLatencySamples {
            uint64_t *samples; /* Array of latency samples */
            uint32_t count;    /* Number of samples collected */
            uint32_t capacity; /* Allocated capacity */
            uint64_t sum;      /* Sum of all samples for avg */
            uint64_t min;      /* Minimum latency */
            uint64_t max;      /* Maximum latency */
        } rpcLatency, commitLatency, electionLatency;

        /* Throughput tracking */
        uint64_t rpcProcessed;      /* Total RPCs processed */
        uint64_t commandsCommitted; /* Total commands committed */
        uint64_t bytesTransferred;  /* Total bytes sent over network */

        /* Timing marks for throughput calculation */
        uint64_t profilingStartTime;
        uint64_t profilingEndTime;

        /* Operation counters by type */
        uint64_t appendEntriesCount;
        uint64_t requestVoteCount;
        uint64_t snapshotCount;
    } perfMetrics;

    /* Replies dropped because the receiving state holds no record for
     * the sender (kraftRpcCmdSenderNeed's RECORD class). */
    uint64_t unresolvedReplyDropped;
} testCluster;

/* ====================================================================
 * Test Cluster Management
 * ==================================================================== */
/* A cluster of `nodeCount` nodes, every peer seated directly, the node at
 * position `p` seated at kraft id `TEST_CLUSTER_ID_BASE + p`.  A position
 * indexes `nodes`; an id is what kraft names the node by.  A test that
 * needs an id asks testClusterNodeId and never computes it from a
 * position. */
testCluster *testClusterNew(uint32_t nodeCount);
/* The general constructor: the node at position `p` seated at kraft id
 * `idBase + p`, host `127.0.0.<id>` and wire port `7000 + id` (the
 * harness's port-to-id convention); testClusterNew is this at
 * TEST_CLUSTER_ID_BASE.  A case whose ids must stand apart from every
 * default-base cluster's passes its own base.  `idBase` must be at least
 * 1 (0 is the unset identity, which names no node): a base of 0 builds
 * nothing and returns NULL. */
testCluster *testClusterNewWithIdBase(uint32_t nodeCount, uint64_t idBase);
/* As testClusterNew, but no peer is seated directly: each node writes
 * the genesis configuration entry naming all `nodeCount` members as the
 * first entry of its log, and its membership is that entry's fold. */
testCluster *testClusterNewGenesis(uint32_t nodeCount);
/* Fill `out[0..nodeCount)` with the members of a harness cluster seated
 * from `idBase`, in the address convention its nodes are built with: the
 * member at position `p` has id `idBase + p`, host `127.0.0.<id>` and
 * port `7000 + id`. */
void testClusterMemberIps(uint32_t nodeCount, uint64_t idBase, kraftIp *out);
/* The kraft id of the node at `position`, read from its seated self.
 * `position` must be below `nodeCount`. */
uint64_t testClusterNodeId(const testCluster *cluster, uint32_t position);
/* Fill `out[0..nodeCount)` with every node's kraft id, in position
 * order. */
void testClusterNodeIds(const testCluster *cluster, uint64_t *out);
/* The id of the member `k` positions after the member whose id is `id`,
 * wrapping at `nodeCount` (k = 0 names `id` itself).  An `id` no member
 * of the cluster has returns 0, the unset id, which names no member. */
uint64_t testClusterIdAfter(const testCluster *cluster, uint64_t id,
                            uint32_t k);
void testClusterFree(testCluster *cluster);
void testClusterStart(testCluster *cluster);

/* ====================================================================
 * Node Control — each takes the node's position in `nodes`, never its id
 * ==================================================================== */
void testNodeCrash(testCluster *cluster, uint32_t position);
void testNodeRecover(testCluster *cluster, uint32_t position);
void testNodePause(testCluster *cluster, uint32_t position);
void testNodeResume(testCluster *cluster, uint32_t position);

/* ====================================================================
 * Network Control
 * ==================================================================== */
void testNetworkSetMode(testCluster *cluster, testNetworkMode mode);
void testNetworkSetDropRate(testCluster *cluster, double rate);
void testNetworkSetDelay(testCluster *cluster, uint64_t minUs, uint64_t maxUs);
void testNetworkPartition(testCluster *cluster, uint32_t *group1,
                          uint32_t group1Size, uint32_t *group2,
                          uint32_t group2Size);
void testNetworkHeal(testCluster *cluster);

/* ====================================================================
 * Simulation Control
 * ==================================================================== */
void testClusterTick(testCluster *cluster, uint64_t microseconds);

/* The simulation's clock, which every state the harness builds reads
 * (kraftInternals.clock).  Advance it from inside an event to model work
 * that takes time (a slow apply); it only ever moves forward. */
void testClusterClockAdvanceUs(testCluster *cluster, uint64_t us);

/* The cluster whose clock `state` reads, or NULL for a state the harness
 * did not build. */
testCluster *testClusterOfState(const kraftState *state);
void testClusterRunUntil(testCluster *cluster, bool (*condition)(testCluster *),
                         uint64_t maxTime);
void testClusterRunUntilLeaderElected(testCluster *cluster, uint64_t maxTime);
void testClusterRunUntilQuiet(testCluster *cluster, uint64_t quietPeriod);

/* ====================================================================
 * State Inspection
 * ==================================================================== */
/* The leader's position in `nodes`, or UINT32_MAX if none. */
uint32_t testClusterGetLeader(testCluster *cluster);
/* THE SIMULATION'S DIRECTORY: every non-crashed node whose state holds no
 * object for the leader testClusterGetLeader names adopts one into its
 * known-peers table, as an embedder keeps the leader its directory
 * reports there; a probe then asks it (kraftRpcSendProbe). */
void testClusterDirectoryAdoptLeader(testCluster *cluster);
uint64_t testClusterGetMaxTerm(testCluster *cluster);
bool testClusterHasConsistentLeader(testCluster *cluster);

/* ====================================================================
 * Client Operations
 * ==================================================================== */
bool testClusterSubmitCommand(testCluster *cluster, const void *data,
                              size_t len);
bool testClusterAwaitCommit(testCluster *cluster, kraftRpcUniqueIndex index,
                            uint64_t timeout);

/* ====================================================================
 * Invariant Checking (Raft Safety Properties)
 * ==================================================================== */
/* "Election Safety: at most one leader can be elected in a given term" */
bool testInvariantElectionSafety(testCluster *cluster);

/* "Leader Append-Only: a leader never overwrites or deletes entries in its log;
 * it only appends new entries" */
bool testInvariantLeaderAppendOnly(testCluster *cluster);

/* "Log Matching: if two logs contain an entry with the same index and term,
 * then the logs are identical in all entries up through the given index" */
bool testInvariantLogMatching(testCluster *cluster);

/* "Leader Completeness: if a log entry is committed in a given term, then that
 * entry will be present in the logs of the leaders for all higher-numbered
 * terms" */
bool testInvariantLeaderCompleteness(testCluster *cluster);

/* "State Machine Safety: if a server has applied a log entry at a given index
 * to its state machine, no other server will ever apply a different log entry
 * for the same index" */
bool testInvariantStateMachineSafety(testCluster *cluster);

/* Check all invariants */
void testClusterCheckInvariants(testCluster *cluster);

/* ====================================================================
 * Performance Profiling & Benchmarking
 * ==================================================================== */
/* Enable/disable performance profiling */
void testPerfEnable(testCluster *cluster);
void testPerfDisable(testCluster *cluster);

/* Record performance samples */
void testPerfRecordRpcLatency(testCluster *cluster, uint64_t latencyUs);
void testPerfRecordCommitLatency(testCluster *cluster, uint64_t latencyUs);
void testPerfRecordElectionLatency(testCluster *cluster, uint64_t latencyUs);

/* Get performance statistics */
typedef struct testPerfStats {
    /* RPC Performance */
    uint64_t rpcAvgLatencyUs;
    uint64_t rpcMinLatencyUs;
    uint64_t rpcMaxLatencyUs;
    uint64_t rpcP50LatencyUs; /* Median */
    uint64_t rpcP95LatencyUs;
    uint64_t rpcP99LatencyUs;
    uint64_t rpcThroughput; /* RPCs per second */

    /* Commit Performance */
    uint64_t commitAvgLatencyUs;
    uint64_t commitMinLatencyUs;
    uint64_t commitMaxLatencyUs;
    uint64_t commitP50LatencyUs;
    uint64_t commitP95LatencyUs;
    uint64_t commitP99LatencyUs;
    uint64_t commitThroughput; /* Commits per second */

    /* Election Performance */
    uint64_t electionAvgLatencyUs;
    uint64_t electionMinLatencyUs;
    uint64_t electionMaxLatencyUs;

    /* Network Performance */
    uint64_t networkThroughputBytesPerSec;
    uint64_t messagesPerSecond;

    /* Overall metrics */
    uint64_t totalRpcs;
    uint64_t totalCommits;
    uint64_t totalElections;
    uint64_t durationUs;
} testPerfStats;

testPerfStats testPerfGetStats(testCluster *cluster);
void testPerfPrintReport(testCluster *cluster);
void testPerfReset(testCluster *cluster);

/* ====================================================================
 * Utility Functions
 * ==================================================================== */
uint64_t testRandom(uint64_t min, uint64_t max);
void testSeed(uint64_t seed);

/* Get current wall-clock time in microseconds (for real benchmarking) */
uint64_t testGetWallTimeUs(void);

/* Build the joint-consensus payload as member records (kraft.h,
 * kraftMemberRecord), every member a VOTER with an empty endpoint.
 * Caller owns the returned flex and frees with flexFree.  Pass into
 * kraftSubmitMembershipChange as (flexBytes_or_buf, flexBytes(f)). */
flex *testNetEncodeFlex(const kraftIp *ips, size_t count);
/* The same with a role per member (`roles` NULL = every member a
 * voter). */
flex *testNetEncodeFlexRoles(const kraftIp *ips, const kraftMemberRole *roles,
                             size_t count);
/* The cluster's members as VOTER records, the genesis builder's
 * input: testClusterMemberIps with the role beside each address. */
void testClusterMemberRecords(uint32_t nodeCount, uint64_t idBase,
                              kraftMemberRecord *out);
/* The harness's identity derivation (`config.nodeIdForEndpoint`), bound
 * on every state testClusterNew* builds: the inverse of the wire
 * convention, port `7000 + id`; a port at or below 7000 names nobody
 * (0).  A fixture that builds a raft state by hand and folds a
 * configuration binds it the same way. */
kraftNodeId testNodeIdForEndpoint(const char *host, size_t hostLen, int port);

#endif /* KRAFT_TEST_H */
