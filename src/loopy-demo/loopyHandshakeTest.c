/* loopyHandshakeTest - Session handshake protocol verification
 *
 * Tests the HELLO/VERIFIED/GOAWAY handshake between two nodes.
 *
 * Test scenarios:
 *   1. Normal handshake: two nodes connect and verify
 *   2. Self-connection rejection: node connects to itself
 *   3. Cluster mismatch rejection: different cluster IDs
 *   4. A platform disconnects a peer, sends to it, redials, sends again
 *   5. A peer's verified dial meets the lower identity's own dial: the
 *      lower identity's dial is kept on both sides, the other rejected
 *   6. A platform destroyed with a live peer it never stopped for
 *   7. Two loops each close a conn: no close touches another loop
 *   8. A peer's end frees the conn and unregisters its descriptor
 *   9. A dial is handed over to its session before the transport names it
 *  10. loopy: a stale event in one poll batch reaches no reused fd
 *  11. loopy: a shutdown pending over a failed write reports the failure
 *  12. loopy: a write to a gone peer raises no signal
 * Every case runs between two readings of the process's open
 * descriptors; a case that leaves one open fails by name.
 *
 * Usage: loopy-handshake-test <base-port> [case]; every case listens on a
 * port at a fixed offset from the base (the layout below); a case name
 * runs that case alone.
 */

#include "loopyConnection.h"
#include "loopyPlatform.h"
#include "loopyServer.h"
#include "loopySession.h"
#include "loopyTimers.h"
#include "loopyTransport.h"

/* loopy headers */
#include "../../deps/loopy/src/loopy.h"
#include "../../deps/loopy/src/loopyIdle.h"
#include "../../deps/loopy/src/loopyStream.h"
#include "../../deps/loopy/src/loopyTimer.h"

#include "../../deps/datakit/src/datakit.h"
#include "../../deps/datakit/src/dkRandom.h"
#include "../../deps/datakit/src/timeUtil.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Test Infrastructure
 * ============================================================================
 */

#define TEST_TIMEOUT_MS 5000

/* Each case's listening ports, as offsets from the base port */
enum {
    PORT_DISCONNECT_A = 0,
    PORT_DISCONNECT_B = 1,
    PORT_MUTUAL_A = 2,
    PORT_MUTUAL_B = 3,
    PORT_DESTROY_A = 4,
    PORT_DESTROY_B = 5,
    PORT_HANDOVER_A = 6,
    PORT_HANDOVER_B = 7,
    PORT_NORMAL_1 = 10,
    PORT_NORMAL_2 = 11,
    PORT_SELF = 20,
    PORT_MISMATCH_1 = 30,
    PORT_MISMATCH_2 = 31,
    PORT_REFUSED_PEER = 32,
    PORT_SPAN = 33 /* ports the cases use above the base */
};

static int basePort;

/* Forward declaration for shared test state */
typedef struct TestState TestState;

typedef struct TestContext {
    loopyLoop *loop;
    loopyTransport *transport;

    /* Sessions */
    loopySession *serverSession; /* Inbound session */
    loopySession *clientSession; /* Outbound session */

    /* Identity */
    loopyNodeId localId;

    /* Test state */
    int serverVerified;
    int clientVerified;
    int serverRejected;
    int clientRejected;
    int messagesReceived;
    char lastMessage[256];

    /* Shutdown */
    loopyTimer *timeoutTimer;
    bool testComplete;
    bool testPassed;

    /* Shared state reference */
    TestState *shared;
} TestContext;

/* Shared state between nodes in a test */
struct TestState {
    loopyLoop *loop;
    TestContext *node1;
    TestContext *node2;
    bool complete;
    int verifiedCount;
    int rejectedCount;
    bool expectRejection; /* For rejection tests */
};

/* Forward declarations */
static void transportCallback(loopyTransport *transport,
                              loopyTransportEvent event, loopyConn *conn,
                              loopyTransportConnType connType, const void *data,
                              size_t len, void *userData);

static void sessionCallback(loopySession *session, loopySessionEvent event,
                            const void *data, size_t len, void *userData);

static loopySession *duplicateCheck(const loopySession *session,
                                    const loopyNodeId *peerId, void *userData);

static void timeoutCallback(loopyLoop *loop, loopyTimer *timer, void *userData);

/* ============================================================================
 * Test Helpers
 * ============================================================================
 */

static uint64_t generateRunId(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((uint64_t)ts.tv_sec << 20) ^ (uint64_t)ts.tv_nsec ^ dkRandom64();
}

static void initContext(TestContext *ctx, loopyLoop *loop, uint64_t nodeId,
                        uint64_t clusterId, int port, TestState *shared) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->loop = loop;
    ctx->localId.nodeId = nodeId;
    ctx->localId.clusterId = clusterId;
    ctx->localId.runId = generateRunId();
    ctx->localId.port = port;
    ctx->shared = shared;
    snprintf(ctx->localId.addr, sizeof(ctx->localId.addr), "127.0.0.1");
}

static bool createTransport(TestContext *ctx, int port) {
    loopyTransportConfig cfg;
    loopyTransportConfigInit(&cfg);
    cfg.port = port;
    cfg.bindAddr = "127.0.0.1";

    ctx->transport =
        loopyTransportCreate(ctx->loop, transportCallback, ctx, &cfg);
    if (!ctx->transport) {
        return false;
    }

    return loopyTransportStart(ctx->transport);
}

/* Check if test completion criteria are met */
static void checkTestComplete(TestState *state) {
    if (state->complete) {
        return;
    }

    if (state->expectRejection) {
        /* For rejection tests, stop when either side rejects */
        if (state->rejectedCount > 0) {
            state->complete = true;
            loopyStop(state->loop);
        }
    } else {
        /* For normal handshake, stop when both sides verified */
        if (state->verifiedCount >= 2) {
            state->complete = true;
            loopyStop(state->loop);
        }
    }
}

/* ============================================================================
 * Callbacks
 * ============================================================================
 */

static void transportCallback(loopyTransport *transport,
                              loopyTransportEvent event, loopyConn *conn,
                              loopyTransportConnType connType, const void *data,
                              size_t len, void *userData) {
    TestContext *ctx = (TestContext *)userData;
    (void)data;
    (void)len;

    if (event == LOOPY_TRANSPORT_NEW_CONNECTION ||
        event == LOOPY_TRANSPORT_CONNECTED) {
        bool inbound = (connType == LOOPY_CONN_INBOUND);

        /* The session takes the conn from the transport */
        loopyTransportRelease(transport, conn);

        /* Create session */
        loopySessionConfig sessionCfg;
        loopySessionConfigInit(&sessionCfg);
        sessionCfg.localId = ctx->localId;
        sessionCfg.handshakeTimeoutMs = 2000;

        loopySession *session = loopySessionCreate(
            conn, inbound, sessionCallback, ctx, &sessionCfg);
        if (!session) {
            printf("  [ERROR] Failed to create session\n");
            return;
        }

        /* Set duplicate checker */
        loopySessionSetDuplicateCheck(session, duplicateCheck, ctx);

        /* Store session */
        if (inbound) {
            ctx->serverSession = session;
            printf("  [Server] Accepted connection, starting handshake\n");
        } else {
            ctx->clientSession = session;
            printf("  [Client] Connected, starting handshake\n");
        }

        /* Start handshake */
        loopySessionStartHandshake(session);
    }
}

static void sessionCallback(loopySession *session, loopySessionEvent event,
                            const void *data, size_t len, void *userData) {
    TestContext *ctx = (TestContext *)userData;
    bool isServer = (session == ctx->serverSession);
    const char *side = isServer ? "Server" : "Client";

    switch (event) {
    case LOOPY_SESSION_EVENT_CONNECTED:
        printf("  [%s] Session connected\n", side);
        break;

    case LOOPY_SESSION_EVENT_VERIFIED:
        printf("  [%s] Session VERIFIED!\n", side);
        if (isServer) {
            ctx->serverVerified = 1;
        } else {
            ctx->clientVerified = 1;
        }

        /* Print peer info */
        const loopyNodeId *peerId = loopySessionGetPeerId(session);
        if (peerId) {
            printf("  [%s] Peer: nodeId=%llu, runId=%llx\n", side,
                   (unsigned long long)peerId->nodeId,
                   (unsigned long long)peerId->runId);
        }

        /* Update shared state and check if complete */
        if (ctx->shared) {
            ctx->shared->verifiedCount++;
            checkTestComplete(ctx->shared);
        }
        break;

    case LOOPY_SESSION_EVENT_REJECTED:
        printf(
            "  [%s] Session REJECTED: %s\n", side,
            loopySessionRejectReasonName(loopySessionGetRejectReason(session)));
        if (isServer) {
            ctx->serverRejected = 1;
        } else {
            ctx->clientRejected = 1;
        }

        /* Update shared state and check if complete */
        if (ctx->shared) {
            ctx->shared->rejectedCount++;
            checkTestComplete(ctx->shared);
        }
        break;

    case LOOPY_SESSION_EVENT_MESSAGE:
        ctx->messagesReceived++;
        if (len < sizeof(ctx->lastMessage)) {
            memcpy(ctx->lastMessage, data, len);
            ctx->lastMessage[len] = '\0';
        }
        printf("  [%s] Received message (%zu bytes): \"%s\"\n", side, len,
               ctx->lastMessage);

        /* For message test, stop when server (inbound) receives a non-empty
         * message */
        if (ctx->shared && isServer && len > 0 && ctx->messagesReceived > 0) {
            ctx->shared->complete = true;
            loopyStop(ctx->shared->loop);
        }
        break;

    case LOOPY_SESSION_EVENT_DISCONNECTED:
        printf("  [%s] Session disconnected\n", side);
        /* Session's connection is already closed but session memory still needs
         * to be freed. Don't close here - we're still in the callback chain.
         * Leave the reference intact so cleanup code can free the session. */
        break;

    case LOOPY_SESSION_EVENT_ERROR:
        printf("  [%s] Session error\n", side);
        break;
    }
}

/* The context's other live session to `peerId`'s node, or NULL. */
static loopySession *duplicateCheck(const loopySession *session,
                                    const loopyNodeId *peerId, void *userData) {
    TestContext *ctx = (TestContext *)userData;
    loopySession *held[] = {ctx->serverSession, ctx->clientSession};
    for (size_t i = 0; i < sizeof(held) / sizeof(held[0]); i++) {
        if (!held[i] || held[i] == session) {
            continue;
        }
        const loopySessionState state = loopySessionGetState(held[i]);
        if (state == LOOPY_SESSION_CLOSED ||
            state == LOOPY_SESSION_GOAWAY_SENT) {
            continue;
        }
        const loopyNodeId *existingPeerId = loopySessionGetPeerId(held[i]);
        if (existingPeerId && existingPeerId->runId == peerId->runId) {
            return held[i];
        }
    }
    return NULL;
}

/* A context's sessions, closed: an ended session still holds its memory
 * (the callback above keeps the reference for this). */
static void closeContextSessions(TestContext *ctx) {
    loopySessionClose(ctx->serverSession);
    loopySessionClose(ctx->clientSession);
    ctx->serverSession = NULL;
    ctx->clientSession = NULL;
}

static void timeoutCallback(loopyLoop *loop, loopyTimer *timer,
                            void *userData) {
    TestState *state = (TestState *)userData;
    (void)timer;

    printf("  [TIMEOUT] Test timed out!\n");
    state->complete = true;
    loopyStop(loop);
}

/* ============================================================================
 * Test 1: Normal Handshake
 * ============================================================================
 */

static bool test_normal_handshake(void) {
    printf("\n=== Test 1: Normal Handshake ===\n");

    loopyLoop *loop = loopyNew(256);
    if (!loop) {
        printf("  [FAIL] Could not create event loop\n");
        return false;
    }

    /* Shared state */
    TestState state = {0};
    state.loop = loop;
    state.expectRejection = false;

    /* Create two test contexts (simulating two nodes) */
    TestContext node1, node2;
    int port1 = basePort + PORT_NORMAL_1;
    int port2 = basePort + PORT_NORMAL_2;

    initContext(&node1, loop, 1, 100, port1, &state); /* Node 1, cluster 100 */
    initContext(&node2, loop, 2, 100, port2, &state); /* Node 2, cluster 100 */
    state.node1 = &node1;
    state.node2 = &node2;

    /* Create transports */
    if (!createTransport(&node1, port1)) {
        printf("  [FAIL] Could not create transport for node1\n");
        loopyDelete(loop);
        return false;
    }

    if (!createTransport(&node2, port2)) {
        printf("  [FAIL] Could not create transport for node2\n");
        loopyTransportDestroy(node1.transport);
        loopyDelete(loop);
        return false;
    }

    printf("  Node1 listening on port %d (nodeId=1, clusterId=100)\n", port1);
    printf("  Node2 listening on port %d (nodeId=2, clusterId=100)\n", port2);

    /* Node2 connects to Node1 */
    printf("  Node2 connecting to Node1...\n");
    loopyTransportConnect(node2.transport, 1, "127.0.0.1", port1);

    /* Set timeout */
    loopyTimer *timeoutTimer =
        loopyTimerOneShotMs(loop, TEST_TIMEOUT_MS, timeoutCallback, &state);

    /* Run event loop - blocks until loopyStop() is called */
    loopyMain(loop);

    printf("  Both sides verified!\n");

    /* Phase 2: Test message exchange after handshake */
    if (node1.serverVerified && node2.clientVerified) {
        printf("  Sending test message from client to server...\n");
        const char *testMsg = "Hello from Node2!";
        state.complete = false; /* Reset for message phase */
        loopySessionSend(node2.clientSession, testMsg, strlen(testMsg));

        /* Run again to receive message */
        loopyMain(loop);
    }

    /* Cleanup: each session took its connection from the transport when
     * it was created, so every session is closed here, before the
     * transports and the loop go. */
    if (timeoutTimer) {
        loopyTimerCancel(timeoutTimer);
    }
    closeContextSessions(&node1);
    closeContextSessions(&node2);
    loopyTransportDestroy(node1.transport);
    loopyTransportDestroy(node2.transport);
    loopyDelete(loop);

    /* Check results */
    bool passed = (node1.serverVerified && node2.clientVerified &&
                   node1.messagesReceived > 0);

    printf("  Result: server_verified=%d, client_verified=%d, messages=%d\n",
           node1.serverVerified, node2.clientVerified, node1.messagesReceived);
    printf("  %s\n", passed ? "PASSED" : "FAILED");

    return passed;
}

/* ============================================================================
 * Test 2: Self-Connection Rejection
 * ============================================================================
 */

static bool test_self_connection(void) {
    printf("\n=== Test 2: Self-Connection Rejection ===\n");

    loopyLoop *loop = loopyNew(256);
    if (!loop) {
        printf("  [FAIL] Could not create event loop\n");
        return false;
    }

    /* Shared state - expecting rejection */
    TestState state = {0};
    state.loop = loop;
    state.expectRejection = true;

    TestContext node;
    int port = basePort + PORT_SELF;

    initContext(&node, loop, 1, 100, port, &state);
    state.node1 = &node;

    if (!createTransport(&node, port)) {
        printf("  [FAIL] Could not create transport\n");
        loopyDelete(loop);
        return false;
    }

    printf("  Node listening on port %d\n", port);
    printf("  Connecting to self...\n");

    /* Connect to ourselves */
    loopyTransportConnect(node.transport, 1, "127.0.0.1", port);

    /* Set timeout */
    loopyTimer *timeoutTimer =
        loopyTimerOneShotMs(loop, TEST_TIMEOUT_MS, timeoutCallback, &state);

    /* Run event loop */
    loopyMain(loop);

    /* Cleanup */
    if (timeoutTimer) {
        loopyTimerCancel(timeoutTimer);
    }
    closeContextSessions(&node);
    loopyTransportDestroy(node.transport);
    loopyDelete(loop);

    /* Self-connection should be rejected */
    bool passed = (node.serverRejected || node.clientRejected);

    printf("  Result: server_rejected=%d, client_rejected=%d\n",
           node.serverRejected, node.clientRejected);
    printf("  %s\n", passed ? "PASSED" : "FAILED");

    return passed;
}

/* ============================================================================
 * Test 3: Cluster Mismatch Rejection
 * ============================================================================
 */

static bool test_cluster_mismatch(void) {
    printf("\n=== Test 3: Cluster Mismatch Rejection ===\n");

    loopyLoop *loop = loopyNew(256);
    if (!loop) {
        printf("  [FAIL] Could not create event loop\n");
        return false;
    }

    /* Shared state - expecting rejection */
    TestState state = {0};
    state.loop = loop;
    state.expectRejection = true;

    TestContext node1, node2;
    int port1 = basePort + PORT_MISMATCH_1;
    int port2 = basePort + PORT_MISMATCH_2;

    initContext(&node1, loop, 1, 100, port1, &state); /* Cluster 100 */
    initContext(&node2, loop, 2, 200, port2,
                &state); /* Cluster 200 (different!) */
    state.node1 = &node1;
    state.node2 = &node2;

    if (!createTransport(&node1, port1) || !createTransport(&node2, port2)) {
        printf("  [FAIL] Could not create transports\n");
        loopyDelete(loop);
        return false;
    }

    printf("  Node1: clusterId=100\n");
    printf("  Node2: clusterId=200 (different!)\n");
    printf("  Node2 connecting to Node1...\n");

    loopyTransportConnect(node2.transport, 1, "127.0.0.1", port1);

    /* Set timeout */
    loopyTimer *timeoutTimer =
        loopyTimerOneShotMs(loop, TEST_TIMEOUT_MS, timeoutCallback, &state);

    /* Run event loop */
    loopyMain(loop);

    /* Cleanup */
    if (timeoutTimer) {
        loopyTimerCancel(timeoutTimer);
    }
    closeContextSessions(&node1);
    closeContextSessions(&node2);
    loopyTransportDestroy(node1.transport);
    loopyTransportDestroy(node2.transport);
    loopyDelete(loop);

    /* Cluster mismatch should be rejected */
    bool passed = (node1.serverRejected || node2.clientRejected);

    printf("  Result: server_rejected=%d, client_rejected=%d\n",
           node1.serverRejected, node2.clientRejected);
    printf("  %s\n", passed ? "PASSED" : "FAILED");

    return passed;
}

/* ============================================================================
 * Tests 4 to 6: a platform's peer disconnect, stop and destroy
 * ============================================================================
 *
 * Platform A (node 1) runs on its own loop; peer B (node 2) is a bare
 * transport with sessions on A's loop. Every driver step runs on an idle
 * handle, so no step runs inside a session's own delivery. The fail-safe
 * timer only fails a case: a case passes only by reaching its last step.
 *
 * Every session A ends is retired through one funnel, which reports
 * PEER_LEFT for each verified one: so when A's run returns (its shutdown
 * retires what is left), or when A's destroy returns, every peer that
 * joined has left exactly once. The destroy case drives A's loop itself
 * rather than through loopyPlatformRun, so the destroy meets the session
 * live; its PEER_LEFT handler reads the session, which asan checks.
 */

#define DRIVER_NODE_A 1
#define DRIVER_NODE_B 2
#define DRIVER_PING "ping"
#define DRIVER_PONG "pong"

typedef enum DriverCase {
    DRIVER_CASE_REDIAL,      /* A dials B, disconnects, sends, redials */
    DRIVER_CASE_MUTUAL_DIAL, /* B dials A, then A dials B: A's dial is kept */
    DRIVER_CASE_DESTROY,     /* A dials B, then is destroyed unstopped */
    DRIVER_CASE_HANDOVER     /* A dials B; the session, not the transport,
                              * holds the conn */
} DriverCase;

typedef enum DriverStep {
    STEP_DISCONNECT_AND_REDIAL, /* redial: disconnect, probe, redial */
    STEP_FIRST_PING,            /* redial: the first ping after the redial */
    STEP_SECOND_PING,           /* redial: after B saw its first session end */
    STEP_DIAL_DUPLICATE,        /* mutual: A dials B over B's verified dial */
    STEP_DISCONNECT,            /* mutual: A's dial kept, B's retired */
    STEP_HANDOVER_READ,         /* handover: A's session holds the conn */
    STEP_FINISH,                /* both: the last assertions */
    STEP_LEAVE_LOOP,            /* destroy: A's peer verified, leave the loop */
    STEP_COUNT
} DriverStep;

typedef struct Driver Driver;

typedef struct DriverStepContext {
    Driver *driver;
    DriverStep step;
} DriverStepContext;

struct Driver {
    DriverCase which;
    loopyPlatform *a;
    loopyLoop *loop;
    loopyTransport *b;
    loopyNodeId bId;
    int portA;
    int portB;

    /* A's platform events */
    uint32_t peerJoined;
    uint32_t peerLeft;
    uint32_t pongs;
    size_t peerCountAtLeft; /* A's peer count, read in its last PEER_LEFT */
    uint32_t leftUnnamed;   /* PEER_LEFTs whose session names no node B */
    bool destroyReady;      /* destroy: A's peer verified, loop left */
    bool dialedAtOnce;      /* handover: CONNECTED came inside the dial */
    bool disconnected;      /* mutual: A's disconnect has run */

    /* B's sessions, in the order B created them */
    loopySession *bFirst;
    loopySession *bSecond;
    bool bFirstClosed;
    bool bSecondClosed;
    uint32_t bRejected;

    /* Steps, each scheduled at most once */
    DriverStepContext steps[STEP_COUNT];
    loopyIdleHandle *idles[STEP_COUNT];

    bool done;
    bool passed;
    bool timedOut; /* the fail-safe fired, so it is not cancelled */
    char failure[256];
};

static void driverFail(Driver *d, const char *why) {
    if (d->done) {
        return;
    }
    d->done = true;
    d->passed = false;
    snprintf(d->failure, sizeof(d->failure), "%s", why);
    loopyPlatformStop(d->a);
}

static bool driverStepIdle(loopyLoop *loop, loopyIdleHandle *handle,
                           void *userData);

static void driverSchedule(Driver *d, DriverStep step) {
    if (d->done || d->idles[step]) {
        return;
    }
    d->steps[step].driver = d;
    d->steps[step].step = step;
    d->idles[step] = loopyIdleStart(d->loop, driverStepIdle, &d->steps[step]);
    if (!d->idles[step]) {
        driverFail(d, "could not schedule a step");
    }
}

/* The PEER_LEFTs a case owes once A has disconnected B: the mutual dial
 * also retired B's own dial when A's replaced it. */
static uint32_t driverLeftOwed(const Driver *d) {
    return d->which == DRIVER_CASE_MUTUAL_DIAL ? 2 : 1;
}

static void driverExpectDisconnected(Driver *d) {
    if (loopyPlatformSendToPeer(d->a, DRIVER_NODE_B, "x", 1)) {
        driverFail(d, "a send to the disconnected peer answered true");
        return;
    }
    if (loopyPlatformGetPeerCount(d->a) != 0) {
        driverFail(d, "the disconnected peer is still counted");
        return;
    }
    loopyPlatformStats stats;
    loopyPlatformGetStats(d->a, &stats);
    if (d->peerLeft != driverLeftOwed(d) ||
        stats.peersDisconnected != driverLeftOwed(d)) {
        driverFail(d, "the disconnect did not report the peer left once");
    }
}

static void driverRunStep(Driver *d, DriverStep step) {
    if (d->done) {
        return;
    }
    switch (step) {
    case STEP_DISCONNECT_AND_REDIAL:
        printf("  [A] Disconnecting node 2, then sending to it\n");
        loopyPlatformDisconnectPeer(d->a, DRIVER_NODE_B);
        driverExpectDisconnected(d);
        if (!d->done && !loopyPlatformConnectPeer(d->a, DRIVER_NODE_B,
                                                  "127.0.0.1", d->portB)) {
            driverFail(d, "the redial was refused");
        }
        break;

    case STEP_FIRST_PING:
    case STEP_SECOND_PING:
        printf("  [A] Sending %s to node 2\n", DRIVER_PING);
        if (!loopyPlatformSendToPeer(d->a, DRIVER_NODE_B, DRIVER_PING,
                                     strlen(DRIVER_PING))) {
            driverFail(d, "a send to the redialed peer answered false");
        }
        break;

    case STEP_DIAL_DUPLICATE:
        printf("  [A] Dialing node 2 over its verified inbound session\n");
        if (!loopyPlatformConnectPeer(d->a, DRIVER_NODE_B, "127.0.0.1",
                                      d->portB)) {
            driverFail(d, "the duplicate dial was refused at once");
        }
        break;

    case STEP_DISCONNECT: {
        /* THE ONE RULE, read on A: the session A holds for B is A's own
         * dial, since A is the lower identity. */
        const loopySession *kept =
            loopyPlatformGetPeerSession(d->a, DRIVER_NODE_B);
        if (!kept || loopySessionIsInbound(kept)) {
            driverFail(d, "A does not hold its own dial to the higher "
                          "identity");
            break;
        }
        printf("  [A] Disconnecting node 2, then sending to it\n");
        d->disconnected = true;
        loopyPlatformDisconnectPeer(d->a, DRIVER_NODE_B);
        driverExpectDisconnected(d);
        break;
    }

    case STEP_HANDOVER_READ:
        printf("  [A] The session holds the conn; the transport names "
               "none\n");
        if (loopyTransportGetPeerConn(loopyPlatformGetTransport(d->a),
                                      DRIVER_NODE_B)) {
            driverFail(d, "the transport names a conn its session took");
            break;
        }
        loopyPlatformDisconnectPeer(d->a, DRIVER_NODE_B);
        driverExpectDisconnected(d);
        break;

    case STEP_FINISH: {
        loopyPlatformStats stats;
        loopyPlatformGetStats(d->a, &stats);
        const size_t expectPeers = d->which == DRIVER_CASE_REDIAL ? 1 : 0;
        if (loopyPlatformGetPeerCount(d->a) != expectPeers) {
            driverFail(d, "the peer count is wrong at the end");
        } else if (d->peerLeft != driverLeftOwed(d) ||
                   stats.peersDisconnected != driverLeftOwed(d)) {
            driverFail(d, "the peer was reported leaving other than once");
        } else if (d->which == DRIVER_CASE_REDIAL &&
                   (d->peerJoined != 2 || d->bRejected != 0)) {
            driverFail(d, "the redial was not verified exactly once");
        } else if (d->which == DRIVER_CASE_MUTUAL_DIAL &&
                   (d->peerJoined != 2 || d->bRejected != 0)) {
            driverFail(d, "the lower identity's dial did not replace the "
                          "higher identity's");
        } else if (d->which == DRIVER_CASE_HANDOVER && d->peerJoined != 1) {
            driverFail(d, "the handed-over dial was not verified once");
        } else {
            d->done = true;
            d->passed = true;
            loopyPlatformStop(d->a);
        }
        break;
    }

    case STEP_LEAVE_LOOP:
        if (loopyPlatformGetPeerCount(d->a) != 1) {
            driverFail(d, "the peer is not counted before the destroy");
        } else {
            /* The verdict is read after the destroy returns */
            d->done = true;
            d->destroyReady = true;
            loopyStop(d->loop);
        }
        break;

    case STEP_COUNT:
        break;
    }
}

static bool driverStepIdle(loopyLoop *loop, loopyIdleHandle *handle,
                           void *userData) {
    DriverStepContext *ctx = (DriverStepContext *)userData;
    (void)loop;
    (void)handle;
    driverRunStep(ctx->driver, ctx->step);
    return false; /* one shot: the handle is freed after the loop stops */
}

/* The redial case's second ping waits for both the first pong and B's
 * first session ending: A's disconnect freed its conn at once, and B's
 * first session ending (its EOF) is the wait, so the second round trip
 * runs over the redial alone. */
static void driverMaybeSecondPing(Driver *d) {
    if (d->which == DRIVER_CASE_REDIAL && d->pongs == 1 && d->bFirstClosed) {
        driverSchedule(d, STEP_SECOND_PING);
    }
}

/* The mutual dial's disconnect waits for both A's own dial verified and
 * B's dial retired (B's first session ending). */
static void driverMaybeDisconnectMutual(Driver *d) {
    if (d->which == DRIVER_CASE_MUTUAL_DIAL && d->peerJoined == 2 &&
        d->bFirstClosed) {
        driverSchedule(d, STEP_DISCONNECT);
    }
}

static void driverPlatformCallback(loopyPlatform *platform,
                                   loopyPlatformEvent event,
                                   loopySession *session, const void *data,
                                   size_t len, void *userData) {
    Driver *d = (Driver *)userData;

    switch (event) {
    case LOOPY_PLATFORM_EVENT_PEER_JOINED:
        d->peerJoined++;
        printf("  [A] PEER_JOINED (%" PRIu32 ")\n", d->peerJoined);
        if (d->which == DRIVER_CASE_DESTROY) {
            driverSchedule(d, STEP_LEAVE_LOOP);
        } else if (d->which == DRIVER_CASE_HANDOVER) {
            driverSchedule(d, STEP_HANDOVER_READ);
        } else if (d->which == DRIVER_CASE_REDIAL) {
            driverSchedule(d, d->peerJoined == 1 ? STEP_DISCONNECT_AND_REDIAL
                                                 : STEP_FIRST_PING);
        } else if (d->peerJoined == 1) {
            driverSchedule(d, STEP_DIAL_DUPLICATE);
        } else if (d->peerJoined == 2) {
            driverMaybeDisconnectMutual(d);
        } else {
            driverFail(d, "a third dial was verified");
        }
        break;

    case LOOPY_PLATFORM_EVENT_PEER_LEFT: {
        /* The session is reported live: reading it here is checked by
         * asan, and the platform has already stopped counting it. */
        d->peerLeft++;
        d->peerCountAtLeft = loopyPlatformGetPeerCount(platform);
        const loopyNodeId *peer = loopySessionGetPeerId(session);
        if (!peer || peer->nodeId != DRIVER_NODE_B) {
            d->leftUnnamed++;
        }
        printf("  [A] PEER_LEFT (%" PRIu32 ")\n", d->peerLeft);
        break;
    }

    case LOOPY_PLATFORM_EVENT_MESSAGE:
        if (len == strlen(DRIVER_PONG) && memcmp(data, DRIVER_PONG, len) == 0) {
            d->pongs++;
            printf("  [A] Received %s (%" PRIu32 ")\n", DRIVER_PONG, d->pongs);
            if (d->pongs == 1) {
                driverMaybeSecondPing(d);
            } else {
                driverSchedule(d, STEP_FINISH);
            }
        }
        break;

    default:
        break;
    }
}

static void driverBSessionCallback(loopySession *session,
                                   loopySessionEvent event, const void *data,
                                   size_t len, void *userData) {
    Driver *d = (Driver *)userData;
    const char *which = session == d->bFirst ? "first" : "second";

    switch (event) {
    case LOOPY_SESSION_EVENT_REJECTED:
        d->bRejected++;
        printf(
            "  [B] %s session rejected: %s\n", which,
            loopySessionRejectReasonName(loopySessionGetRejectReason(session)));
        break;

    case LOOPY_SESSION_EVENT_MESSAGE:
        if (len == strlen(DRIVER_PING) && memcmp(data, DRIVER_PING, len) == 0) {
            printf("  [B] Answering %s on its %s session\n", DRIVER_PONG,
                   which);
            loopySessionSend(session, DRIVER_PONG, strlen(DRIVER_PONG));
        }
        break;

    case LOOPY_SESSION_EVENT_DISCONNECTED:
        printf("  [B] %s session ended\n", which);
        if (session == d->bFirst) {
            d->bFirstClosed = true;
            if (d->which == DRIVER_CASE_REDIAL) {
                driverMaybeSecondPing(d);
            } else if (d->which == DRIVER_CASE_MUTUAL_DIAL) {
                driverMaybeDisconnectMutual(d);
            } else if (d->which == DRIVER_CASE_HANDOVER) {
                driverSchedule(d, STEP_FINISH);
            }
        } else if (session == d->bSecond) {
            d->bSecondClosed = true;
            if (d->which == DRIVER_CASE_MUTUAL_DIAL) {
                if (d->disconnected) {
                    driverSchedule(d, STEP_FINISH);
                } else {
                    driverFail(d, "the lower identity's own dial was "
                                  "rejected as the duplicate");
                }
            }
        }
        break;

    default:
        break;
    }
}

static void driverBTransportCallback(loopyTransport *transport,
                                     loopyTransportEvent event, loopyConn *conn,
                                     loopyTransportConnType connType,
                                     const void *data, size_t len,
                                     void *userData) {
    Driver *d = (Driver *)userData;
    (void)data;
    (void)len;

    if (event != LOOPY_TRANSPORT_NEW_CONNECTION &&
        event != LOOPY_TRANSPORT_CONNECTED) {
        return;
    }

    /* The session takes the conn from the transport */
    loopyTransportRelease(transport, conn);

    loopySessionConfig cfg;
    loopySessionConfigInit(&cfg);
    cfg.localId = d->bId;
    loopySession *session = loopySessionCreate(
        conn, connType == LOOPY_CONN_INBOUND, driverBSessionCallback, d, &cfg);
    if (!session) {
        driverFail(d, "B could not create a session");
        return;
    }
    if (!d->bFirst) {
        d->bFirst = session;
    } else if (!d->bSecond) {
        d->bSecond = session;
    } else {
        loopySessionClose(session);
        driverFail(d, "B received a third connection");
        return;
    }
    loopySessionStartHandshake(session);
}

static void driverTimeout(loopyLoop *loop, loopyTimer *timer, void *userData) {
    Driver *d = (Driver *)userData;
    (void)loop;
    (void)timer;
    d->timedOut = true;
    driverFail(d, "timed out");
}

static bool runDriver(DriverCase which, const char *title, int portA,
                      int portB) {
    printf("\n=== %s ===\n", title);

    Driver d = {0};
    d.which = which;
    d.portA = portA;
    d.portB = portB;

    loopyPlatformConfig cfg;
    loopyPlatformConfigInit(&cfg);
    cfg.nodeId = DRIVER_NODE_A;
    cfg.listenAddr = "127.0.0.1";
    cfg.listenPort = portA;
    cfg.callback = driverPlatformCallback;
    cfg.userData = &d;
    if (which == DRIVER_CASE_REDIAL &&
        !loopyPlatformConfigAddPeer(&cfg, DRIVER_NODE_B, "127.0.0.1", portB)) {
        printf("  [FAIL] Could not configure the peer\n");
        return false;
    }

    d.bId.nodeId = DRIVER_NODE_B;
    d.bId.clusterId = cfg.clusterId;
    d.a = loopyPlatformCreate(&cfg);
    loopyPlatformConfigCleanup(&cfg);
    if (!d.a) {
        printf("  [FAIL] Could not create platform A\n");
        return false;
    }
    d.loop = loopyPlatformGetLoop(d.a);

    d.bId.runId = generateRunId();
    d.bId.port = portB;
    snprintf(d.bId.addr, sizeof(d.bId.addr), "127.0.0.1");

    loopyTransportConfig bCfg;
    loopyTransportConfigInit(&bCfg);
    bCfg.port = portB;
    bCfg.bindAddr = "127.0.0.1";
    bCfg.autoReconnect = false;
    d.b = loopyTransportCreate(d.loop, driverBTransportCallback, &d, &bCfg);
    if (!d.b || !loopyTransportStart(d.b)) {
        printf("  [FAIL] Could not create peer B's transport\n");
        loopyTransportDestroy(d.b);
        loopyPlatformDestroy(d.a);
        return false;
    }

    if (which == DRIVER_CASE_MUTUAL_DIAL &&
        !loopyTransportConnect(d.b, DRIVER_NODE_A, "127.0.0.1", portA)) {
        printf("  [FAIL] B could not dial A\n");
        loopyTransportDestroy(d.b);
        loopyPlatformDestroy(d.a);
        return false;
    }

    loopyTimer *timeout =
        loopyTimerOneShotMs(d.loop, TEST_TIMEOUT_MS, driverTimeout, &d);

    if (which == DRIVER_CASE_HANDOVER) {
        /* THE DIAL, before the run: a connect that completes at once hands
         * the conn to its session inside this call. */
        if (!loopyPlatformConnectPeer(d.a, DRIVER_NODE_B, "127.0.0.1", portB)) {
            driverFail(&d, "A could not dial B");
        } else {
            const loopyConn *held = loopyTransportGetPeerConn(
                loopyPlatformGetTransport(d.a), DRIVER_NODE_B);
            d.dialedAtOnce =
                !held || loopyConnGetState(held) != LOOPY_CONN_CONNECTING;
            printf("  [A] The dial delivered CONNECTED %s\n",
                   d.dialedAtOnce ? "before it returned" : "on a later turn");
        }
    }

    if (which == DRIVER_CASE_DESTROY) {
        /* A's loop is driven here, never through its run, so no shutdown
         * retires A's session before the destroy does. */
        if (!loopyPlatformConnectPeer(d.a, DRIVER_NODE_B, "127.0.0.1", portB)) {
            driverFail(&d, "A could not dial B");
        } else {
            loopyMain(d.loop);
        }
    } else {
        loopyPlatformRun(d.a);

        /* The run's shutdown retires every session it finds */
        if (d.passed && (d.peerLeft != d.peerJoined || d.leftUnnamed != 0 ||
                         loopyPlatformGetPeerCount(d.a) != 0)) {
            d.passed = false;
            snprintf(d.failure, sizeof(d.failure),
                     "the shutdown left a peer unreported: %" PRIu32
                     " joined, %" PRIu32 " left",
                     d.peerJoined, d.peerLeft);
        }
    }

    if (timeout && !d.timedOut) {
        loopyTimerCancel(timeout);
    }
    for (size_t i = 0; i < STEP_COUNT; i++) {
        loopyIdleFree(d.idles[i]);
    }
    loopySessionClose(d.bFirst);
    loopySessionClose(d.bSecond);
    loopyTransportDestroy(d.b);

    /* THE STOP LEAVES A'S LOOP EMPTY: after the run returned and B is
     * gone, no descriptor, idle or prepare handle stays on it. */
    if (which != DRIVER_CASE_DESTROY && d.passed &&
        (loopyGetMaxFd(d.loop) != -1 || loopyIdleCount(d.loop) != 0 ||
         loopyPrepareCount(d.loop) != 0)) {
        d.passed = false;
        snprintf(d.failure, sizeof(d.failure),
                 "the stop left A's loop holding fd %d, %zu idle and %zu "
                 "prepare handle(s)",
                 loopyGetMaxFd(d.loop), loopyIdleCount(d.loop),
                 loopyPrepareCount(d.loop));
    }
    loopyPlatformDestroy(d.a);

    /* The destroy retires every session it finds, the last reported
     * with the platform counting no peer */
    if (d.destroyReady) {
        if (d.peerLeft != d.peerJoined || d.peerCountAtLeft != 0 ||
            d.leftUnnamed != 0) {
            snprintf(d.failure, sizeof(d.failure),
                     "the destroy left a peer unreported: %" PRIu32
                     " joined, %" PRIu32 " left",
                     d.peerJoined, d.peerLeft);
        } else {
            d.passed = true;
        }
    }

    if (d.passed) {
        printf("  PASSED\n");
    } else {
        printf("  FAILED: %s\n", d.done ? d.failure : "the loop ended early");
    }
    return d.passed;
}

static bool test_platform_disconnect_then_redial(void) {
    return runDriver(
        DRIVER_CASE_REDIAL, "Test 4: Platform Disconnect, Send, Redial, Send",
        basePort + PORT_DISCONNECT_A, basePort + PORT_DISCONNECT_B);
}

static bool test_platform_disconnect_after_mutual_dial(void) {
    return runDriver(DRIVER_CASE_MUTUAL_DIAL,
                     "Test 5: The Lower Identity's Dial Replaces A Peer's",
                     basePort + PORT_MUTUAL_A, basePort + PORT_MUTUAL_B);
}

static bool test_immediate_connect_hands_over(void) {
    return runDriver(DRIVER_CASE_HANDOVER,
                     "Test 9: A Dial Is Handed Over Before It Is Named",
                     basePort + PORT_HANDOVER_A, basePort + PORT_HANDOVER_B);
}

static bool test_platform_destroy_with_live_peer(void) {
    return runDriver(DRIVER_CASE_DESTROY,
                     "Test 6: Platform Destroyed With A Live Peer",
                     basePort + PORT_DESTROY_A, basePort + PORT_DESTROY_B);
}

/* ============================================================================
 * Tests 7 and 8: a conn holds no loop state, and its end is its close
 * ============================================================================
 *
 * A conn over one end of a socketpair, on its own loop.  Its callback
 * counts the end and stops the conn's loop.  A close made outside every
 * delivery on the conn's stream completes before it returns, so a case
 * runs a loop only while the end has not yet come (a run discards a stop
 * made before it).
 */

typedef struct ConnEndProbe {
    loopyLoop *loop;
    uint32_t ends;
} ConnEndProbe;

static void connEndProbeCallback(loopyConn *conn, loopyConnEvent event,
                                 const void *data, size_t len, void *userData) {
    ConnEndProbe *p = (ConnEndProbe *)userData;
    (void)conn;
    (void)data;
    (void)len;
    if (event == LOOPY_CONN_EVENT_CLOSE || event == LOOPY_CONN_EVENT_ERROR) {
        p->ends++;
        loopyStop(p->loop);
    }
}

static bool stopLoopIdle(loopyLoop *loop, loopyIdleHandle *handle,
                         void *userData) {
    (void)handle;
    (void)userData;
    loopyStop(loop);
    return false;
}

/* One more turn of `loop`: an idle stops it. */
static void turnLoopOnce(loopyLoop *loop) {
    loopyIdleHandle *idle = loopyIdleStart(loop, stopLoopIdle, NULL);
    if (idle) {
        loopyMain(loop);
        loopyIdleFree(idle);
    }
}

/* A conn over sv[0] on `loop`; sv[1] stays the caller's. */
static loopyConn *connOverPair(loopyLoop *loop, int sv[2], ConnEndProbe *p) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return NULL;
    }
    loopyStream *stream = loopyStreamFromFd(loop, sv[0], LOOPY_STREAM_TCP);
    if (!stream) {
        close(sv[0]);
        close(sv[1]);
        return NULL;
    }
    p->loop = loop;
    loopyConn *conn =
        loopyConnFromStream(stream, connEndProbeCallback, p, NULL);
    if (!conn) {
        loopyStreamClose(stream, NULL, NULL);
        close(sv[1]);
    }
    return conn;
}

/* Close `conn` and run its loop until its end, if the close has not
 * already delivered it. */
static void closeConnToItsEnd(loopyConn *conn, ConnEndProbe *p) {
    loopyConnClose(conn);
    if (p->ends == 0) {
        loopyMain(p->loop);
    }
}

static bool test_two_loops_each_close_a_conn(void) {
    printf("\n=== Test 7: Two Loops Each Close A Conn ===\n");
    loopyLoop *a = loopyNew(64);
    loopyLoop *b = loopyNew(64);
    ConnEndProbe pa = {0};
    ConnEndProbe pb = {0};
    int sva[2] = {-1, -1};
    int svb[2] = {-1, -1};
    loopyConn *ca = a ? connOverPair(a, sva, &pa) : NULL;
    loopyConn *cb = b ? connOverPair(b, svb, &pb) : NULL;
    bool passed = false;
    if (ca && cb) {
        closeConnToItsEnd(ca, &pa);
        turnLoopOnce(a);
        const size_t prepareAfterA = loopyPrepareCount(a);
        closeConnToItsEnd(cb, &pb);
        const size_t prepareAfterB = loopyPrepareCount(a);
        printf("  A's prepare handles: %zu after its own close, %zu after "
               "B's; ends A=%" PRIu32 " B=%" PRIu32 "; idle A=%zu B=%zu\n",
               prepareAfterA, prepareAfterB, pa.ends, pb.ends,
               loopyIdleCount(a), loopyIdleCount(b));
        passed = pa.ends == 1 && pb.ends == 1 && prepareAfterA == 0 &&
                 prepareAfterB == 0 && loopyIdleCount(a) == 0 &&
                 loopyIdleCount(b) == 0 && loopyPrepareCount(b) == 0;
    }
    if (sva[1] >= 0) {
        close(sva[1]);
    }
    if (svb[1] >= 0) {
        close(svb[1]);
    }
    loopyDelete(a);
    loopyDelete(b);
    printf("  %s\n", passed ? "PASSED"
                            : "FAILED: a close touched another loop's "
                              "handles, or left one on its own");
    return passed;
}

static bool test_peer_end_frees_the_conn(void) {
    printf("\n=== Test 8: A Peer's End Frees The Conn ===\n");
    loopyLoop *loop = loopyNew(64);
    ConnEndProbe p = {0};
    int sv[2] = {-1, -1};
    loopyConn *conn = loop ? connOverPair(loop, sv, &p) : NULL;
    bool passed = false;
    if (conn) {
        close(sv[1]);
        sv[1] = -1;
        loopyMain(loop);
        const int maxFd = loopyGetMaxFd(loop);
        printf("  ends=%" PRIu32 ", the loop's highest registered fd %d\n",
               p.ends, maxFd);
        passed = p.ends == 1 && maxFd == -1;
    }
    if (sv[1] >= 0) {
        close(sv[1]);
    }
    loopyDelete(loop);
    printf("  %s\n", passed ? "PASSED"
                            : "FAILED: the ended conn's stream is still "
                              "registered");
    return passed;
}

/* ============================================================================
 * Tests 10 to 12: loopy's own rows, run in this process
 * ============================================================================
 */

static bool test_loopy_stale_fired_event(void) {
    printf("\n=== Test 10: loopy, A Stale Event In One Poll Batch ===\n");
    const int fails = loopyStaleFiredEventSelfTest();
    printf("  %s\n", fails == 0 ? "PASSED" : "FAILED");
    return fails == 0;
}

static bool test_loopy_shutdown_carries_the_write_error(void) {
    printf("\n=== Test 11: loopy, A Shutdown Over A Failed Write ===\n");
    const int fails = loopyStreamShutdownCarriesTheWriteErrorSelfTest();
    printf("  %s\n", fails == 0 ? "PASSED" : "FAILED");
    return fails == 0;
}

static bool test_loopy_no_signal_on_a_gone_peer(void) {
    printf("\n=== Test 12: loopy, No Signal On A Gone Peer ===\n");
    const int fails = loopyStreamNoSignalOnAGonePeerSelfTest();
    printf("  %s\n", fails == 0 ? "PASSED" : "FAILED");
    return fails == 0;
}

/* ============================================================================
 * Test 13: two candidates that collide once separate on a later retry
 * ============================================================================
 *
 * Two candidates that lost the same round in the same tick (the split
 * vote of a group that lost its leader) re-arm their retry slots in that
 * tick.  The pair elects a leader once one retry fires more than one
 * broadcast time before the other: the earlier, higher-term request then
 * reaches the later candidate before it campaigns again.  The heartbeat
 * interval is the demo's broadcast-time scale, so a gap above it is the
 * separation read here.  A fixed retry period re-arms both at the same
 * instant every round, and the pair campaigns in lockstep forever. */

/* Seeds whose FIRST retry draws coincide over the default band (both
 * 208 ms from [150, 300)), so the first collision is certain by the draw
 * as well as by the shared tick; their second draws (262 and 152 ms)
 * differ by more than one heartbeat interval. */
#define RETRY_CASE_SEED_A 5u
#define RETRY_CASE_SEED_B 7u

/* Retries each candidate may lose before the case reads a lockstep.  The
 * seeds above separate on the second; a fixed period never separates. */
#define RETRY_CASE_ROUNDS 8u

/* The two candidates */
enum { RETRY_CASE_CANDIDATES = 2 };

typedef struct RetryCandidate {
    loopyTimerMgr *timers;
    uint64_t firedUs[RETRY_CASE_ROUNDS];
    uint32_t fired;
} RetryCandidate;

typedef struct RetryCase {
    loopyLoop *loop;
    loopyTimer *guard;
    RetryCandidate node[RETRY_CASE_CANDIDATES];
    uint64_t separationUs;
    uint32_t separatedAt; /* a round index, or RETRY_CASE_ROUNDS for none */
    bool guardFired;
} RetryCase;

static uint64_t retryGapUs(const RetryCase *rc, uint32_t round) {
    const uint64_t a = rc->node[0].firedUs[round];
    const uint64_t b = rc->node[1].firedUs[round];
    return a > b ? a - b : b - a;
}

static void retryCaseTimer(loopyTimerMgr *mgr, loopyTimerType type,
                           void *userData) {
    RetryCase *rc = (RetryCase *)userData;
    if (type != LOOPY_TIMER_ELECTION_BACKOFF) {
        return;
    }
    RetryCandidate *self =
        rc->node[0].timers == mgr ? &rc->node[0] : &rc->node[1];
    const RetryCandidate *other =
        self == &rc->node[0] ? &rc->node[1] : &rc->node[0];
    if (self->fired >= RETRY_CASE_ROUNDS) {
        return;
    }
    const uint32_t round = self->fired;
    self->firedUs[round] = timeUtilMonotonicUs();
    self->fired++;

    /* The round closes on its second fire. */
    if (other->fired > round && retryGapUs(rc, round) > rc->separationUs) {
        rc->separatedAt = round;
        loopyStop(rc->loop);
        return;
    }
    if (rc->node[0].fired >= RETRY_CASE_ROUNDS &&
        rc->node[1].fired >= RETRY_CASE_ROUNDS) {
        loopyStop(rc->loop);
        return;
    }
    /* The round was lost: kraft re-arms the retry slot after every
     * campaign that did not promote (rpcCandidate.c). */
    if (self->fired < RETRY_CASE_ROUNDS) {
        loopyTimerStartElectionBackoff(mgr);
    }
}

static void retryCaseGuard(loopyLoop *loop, loopyTimer *timer, void *userData) {
    RetryCase *rc = (RetryCase *)userData;
    (void)timer;
    rc->guard = NULL;
    rc->guardFired = true;
    loopyStop(loop);
}

static bool test_election_retry_separates_after_a_collision(void) {
    printf("\n=== Test 13: Two Candidates That Collide Once Separate ===\n");
    RetryCase rc = {0};
    rc.separatedAt = RETRY_CASE_ROUNDS;
    rc.loop = loopyNew(64);
    bool passed = false;
    if (!rc.loop) {
        printf("  FAILED: no loop\n");
        return false;
    }

    const uint64_t seeds[RETRY_CASE_CANDIDATES] = {RETRY_CASE_SEED_A,
                                                   RETRY_CASE_SEED_B};
    loopyTimerConfig cfg;
    for (uint32_t i = 0; i < RETRY_CASE_CANDIDATES; i++) {
        loopyTimerConfigInit(&cfg);
        cfg.electionSeed = seeds[i];
        rc.node[i].timers =
            loopyTimerMgrCreate(rc.loop, retryCaseTimer, &rc, &cfg);
    }
    rc.separationUs = (uint64_t)cfg.heartbeatIntervalMs * 1000u;

    if (rc.node[0].timers && rc.node[1].timers) {
        /* Every candidate may use its whole budget, twice over. */
        const uint64_t guardMs = (uint64_t)RETRY_CASE_CANDIDATES *
                                 (RETRY_CASE_ROUNDS + 1u) *
                                 (uint64_t)cfg.electionTimeoutMaxMs;
        rc.guard = loopyTimerOneShotMs(rc.loop, guardMs, retryCaseGuard, &rc);

        /* Both lost the same round in this one tick. */
        loopyTimerStartElectionBackoff(rc.node[0].timers);
        loopyTimerStartElectionBackoff(rc.node[1].timers);
        loopyMain(rc.loop);

        const uint32_t rounds = rc.node[0].fired < rc.node[1].fired
                                    ? rc.node[0].fired
                                    : rc.node[1].fired;
        for (uint32_t r = 0; r < rounds; r++) {
            printf("  round %" PRIu32 ": retry gap %" PRIu64 " us\n", r,
                   retryGapUs(&rc, r));
        }
        passed = !rc.guardFired && rc.separatedAt < RETRY_CASE_ROUNDS;
        if (passed) {
            printf("  the retries separated by more than %" PRIu64
                   " us at round %" PRIu32 "\n",
                   rc.separationUs, rc.separatedAt);
        } else {
            printf("  no round of %u separated the retries by more than "
                   "%" PRIu64 " us\n",
                   RETRY_CASE_ROUNDS, rc.separationUs);
        }
    }

    if (rc.guard) {
        loopyTimerCancel(rc.guard);
    }
    for (uint32_t i = 0; i < RETRY_CASE_CANDIDATES; i++) {
        loopyTimerMgrDestroy(rc.node[i].timers);
    }
    loopyDelete(rc.loop);
    printf("  %s\n",
           passed ? "PASSED" : "FAILED: the two candidates retry in lockstep");
    return passed;
}

/* ============================================================================
 * Test 14: a refused peer releases the peers configured before it
 * ============================================================================
 *
 * loopyServerCreate copies its peers into a platform configuration one by
 * one, and a peer the copy refuses ends the create.  Whatever the copy
 * already holds is released on that end as on every other.  The witness
 * is the count of allocations made through datakit's allocator that are
 * still live after the refused create: LeakSanitizer is off on this host,
 * and the peers array holds no descriptor the per-case baseline sees. */

static int64_t allocLive;
static datakitConfig allocInner;

static void *allocCountCalloc(size_t count, size_t sz) {
    void *p = allocInner.localCalloc(count, sz);
    allocLive += p != NULL;
    return p;
}

static void *allocCountRealloc(void *ptr, size_t sz) {
    void *p = allocInner.localRealloc(ptr, sz);
    allocLive += !ptr && p;
    return p;
}

static void *allocCountReallocSlate(void *ptr, size_t sz) {
    void *p = allocInner.localReallocSlate(ptr, sz);
    allocLive += !ptr && p;
    return p;
}

static void allocCountFree(void *ptr) {
    allocLive -= ptr != NULL;
    allocInner.localFree(ptr);
}

static void *allocCountMalloc(size_t sz) {
    void *p = allocInner.localMalloc(sz);
    allocLive += p != NULL;
    return p;
}

static int allocCountMemalign(void **memptr, size_t alignment, size_t size) {
    const int r = allocInner.localMemalign(memptr, alignment, size);
    allocLive += r == 0;
    return r;
}

/* The case's node ids: itself, and the two peers it configures */
enum {
    REFUSED_PEER_SELF = 1,
    REFUSED_PEER_FIRST = 2,
    REFUSED_PEER_SECOND = 3,
};

static bool test_refused_peer_releases_the_configured_peers(void) {
    printf("\n=== Test 14: A Refused Peer Releases The Peers Before It ===\n");

    /* The create refuses before it binds or dials, so the port is never
     * opened. */
    const int port = basePort + PORT_REFUSED_PEER;
    loopyServerConfig cfg;
    loopyServerConfigInit(&cfg);
    cfg.nodeId = REFUSED_PEER_SELF;
    cfg.listenAddr = "127.0.0.1";
    cfg.listenPort = port;
    if (!loopyServerConfigAddPeer(&cfg, REFUSED_PEER_FIRST, "127.0.0.1",
                                  port) ||
        !loopyServerConfigAddPeer(&cfg, REFUSED_PEER_SECOND, "127.0.0.1",
                                  port)) {
        loopyServerConfigCleanup(&cfg);
        printf("  FAILED: could not configure the peers\n");
        return false;
    }
    /* The platform's copy refuses a peer with no port: the second, after
     * the first is copied. */
    cfg.peers[1].port = 0;

    /* Any first-use state of the create path's draws exists before the
     * count starts. */
    loopyTimerConfig warm;
    loopyTimerConfigInit(&warm);

    allocInner = datakitConfigMemory__;
    datakitConfig counting = allocInner;
    counting.localCalloc = allocCountCalloc;
    counting.localRealloc = allocCountRealloc;
    counting.localReallocSlate = allocCountReallocSlate;
    counting.localFree = allocCountFree;
    counting.localMalloc = allocCountMalloc;
    counting.localMemalign = allocCountMemalign;
    allocLive = 0;
    const bool counted = datakitConfigSet(&counting);
    loopyServer *server = loopyServerCreate(&cfg);
    const int64_t live = allocLive;
    datakitConfigSet(&allocInner);

    if (server) {
        loopyServerDestroy(server);
    }
    loopyServerConfigCleanup(&cfg);

    const bool passed = counted && !server && live == 0;
    printf("  create %s; allocations live after it: %" PRId64 "\n",
           server ? "succeeded" : "refused", live);
    printf("  %s\n", passed ? "PASSED"
                            : "FAILED: the refused create left the peers "
                              "it had copied allocated");
    return passed;
}

/* ============================================================================
 * Main
 * ============================================================================
 */

typedef struct HandshakeCase {
    const char *name;
    bool (*run)(void);
} HandshakeCase;

/* Two loops' closes run first, so no earlier case's loop is the first to
 * complete a close. */
static const HandshakeCase handshakeCases[] = {
    {"two-loops", test_two_loops_each_close_a_conn},
    {"peer-end", test_peer_end_frees_the_conn},
    {"normal", test_normal_handshake},
    {"self", test_self_connection},
    {"mismatch", test_cluster_mismatch},
    {"redial", test_platform_disconnect_then_redial},
    {"mutual", test_platform_disconnect_after_mutual_dial},
    {"destroy", test_platform_destroy_with_live_peer},
    {"handover", test_immediate_connect_hands_over},
    {"loopy-stale-event", test_loopy_stale_fired_event},
    {"loopy-shutdown-error", test_loopy_shutdown_carries_the_write_error},
    {"loopy-no-signal", test_loopy_no_signal_on_a_gone_peer},
    {"election-retry-separates-after-a-collision",
     test_election_retry_separates_after_a_collision},
    {"refused-peer-releases-the-configured-peers",
     test_refused_peer_releases_the_configured_peers},
};

/* The process's open descriptors, probed one by one up to its limit. */
static size_t openDescriptorCount(void) {
    struct rlimit lim;
    long max = sysconf(_SC_OPEN_MAX);
    if (getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur != RLIM_INFINITY &&
        (max < 0 || (rlim_t)max > lim.rlim_cur)) {
        max = (long)lim.rlim_cur;
    }
    size_t open = 0;
    for (long fd = 0; fd < max; fd++) {
        if (fcntl((int)fd, F_GETFD) != -1 || errno != EBADF) {
            open++;
        }
    }
    return open;
}

/* The highest TCP port number */
#define TEST_PORT_MAX 65535

int main(int argc, char *argv[]) {
    /* Line-buffered, so a case that ends the process by a signal leaves
     * every earlier case's verdict in the log. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("Loopy Demo - Handshake Protocol Tests\n");
    printf("=====================================\n");

    char *end = NULL;
    const long base = argc >= 2 ? strtol(argv[1], &end, 10) : 0;
    if (argc < 2 || argc > 3 || !end || *end != '\0' || base <= 0 ||
        base > TEST_PORT_MAX - PORT_SPAN) {
        fprintf(stderr, "usage: %s <base-port> [case]\n", argv[0]);
        return 2;
    }
    basePort = (int)base;
    const char *only = argc == 3 ? argv[2] : NULL;

    int passed = 0;
    int total = 0;
    const size_t caseCount = sizeof(handshakeCases) / sizeof(handshakeCases[0]);
    for (size_t i = 0; i < caseCount; i++) {
        const HandshakeCase *c = &handshakeCases[i];
        if (only && strcmp(only, c->name) != 0) {
            continue;
        }
        total++;
        const size_t before = openDescriptorCount();
        bool ok = c->run();
        const size_t after = openDescriptorCount();
        if (after != before) {
            printf("  FAILED: case %s left %zu descriptor(s) open (%zu before, "
                   "%zu after)\n",
                   c->name, after > before ? after - before : 0, before, after);
            ok = false;
        }
        if (ok) {
            passed++;
        }
    }
    if (total == 0) {
        fprintf(stderr, "%s: no case named %s\n", argv[0], only);
        return 2;
    }

    /* Summary */
    printf("\n=== Test Summary ===\n");
    printf("  Passed: %d/%d\n", passed, total);

    if (passed == total) {
        printf("\n*** ALL TESTS PASSED ***\n");
        return 0;
    } else {
        printf("\n*** SOME TESTS FAILED ***\n");
        return 1;
    }
}
