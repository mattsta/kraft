/* loopyPlatform - Server lifecycle and orchestration
 *
 * Implementation of central orchestrator for loopy-demo.
 */

#include "loopyPlatform.h"
#include "loopyCluster.h"

/* loopy headers */
#include "../../deps/loopy/src/loopy.h"
#include "../../deps/loopy/src/loopyTimer.h"

#include "../../deps/datakit/src/dkRandom.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ============================================================================
 * Constants
 * ============================================================================
 */

/* Maximum peers we can track */
#define MAX_PEERS 128

/* Maximum sessions (inbound + outbound) */
#define MAX_SESSIONS 256

/* ============================================================================
 * Internal Structures
 * ============================================================================
 */

/**
 * Session entry in the session table.
 */
typedef struct SessionEntry {
    loopySession *session;
    uint64_t nodeId; /* Peer's node ID (0 if unknown/pending) */
    bool inbound;    /* Whether this was an inbound connection */
    bool verified;   /* Whether handshake completed */
    struct SessionEntry *next;
} SessionEntry;

struct loopyPlatform {
    /* State */
    loopyPlatformState state;

    /* Identity */
    loopyNodeId localId;

    /* Subsystems (owned by platform) */
    loopyLoop *loop;
    loopyTimerMgr *timerMgr;
    loopyTransport *transport;
    loopyCluster *cluster; /* Optional cluster manager */

    /* Session management */
    SessionEntry *sessions; /* Linked list of all sessions */
    size_t sessionCount;
    size_t verifiedCount;

    /* Peer configuration (for outbound connections) */
    loopyPeerConfig *peerConfigs;
    size_t peerConfigCount;

    /* Raft feature configuration (for kraft integration) */
    bool preVoteEnabled;

    /* Callbacks */
    loopyPlatformCallback *callback;
    void *userData;

    /* Statistics */
    loopyPlatformStats stats;

    /* Run state */
    bool stopRequested;
};

/* ============================================================================
 * Forward Declarations
 * ============================================================================
 */

static void transportCallback(loopyTransport *transport,
                              loopyTransportEvent event, loopyConn *conn,
                              loopyTransportConnType connType, const void *data,
                              size_t len, void *userData);

static void timerCallback(loopyTimerMgr *mgr, loopyTimerType type,
                          void *userData);

static void sessionCallback(loopySession *session, loopySessionEvent event,
                            const void *data, size_t len, void *userData);

static loopySession *duplicateCheck(const loopySession *session,
                                    const loopyNodeId *peerId, void *userData);

static void clusterCallback(loopyCluster *cluster, loopyClusterEvent event,
                            const loopyMember *member, void *userData);

static size_t clusterSendHandler(loopyCluster *cluster, const void *data,
                                 size_t len, void *userData);

static void handleClusterMessage(loopyPlatform *platform, loopySession *session,
                                 const void *data, size_t len);

static SessionEntry *addSession(loopyPlatform *platform, loopySession *session,
                                bool inbound, uint64_t knownNodeId);
static void retireSession(loopyPlatform *platform, SessionEntry *entry);
static void retireEverySession(loopyPlatform *platform);
static SessionEntry *findSessionByNodeId(loopyPlatform *platform,
                                         uint64_t nodeId);
static SessionEntry *findSessionBySession(loopyPlatform *platform,
                                          loopySession *session);

static uint64_t generateRunId(void);

/* ============================================================================
 * Configuration
 * ============================================================================
 */

void loopyPlatformConfigInit(loopyPlatformConfig *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->clusterId = 1; /* Default cluster ID */
    cfg->listenAddr = "0.0.0.0";
    loopyTimerConfigInit(&cfg->timerConfig);
    loopyTransportConfigInit(&cfg->transportConfig);
    loopyClusterConfigInit(&cfg->clusterConfig);
    cfg->enableCluster = false; /* Disabled by default */
    cfg->preVoteEnabled = true; /* Enable PreVote by default (Raft paper 9.6) */
}

bool loopyPlatformConfigAddPeer(loopyPlatformConfig *cfg, uint64_t nodeId,
                                const char *addr, int port) {
    if (!cfg || !addr || port <= 0) {
        return false;
    }

    /* Grow array */
    size_t newCount = cfg->peerCount + 1;
    loopyPeerConfig *newPeers =
        zrealloc(cfg->peers, newCount * sizeof(loopyPeerConfig));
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

void loopyPlatformConfigCleanup(loopyPlatformConfig *cfg) {
    if (!cfg) {
        return;
    }
    zfree(cfg->peers);
    cfg->peers = NULL;
    cfg->peerCount = 0;
}

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

loopyPlatform *loopyPlatformCreate(const loopyPlatformConfig *cfg) {
    if (!cfg || cfg->nodeId == 0 || cfg->listenPort <= 0) {
        return NULL;
    }

    loopyPlatform *platform = zcalloc(1, sizeof(*platform));
    if (!platform) {
        return NULL;
    }

    platform->state = LOOPY_PLATFORM_CREATED;

    /* Set up local identity */
    platform->localId.nodeId = cfg->nodeId;
    platform->localId.clusterId = cfg->clusterId;
    platform->localId.runId = generateRunId();
    platform->localId.port = cfg->listenPort;
    if (cfg->listenAddr) {
        strncpy(platform->localId.addr, cfg->listenAddr,
                sizeof(platform->localId.addr) - 1);
    }

    /* Store callbacks */
    platform->callback = cfg->callback;
    platform->userData = cfg->userData;

    /* Store feature flags for kraft integration */
    platform->preVoteEnabled = cfg->preVoteEnabled;

    /* Copy peer configuration */
    if (cfg->peerCount > 0 && cfg->peers) {
        platform->peerConfigs =
            zmalloc(cfg->peerCount * sizeof(loopyPeerConfig));
        if (!platform->peerConfigs) {
            zfree(platform);
            return NULL;
        }
        memcpy(platform->peerConfigs, cfg->peers,
               cfg->peerCount * sizeof(loopyPeerConfig));
        platform->peerConfigCount = cfg->peerCount;
    }

    /* Create event loop (1024 max file descriptors) */
    fprintf(stderr, "[PLATFORM] Creating event loop...\n");
    platform->loop = loopyNew(1024);
    if (!platform->loop) {
        fprintf(stderr, "[PLATFORM] ERROR: loopyNew failed\n");
        zfree(platform->peerConfigs);
        zfree(platform);
        return NULL;
    }
    fprintf(stderr, "[PLATFORM] Event loop created\n");

    /* Create timer manager */
    platform->timerMgr = loopyTimerMgrCreate(platform->loop, timerCallback,
                                             platform, &cfg->timerConfig);
    if (!platform->timerMgr) {
        loopyDelete(platform->loop);
        zfree(platform->peerConfigs);
        zfree(platform);
        return NULL;
    }

    /* Create transport */
    loopyTransportConfig transportCfg = cfg->transportConfig;
    transportCfg.port = cfg->listenPort;
    if (cfg->listenAddr) {
        transportCfg.bindAddr = cfg->listenAddr;
    }

    fprintf(stderr, "[PLATFORM] Creating transport on port %d...\n",
            transportCfg.port);
    platform->transport = loopyTransportCreate(
        platform->loop, transportCallback, platform, &transportCfg);
    if (!platform->transport) {
        fprintf(
            stderr,
            "[PLATFORM] ERROR: loopyTransportCreate failed (port %d in use?)\n",
            transportCfg.port);
        loopyTimerMgrDestroy(platform->timerMgr);
        loopyDelete(platform->loop);
        zfree(platform->peerConfigs);
        zfree(platform);
        return NULL;
    }
    fprintf(stderr, "[PLATFORM] Transport created\n");

    /* Create cluster manager if enabled */
    if (cfg->enableCluster) {
        loopyClusterConfig clusterCfg = cfg->clusterConfig;
        clusterCfg.localNodeId = cfg->nodeId;
        clusterCfg.clusterId = cfg->clusterId;
        clusterCfg.localPort = cfg->listenPort;
        if (cfg->listenAddr) {
            strncpy(clusterCfg.localAddr, cfg->listenAddr,
                    sizeof(clusterCfg.localAddr) - 1);
        }
        clusterCfg.callback = clusterCallback;
        clusterCfg.sendHandler = clusterSendHandler;
        clusterCfg.userData = platform;

        platform->cluster = loopyClusterCreate(&clusterCfg);
        if (!platform->cluster) {
            loopyTransportDestroy(platform->transport);
            loopyTimerMgrDestroy(platform->timerMgr);
            loopyDelete(platform->loop);
            zfree(platform->peerConfigs);
            zfree(platform);
            return NULL;
        }
    }

    return platform;
}

int loopyPlatformRun(loopyPlatform *platform) {
    if (!platform) {
        return -1;
    }

    if (platform->state != LOOPY_PLATFORM_CREATED) {
        return -1; /* Can only run from CREATED state */
    }

    platform->state = LOOPY_PLATFORM_STARTING;

    /* Start transport (begin accepting connections) */
    if (!loopyTransportStart(platform->transport)) {
        platform->state = LOOPY_PLATFORM_STOPPED;
        return -1;
    }

    /* Start cluster manager if enabled */
    if (platform->cluster) {
        loopyClusterStart(platform->cluster, platform->loop);
    }

    /* Connect to configured peers */
    for (size_t i = 0; i < platform->peerConfigCount; i++) {
        loopyPeerConfig *peer = &platform->peerConfigs[i];
        /* Don't connect to ourselves */
        if (peer->nodeId != platform->localId.nodeId) {
            loopyPlatformConnectPeer(platform, peer->nodeId, peer->addr,
                                     peer->port);
        }
    }

    platform->state = LOOPY_PLATFORM_RUNNING;
    platform->stopRequested = false;

    /* Notify startup */
    if (platform->callback) {
        platform->callback(platform, LOOPY_PLATFORM_EVENT_STARTED, NULL, NULL,
                           0, platform->userData);
    }

    /* Run event loop (blocks until loopyStop is called) */
    loopyMain(platform->loop);

    /* Shutdown sequence */
    platform->state = LOOPY_PLATFORM_STOPPING;

    /* Stop cluster manager */
    if (platform->cluster) {
        loopyClusterStop(platform->cluster);
    }

    /* Every session left is retired through the one funnel */
    retireEverySession(platform);

    /* Then the transport stops: it accepts nothing more and ends every
     * conn it still holds, a dial a PEER_LEFT handler made during the
     * retire included (INV-STOP-LEAVES-NO-CONN).  Retiring first admits
     * nothing: an accept is a loop delivery and the loop has returned. */
    loopyTransportStop(platform->transport);

    platform->state = LOOPY_PLATFORM_STOPPED;

    /* Notify shutdown */
    if (platform->callback) {
        platform->callback(platform, LOOPY_PLATFORM_EVENT_STOPPED, NULL, NULL,
                           0, platform->userData);
    }

    return 0;
}

void loopyPlatformStop(loopyPlatform *platform) {
    if (!platform) {
        return;
    }
    platform->stopRequested = true;
    loopyStop(platform->loop);
}

void loopyPlatformDestroy(loopyPlatform *platform) {
    if (!platform) {
        return;
    }

    /* Ensure stopped */
    if (platform->state == LOOPY_PLATFORM_RUNNING) {
        loopyPlatformStop(platform);
    }

    /* A platform whose run never shut down (its loop driven by the
     * embedder, or never run) still holds live sessions: they are retired
     * through the one funnel while the loop and the transport they close
     * on still exist. */
    retireEverySession(platform);

    /* Destroy subsystems in reverse order */
    if (platform->cluster) {
        loopyClusterDestroy(platform->cluster);
    }
    loopyTransportDestroy(platform->transport);
    loopyTimerMgrDestroy(platform->timerMgr);
    loopyDelete(platform->loop);

    /* Free peer configs */
    zfree(platform->peerConfigs);

    zfree(platform);
}

/* ============================================================================
 * Connection Management
 * ============================================================================
 */

bool loopyPlatformConnectPeer(loopyPlatform *platform, uint64_t nodeId,
                              const char *addr, int port) {
    if (!platform || !addr || port <= 0) {
        return false;
    }

    /* Use peer's nodeId as the loopyPeerId for transport */
    return loopyTransportConnect(platform->transport, nodeId, addr, port);
}

void loopyPlatformDisconnectPeer(loopyPlatform *platform, uint64_t nodeId) {
    if (!platform) {
        return;
    }

    /* Every session naming the node is retired through the one funnel
     * (two dials to a node can both be live); the funnel unlinks each
     * entry before it reports, so the loop ends. */
    SessionEntry *entry;
    while ((entry = findSessionByNodeId(platform, nodeId))) {
        retireSession(platform, entry);
    }

    loopyTransportDisconnect(platform->transport, nodeId);
}

loopySession *loopyPlatformGetPeerSession(loopyPlatform *platform,
                                          uint64_t nodeId) {
    if (!platform) {
        return NULL;
    }

    /* The verified session, never another entry naming the node: an
     * outbound entry names its node from creation, so a dial still in its
     * handshake, or rejected as a duplicate, also matches the node. */
    for (SessionEntry *entry = platform->sessions; entry; entry = entry->next) {
        if (entry->verified && entry->nodeId == nodeId) {
            return entry->session;
        }
    }
    return NULL;
}

bool loopyPlatformSendToPeer(loopyPlatform *platform, uint64_t nodeId,
                             const void *data, size_t len) {
    if (!platform || !data || len == 0) {
        return false;
    }

    loopySession *session = loopyPlatformGetPeerSession(platform, nodeId);
    if (!session) {
        return false;
    }

    if (loopySessionSend(session, data, len)) {
        platform->stats.messagesSent++;
        return true;
    }
    return false;
}

size_t loopyPlatformBroadcast(loopyPlatform *platform, const void *data,
                              size_t len) {
    if (!platform || !data || len == 0) {
        return 0;
    }

    size_t sent = 0;
    SessionEntry *entry = platform->sessions;
    while (entry) {
        if (entry->verified && entry->session) {
            if (loopySessionSend(entry->session, data, len)) {
                sent++;
                platform->stats.messagesSent++;
            }
        }
        entry = entry->next;
    }
    return sent;
}

/* ============================================================================
 * Timer Control
 * ============================================================================
 */

void loopyPlatformStartElectionTimer(loopyPlatform *platform) {
    if (!platform || !platform->timerMgr) {
        return;
    }
    loopyTimerStartElection(platform->timerMgr);
}

void loopyPlatformStopElectionTimer(loopyPlatform *platform) {
    if (!platform || !platform->timerMgr) {
        return;
    }
    loopyTimerStopElection(platform->timerMgr);
}

void loopyPlatformResetElectionTimer(loopyPlatform *platform) {
    if (!platform || !platform->timerMgr) {
        return;
    }
    /* Stop and restart to get new random timeout */
    loopyTimerStopElection(platform->timerMgr);
    loopyTimerStartElection(platform->timerMgr);
}

void loopyPlatformStartHeartbeatTimer(loopyPlatform *platform) {
    if (!platform || !platform->timerMgr) {
        return;
    }
    loopyTimerStartHeartbeat(platform->timerMgr);
}

void loopyPlatformStopHeartbeatTimer(loopyPlatform *platform) {
    if (!platform || !platform->timerMgr) {
        return;
    }
    loopyTimerStopHeartbeat(platform->timerMgr);
}

/* ============================================================================
 * Properties
 * ============================================================================
 */

loopyPlatformState loopyPlatformGetState(const loopyPlatform *platform) {
    if (!platform) {
        return LOOPY_PLATFORM_STOPPED;
    }
    return platform->state;
}

const char *loopyPlatformStateName(loopyPlatformState state) {
    switch (state) {
    case LOOPY_PLATFORM_CREATED:
        return "CREATED";
    case LOOPY_PLATFORM_STARTING:
        return "STARTING";
    case LOOPY_PLATFORM_RUNNING:
        return "RUNNING";
    case LOOPY_PLATFORM_STOPPING:
        return "STOPPING";
    case LOOPY_PLATFORM_STOPPED:
        return "STOPPED";
    default:
        return "UNKNOWN";
    }
}

loopyLoop *loopyPlatformGetLoop(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return platform->loop;
}

loopyTimerMgr *loopyPlatformGetTimerMgr(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return platform->timerMgr;
}

loopyTransport *loopyPlatformGetTransport(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return platform->transport;
}

loopyCluster *loopyPlatformGetCluster(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return platform->cluster;
}

const loopyNodeId *loopyPlatformGetLocalId(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return &platform->localId;
}

void *loopyPlatformGetUserData(const loopyPlatform *platform) {
    if (!platform) {
        return NULL;
    }
    return platform->userData;
}

void loopyPlatformSetUserData(loopyPlatform *platform, void *userData) {
    if (!platform) {
        return;
    }
    platform->userData = userData;
}

size_t loopyPlatformGetPeerCount(const loopyPlatform *platform) {
    if (!platform) {
        return 0;
    }
    return platform->verifiedCount;
}

bool loopyPlatformIsPreVoteEnabled(const loopyPlatform *platform) {
    if (!platform) {
        return false;
    }
    return platform->preVoteEnabled;
}

void loopyPlatformGetStats(const loopyPlatform *platform,
                           loopyPlatformStats *stats) {
    if (!stats) {
        return;
    }

    if (!platform) {
        memset(stats, 0, sizeof(*stats));
        return;
    }

    *stats = platform->stats;
}

/* ============================================================================
 * Session Iteration
 * ============================================================================
 */

void loopyPlatformForEachSession(loopyPlatform *platform,
                                 loopyPlatformSessionIter *iter,
                                 void *userData) {
    if (!platform || !iter) {
        return;
    }

    SessionEntry *entry = platform->sessions;
    while (entry) {
        if (entry->verified && entry->session) {
            if (!iter(platform, entry->session, userData)) {
                break;
            }
        }
        entry = entry->next;
    }
}

/* ============================================================================
 * Internal: Transport Callback
 * ============================================================================
 */

static void transportCallback(loopyTransport *transport,
                              loopyTransportEvent event, loopyConn *conn,
                              loopyTransportConnType connType, const void *data,
                              size_t len, void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;
    (void)transport;
    (void)data;
    (void)len;

    switch (event) {
    case LOOPY_TRANSPORT_NEW_CONNECTION:
    case LOOPY_TRANSPORT_CONNECTED: {
        /* New connection - create session */
        bool inbound = (connType == LOOPY_CONN_INBOUND);

        /* The session takes the conn: the transport hands it over and
         * never names it again, so the session is its one owner. An
         * outbound conn's peer id is the node it was dialed as, so its
         * entry names the node from creation; an inbound entry names none
         * until the peer's HELLO is verified. */
        const uint64_t knownNodeId =
            loopyTransportRelease(platform->transport, conn);

        loopySessionConfig sessionCfg;
        loopySessionConfigInit(&sessionCfg);
        sessionCfg.localId = platform->localId;

        loopySession *session = loopySessionCreate(
            conn, inbound, sessionCallback, platform, &sessionCfg);
        if (!session) {
            loopyConnClose(conn);
            break;
        }

        /* Set duplicate check */
        loopySessionSetDuplicateCheck(session, duplicateCheck, platform);

        SessionEntry *entry =
            addSession(platform, session, inbound, knownNodeId);
        if (!entry) {
            loopySessionClose(session);
            break;
        }

        /* Start handshake */
        loopySessionStartHandshake(session);

        if (inbound) {
            platform->stats.peersConnected++;
        }
        break;
    }

    case LOOPY_TRANSPORT_DATA:
        /* This shouldn't happen - session handles data */
        break;

    case LOOPY_TRANSPORT_DISCONNECTED:
    case LOOPY_TRANSPORT_RECONNECTING:
        /* Connection lost - session callback will handle */
        break;
    }
}

/* ============================================================================
 * Internal: Timer Callback
 * ============================================================================
 */

static void timerCallback(loopyTimerMgr *mgr, loopyTimerType type,
                          void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;
    (void)mgr;

    switch (type) {
    case LOOPY_TIMER_ELECTION:
        platform->stats.electionTimeouts++;
        break;
    case LOOPY_TIMER_HEARTBEAT:
        platform->stats.heartbeatsSent++;
        break;
    default:
        break;
    }

    if (platform->callback) {
        platform->callback(platform, LOOPY_PLATFORM_EVENT_TIMER, NULL, &type,
                           sizeof(type), platform->userData);
    }
}

/* ============================================================================
 * Internal: Session Callback
 * ============================================================================
 */

static void sessionCallback(loopySession *session, loopySessionEvent event,
                            const void *data, size_t len, void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;

    SessionEntry *entry = findSessionBySession(platform, session);

    switch (event) {
    case LOOPY_SESSION_EVENT_CONNECTED:
        /* TCP connected - handshake will start */
        break;

    case LOOPY_SESSION_EVENT_VERIFIED: {
        /* Handshake completed - peer verified */
        if (entry) {
            entry->verified = true;
            platform->verifiedCount++;

            /* Update nodeId from peer identity */
            const loopyNodeId *peerId = loopySessionGetPeerId(session);
            if (peerId) {
                entry->nodeId = peerId->nodeId;
            }
        }

        if (platform->callback) {
            platform->callback(platform, LOOPY_PLATFORM_EVENT_PEER_JOINED,
                               session, NULL, 0, platform->userData);
        }
        break;
    }

    case LOOPY_SESSION_EVENT_REJECTED:
        /* Handshake rejected - will be followed by DISCONNECTED */
        break;

    case LOOPY_SESSION_EVENT_MESSAGE:
        /* RPC message received */
        platform->stats.messagesReceived++;

        /* Check if this is a cluster protocol message */
        if (platform->cluster && loopyClusterIsClusterMessage(data, len)) {
            handleClusterMessage(platform, session, data, len);
        } else if (platform->callback) {
            platform->callback(platform, LOOPY_PLATFORM_EVENT_MESSAGE, session,
                               data, len, platform->userData);
        }
        break;

    case LOOPY_SESSION_EVENT_DISCONNECTED:
    case LOOPY_SESSION_EVENT_ERROR:
        /* The connection ended: the session already let go of it, and
         * nothing in its delivery touches it after this returns. */
        if (entry) {
            retireSession(platform, entry);
        }
        break;
    }
}

/* ============================================================================
 * Internal: Duplicate Check
 * ============================================================================
 */

/* The other live session to `peerId`'s node, verified or still in its
 * handshake: the session layer keeps the connection the lower identity
 * dialed and rejects the other (INV-A-MUTUAL-DIAL-KEEPS-THE-LOWER-
 * IDENTITYS-DIAL). */
static loopySession *duplicateCheck(const loopySession *session,
                                    const loopyNodeId *peerId, void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;
    for (SessionEntry *entry = platform->sessions; entry; entry = entry->next) {
        if (!entry->session || entry->session == session) {
            continue;
        }
        const loopySessionState state = loopySessionGetState(entry->session);
        if (state == LOOPY_SESSION_CLOSED ||
            state == LOOPY_SESSION_GOAWAY_SENT) {
            continue;
        }
        const loopyNodeId *existingPeerId =
            loopySessionGetPeerId(entry->session);
        if (existingPeerId && existingPeerId->runId == peerId->runId) {
            return entry->session;
        }
    }
    return NULL;
}

/* ============================================================================
 * Internal: Session Management
 * ============================================================================
 */

static SessionEntry *addSession(loopyPlatform *platform, loopySession *session,
                                bool inbound, uint64_t knownNodeId) {
    SessionEntry *entry = zcalloc(1, sizeof(*entry));
    if (!entry) {
        return NULL;
    }

    entry->session = session;
    entry->inbound = inbound;
    entry->verified = false;

    /* For outbound connections, nodeId is known upfront from
     * loopyTransportConnect. For inbound, it will be set later from the HELLO
     * handshake. */
    entry->nodeId = knownNodeId;

    /* Add to front of list */
    entry->next = platform->sessions;
    platform->sessions = entry;
    platform->sessionCount++;

    return entry;
}

/* INV-SESSION-RETIRED-ONCE: a session is freed exactly once, by
 * loopySessionClose, in the same act that unlinks the one entry naming it;
 * after it no entry and no conn names the session (loopySessionClose
 * detaches the session from its conn first). Every removal of a live
 * session runs through here, so a session is retired by exactly one path:
 * the close event, the peer disconnect, and the run's shutdown and the
 * destroy (both through retireEverySession, below). It is the session
 * layer's form of the client API's INV-CONNECTION-FREED-ONCE
 * (loopyClientAPI.c), which this funnel leaves untouched: one actor frees,
 * once, after the last reference is gone.
 *
 * The entry is unlinked before anything is reported, so a PEER_LEFT
 * handler that calls back into the platform finds no entry for this
 * session and the funnel cannot run twice on it; the handler sees the
 * session live, and the session is freed when the handler returns. */
static void retireSession(loopyPlatform *platform, SessionEntry *entry) {
    SessionEntry **ptr = &platform->sessions;
    while (*ptr && *ptr != entry) {
        ptr = &(*ptr)->next;
    }
    if (!*ptr) {
        return; /* not linked: already retired */
    }
    *ptr = entry->next;
    platform->sessionCount--;

    if (entry->verified) {
        platform->verifiedCount--;
        platform->stats.peersDisconnected++;
        if (platform->callback) {
            platform->callback(platform, LOOPY_PLATFORM_EVENT_PEER_LEFT,
                               entry->session, NULL, 0, platform->userData);
        }
    }

    loopySessionClose(entry->session);
    zfree(entry);
}

/* The run's shutdown and the destroy end every session left through the
 * funnel: each verified one is reported PEER_LEFT, live, and the counts
 * fall to zero by the funnel's own accounting.  The head is re-read after
 * each retire, since a PEER_LEFT handler may itself end sessions (a peer
 * disconnect) or add one (a dial that connects at once); an added session
 * is not verified, so its retire reports nothing and the drain ends. */
static void retireEverySession(loopyPlatform *platform) {
    while (platform->sessions) {
        retireSession(platform, platform->sessions);
    }
}

static SessionEntry *findSessionByNodeId(loopyPlatform *platform,
                                         uint64_t nodeId) {
    SessionEntry *entry = platform->sessions;
    while (entry) {
        if (entry->nodeId == nodeId) {
            return entry;
        }
        entry = entry->next;
    }
    return NULL;
}

static SessionEntry *findSessionBySession(loopyPlatform *platform,
                                          loopySession *session) {
    SessionEntry *entry = platform->sessions;
    while (entry) {
        if (entry->session == session) {
            return entry;
        }
        entry = entry->next;
    }
    return NULL;
}

/* ============================================================================
 * Internal: Helpers
 * ============================================================================
 */

static uint64_t generateRunId(void) {
    /* Generate a unique run ID based on time and randomness */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    uint64_t runId = (uint64_t)ts.tv_sec << 32;
    runId |= (uint64_t)ts.tv_nsec & 0xFFFFFFFF;
    runId ^= dkRandom64();

    return runId;
}

/* ============================================================================
 * Internal: Cluster Message Handling
 * ============================================================================
 */

static void handleClusterMessage(loopyPlatform *platform, loopySession *session,
                                 const void *data, size_t len) {
    if (!platform->cluster) {
        return;
    }

    int msgType = loopyClusterGetMessageType(data, len);

    switch (msgType) {
    case LOOPY_CLUSTER_MSG_GOSSIP:
        loopyClusterProcessGossip(platform->cluster, data, len);
        break;

    case LOOPY_CLUSTER_MSG_JOIN_REQUEST: {
        /* Process join request and send response */
        void *response = NULL;
        size_t responseLen = 0;

        if (loopyClusterProcessJoinRequest(platform->cluster, data, len,
                                           &response, &responseLen)) {
            /* Send response back through the session */
            if (session && response && responseLen > 0) {
                loopySessionSend(session, response, responseLen);
            }
            free(response);
        }
        break;
    }

    case LOOPY_CLUSTER_MSG_JOIN_RESPONSE:
        loopyClusterProcessJoinResponse(platform->cluster, data, len);
        break;

    case LOOPY_CLUSTER_MSG_CONFIG_CHANGE:
        /* TODO: Handle config change notification */
        break;

    default:
        /* Unknown cluster message type */
        break;
    }
}

/* ============================================================================
 * Internal: Cluster Send Handler
 * ============================================================================
 */

static size_t clusterSendHandler(loopyCluster *cluster, const void *data,
                                 size_t len, void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;
    (void)cluster;

    /* Broadcast to all verified peers */
    return loopyPlatformBroadcast(platform, data, len);
}

/* ============================================================================
 * Internal: Cluster Callback
 * ============================================================================
 */

static void clusterCallback(loopyCluster *cluster, loopyClusterEvent event,
                            const loopyMember *member, void *userData) {
    loopyPlatform *platform = (loopyPlatform *)userData;
    (void)cluster;

    switch (event) {
    case LOOPY_CLUSTER_EVENT_JOINED:
        /* Successfully joined cluster.
         * Members will be connected via MEMBER_ADDED events or gossip. */
        break;

    case LOOPY_CLUSTER_EVENT_BOOTSTRAPPED:
        /* Successfully bootstrapped - we're the first node */
        break;

    case LOOPY_CLUSTER_EVENT_MEMBER_ADDED:
        /* New member added - connect to them */
        if (member && member->nodeId != platform->localId.nodeId) {
            /* Connect to the new member */
            loopyPlatformConnectPeer(platform, member->nodeId, member->addr,
                                     member->port);
        }
        break;

    case LOOPY_CLUSTER_EVENT_MEMBER_REMOVED:
        /* Member removed - disconnect */
        if (member && member->nodeId != platform->localId.nodeId) {
            loopyPlatformDisconnectPeer(platform, member->nodeId);
        }
        break;

    case LOOPY_CLUSTER_EVENT_MEMBER_UPDATED:
        /* Member info changed */
        break;

    case LOOPY_CLUSTER_EVENT_CONFIG_STABLE:
        /* Configuration change completed */
        break;

    case LOOPY_CLUSTER_EVENT_JOIN_FAILED:
        /* Join request was rejected */
        /* TODO: Could retry with different seed or give up */
        break;

    case LOOPY_CLUSTER_EVENT_GOSSIP_RECEIVED:
        /* Processed gossip - may have learned about new members */
        break;
    }
}

/* ============================================================================
 * Cluster Operations
 * ============================================================================
 */

bool loopyPlatformBootstrap(loopyPlatform *platform) {
    if (!platform || !platform->cluster) {
        return false;
    }
    return loopyClusterBootstrap(platform->cluster);
}

bool loopyPlatformJoinCluster(loopyPlatform *platform, const char *seedAddr,
                              int seedPort) {
    if (!platform || !platform->cluster || !seedAddr || seedPort <= 0) {
        return false;
    }

    /* Initiate join in cluster manager */
    if (!loopyClusterJoin(platform->cluster, seedAddr, seedPort)) {
        return false;
    }

    /* Connect to seed node */
    /* The seed node ID is unknown until we connect, use 0 for now */
    return loopyPlatformConnectPeer(platform, 0, seedAddr, seedPort);
}
