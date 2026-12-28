/* loopyServer - High-level Raft server API
 *
 * Provides a simple, high-level API for building Raft-based servers.
 * Wraps loopyPlatform and kraft to provide:
 *   - Simple server creation with sensible defaults
 *   - State machine interface for application logic
 *   - Lifecycle callbacks (onBecomeLeader, etc.)
 *   - Command submission and read queries
 *
 * This is part of loopy-demo, a consumer of kraft (not part of kraft itself).
 *
 * Minimal Example (3-node cluster):
 *
 *   loopyServerConfig cfg;
 *   loopyServerConfigInit(&cfg);
 *   cfg.nodeId = 1;
 *   cfg.listenAddr = "127.0.0.1";
 *   cfg.listenPort = 5001;
 *   loopyServerConfigAddPeer(&cfg, 2, "127.0.0.1", 5002);
 *   loopyServerConfigAddPeer(&cfg, 3, "127.0.0.1", 5003);
 *
 *   loopyServer *srv = loopyServerCreate(&cfg);
 *   loopyServerSetStateMachine(srv, &myStateMachine);
 *   loopyServerRun(srv);  // Blocks until shutdown
 *   loopyServerDestroy(srv);
 *
 * Single-Node Example:
 *
 *   loopyServer *srv = loopyServerCreateSingle(1, "127.0.0.1", 5001);
 *   loopyServerRun(srv);
 *   loopyServerDestroy(srv);
 *
 * THE ONE POST-KRAFT FUNNEL.  Every kraft call this server makes (each
 * received frame, each timer, each submit, each read) is followed by one
 * funnel run.  kraft's own hooks (apply, the forwarded-read reply) only
 * RECORD; the funnel is where every outcome is answered, so no caller's
 * callback ever runs inside a kraft call.  A pass of the funnel refreshes
 * the cached role, answers the pending writes, drives the pending reads
 * and resumes the embedder's runnable work (loopyServerSetResumeCallback);
 * it repeats while a pass answered or moved anything.  It is not
 * re-entrant: a funnel call made from inside a pass returns at once and
 * the running pass picks up what that call produced.
 */

#ifndef LOOPY_SERVER_H
#define LOOPY_SERVER_H

#include "loopyPlatform.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Forward declarations */
struct kraftState;

/* ============================================================================
 * Types
 * ============================================================================
 */

/**
 * Server handle.
 */
typedef struct loopyServer loopyServer;

/**
 * Server role in the Raft cluster.
 */
typedef enum loopyServerRole {
    LOOPY_SERVER_ROLE_FOLLOWER,
    LOOPY_SERVER_ROLE_CANDIDATE,
    LOOPY_SERVER_ROLE_LEADER
} loopyServerRole;

/**
 * State machine interface.
 *
 * Implement this interface to provide application-specific logic.
 * The state machine applies committed log entries to produce results.
 */
typedef struct loopyStateMachine {
    /**
     * Apply a committed command.
     *
     * Called when a log entry is committed and should be applied to
     * the application state. Must be deterministic - same input must
     * produce same output on all nodes.
     *
     * @param sm       State machine context
     * @param index    Log index of the command
     * @param data     Command data
     * @param len      Command length
     * @param result   OUT: Optional result data (server will copy)
     * @param resultLen OUT: Result length
     * @return true on success
     */
    bool (*apply)(struct loopyStateMachine *sm, uint64_t index,
                  const void *data, size_t len, void **result,
                  size_t *resultLen);

    /**
     * Create a snapshot of current state.
     *
     * Called periodically to compact the log.
     *
     * @param sm       State machine context
     * @param data     OUT: Snapshot data (callee allocates, caller frees)
     * @param len      OUT: Snapshot length
     * @param lastIndex OUT: Last applied index included in snapshot
     * @param lastTerm OUT: Term of last applied entry
     * @return true on success
     */
    bool (*snapshot)(struct loopyStateMachine *sm, void **data, size_t *len,
                     uint64_t *lastIndex, uint64_t *lastTerm);

    /**
     * Restore state from a snapshot.
     *
     * Called when receiving a snapshot from the leader.
     *
     * @param sm       State machine context
     * @param data     Snapshot data
     * @param len      Snapshot length
     * @param lastIndex Last applied index in snapshot
     * @param lastTerm Term of last applied entry
     * @return true on success
     */
    bool (*restore)(struct loopyStateMachine *sm, const void *data, size_t len,
                    uint64_t lastIndex, uint64_t lastTerm);

    /**
     * User context.
     */
    void *userData;
} loopyStateMachine;

/**
 * Server event types for lifecycle callbacks.
 */
typedef enum loopyServerEvent {
    LOOPY_SERVER_EVENT_STARTED,      /* Server started */
    LOOPY_SERVER_EVENT_STOPPED,      /* Server stopped */
    LOOPY_SERVER_EVENT_ROLE_CHANGED, /* Role changed (follower/candidate/leader)
                                      */
    LOOPY_SERVER_EVENT_LEADER_CHANGED, /* New leader elected */
    LOOPY_SERVER_EVENT_PEER_ADDED,     /* Peer joined cluster */
    LOOPY_SERVER_EVENT_PEER_REMOVED,   /* Peer left cluster */
    LOOPY_SERVER_EVENT_COMMAND_APPLIED /* Command was applied */
} loopyServerEvent;

/**
 * Server event callback.
 *
 * @param server   Server handle
 * @param event    Event type
 * @param data     Event-specific data (role, leader ID, etc.)
 * @param userData User context
 */
typedef void loopyServerCallback(loopyServer *server, loopyServerEvent event,
                                 const void *data, void *userData);

/**
 * Server configuration.
 */
typedef struct loopyServerConfig {
    /* Node identity */
    uint64_t nodeId;    /* Our node ID (required, must be > 0) */
    uint64_t clusterId; /* Cluster ID (default: 1) */

    /* Networking */
    const char *listenAddr; /* Address to bind (default: "0.0.0.0") */
    int listenPort;         /* Port to listen on (required) */

    /* Cluster peers (for static membership) */
    loopyPeerConfig *peers; /* Array of peer configs */
    size_t peerCount;       /* Number of peers */

    /* Raft timing (milliseconds) */
    uint32_t electionTimeoutMinMs; /* Min election timeout (default: 150) */
    uint32_t electionTimeoutMaxMs; /* Max election timeout (default: 300) */
    uint32_t heartbeatIntervalMs;  /* Heartbeat interval (default: 50) */

    /* Features */
    bool preVoteEnabled; /* Enable PreVote (default: true) */

    /* Callbacks */
    loopyServerCallback *callback;
    void *userData;
} loopyServerConfig;

/* ============================================================================
 * Configuration
 * ============================================================================
 */

/**
 * Initialize config with defaults.
 */
void loopyServerConfigInit(loopyServerConfig *cfg);

/**
 * Add a peer to the configuration.
 *
 * @param cfg    Configuration
 * @param nodeId Peer's node ID
 * @param addr   Peer's address
 * @param port   Peer's port
 * @return true if added
 */
bool loopyServerConfigAddPeer(loopyServerConfig *cfg, uint64_t nodeId,
                              const char *addr, int port);

/**
 * Free peer array in configuration.
 */
void loopyServerConfigCleanup(loopyServerConfig *cfg);

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

/**
 * Create a server.
 *
 * Creates server with the specified configuration.
 * Server is not started until loopyServerRun() is called.
 *
 * @param cfg Configuration (required)
 * @return Server handle, or NULL on error
 */
loopyServer *loopyServerCreate(const loopyServerConfig *cfg);

/**
 * Create a single-node server.
 *
 * Convenience function for development/testing.  The node is its own
 * sole voter, so it elects itself on its first election timeout; until
 * then it is a follower, as kraft reports.
 *
 * @param nodeId     Node ID
 * @param listenAddr Address to bind
 * @param listenPort Port to listen on
 * @return Server handle, or NULL on error
 */
loopyServer *loopyServerCreateSingle(uint64_t nodeId, const char *listenAddr,
                                     int listenPort);

/**
 * Set the state machine.
 *
 * Must be called before loopyServerRun().
 *
 * @param server Server handle
 * @param sm     State machine interface
 */
void loopyServerSetStateMachine(loopyServer *server, loopyStateMachine *sm);

/**
 * Run the server.
 *
 * Starts the server and blocks until shutdown.
 * Call loopyServerStop() from a callback to initiate shutdown.
 *
 * @param server Server handle
 * @return 0 on success, -1 on error
 */
int loopyServerRun(loopyServer *server);

/**
 * Stop the server.
 *
 * Initiates graceful shutdown. Safe to call from callbacks.
 *
 * @param server Server handle
 */
void loopyServerStop(loopyServer *server);

/**
 * Destroy the server.
 *
 * Frees all resources.
 *
 * @param server Server handle (may be NULL)
 */
void loopyServerDestroy(loopyServer *server);

/* ============================================================================
 * Command Submission
 * ============================================================================
 */

/**
 * What became of a submitted command.  A write completes by (index, term):
 * its entry is the one that applied at its index only when the applied
 * entry carries the term it was appended under.
 */
typedef enum loopyCommandOutcome {
    /* Committed and applied; the state machine accepted it. */
    LOOPY_COMMAND_APPLIED,
    /* Committed and applied; the state machine refused it. */
    LOOPY_COMMAND_APPLY_FAILED,
    /* Another leader's entry committed at this command's index, so this
     * command's entry was replaced and did not apply. */
    LOOPY_COMMAND_NOT_COMMITTED,
    /* This node stopped leading the term the command was appended in
     * before the command committed: the entry may still commit under the
     * next leader, or be replaced, and nothing here can tell which. */
    LOOPY_COMMAND_UNKNOWN
} loopyCommandOutcome;

/**
 * Command result callback.
 *
 * Fires exactly once per accepted command, from the funnel, never inside a
 * kraft call.  `result` (the state machine's, may be NULL) is valid only
 * for LOOPY_COMMAND_APPLIED and only during the call.
 *
 * @param server    Server handle
 * @param index     Log index of the command
 * @param outcome   What became of it
 * @param result    Result from state machine (may be NULL)
 * @param resultLen Result length
 * @param userData  User context from submit call
 */
typedef void loopyCommandCallback(loopyServer *server, uint64_t index,
                                  loopyCommandOutcome outcome,
                                  const void *result, size_t resultLen,
                                  void *userData);

/**
 * Submit a command to the cluster.
 *
 * The command is appended in this leader's term and replicated; `cb`
 * fires once with its outcome.  A refused submit returns 0 and calls no
 * callback, so the caller answers it once: refused because this node does
 * not lead (loopyServerIsLeader false; route to loopyServerGetLeaderId),
 * or refused by a leader for another reason (a leadership transfer's
 * write freeze), with nothing appended either way.
 *
 * @param server   Server handle
 * @param data     Command data
 * @param len      Command length
 * @param cb       Result callback (optional)
 * @param userData User context for callback
 * @return Command index if appended, 0 if refused
 */
uint64_t loopyServerSubmit(loopyServer *server, const void *data, size_t len,
                           loopyCommandCallback *cb, void *userData);

/**
 * Does this node lead now?  kraft's own role, read at the call, so a
 * decision taken on it (a redirect, a submit) is never taken on a role the
 * node has already left.
 */
bool loopyServerIsLeader(const loopyServer *server);

/**
 * The role as of the funnel's last pass (for STATUS and display only;
 * between events it equals kraft's role).
 */
loopyServerRole loopyServerGetRole(const loopyServer *server);

/**
 * The leader this node knows of now, from kraft (0 if none is known).
 */
uint64_t loopyServerGetLeaderId(const loopyServer *server);

/**
 * The embedder's resume step, run as one step of every funnel pass.
 *
 * Callbacks only record a completion; the work a completion unblocks (the
 * next command of a connection, say) is run here, under the funnel's
 * guard, so it never nests inside the callback that unblocked it.  Return
 * true when the step started new work (a command), which makes the pass
 * repeat so the funnel drives what that work parked.
 */
typedef bool loopyServerResumeCallback(loopyServer *server, void *userData);

/**
 * Install (or, with NULL, remove) the resume step.
 */
void loopyServerSetResumeCallback(loopyServer *server,
                                  loopyServerResumeCallback *cb,
                                  void *userData);

/* ============================================================================
 * Read Queries
 * ============================================================================
 */

/**
 * Read callback.
 *
 * Fires exactly once per parked read, from the funnel.
 *
 * `success` true: the read is safe NOW.  This node's state is at an
 * applied index at or past a read index R that a leader confirmed by a
 * quorum in the term it led, after the read was parked and after an entry
 * of that term committed.  The callback reads the state machine in this
 * same call; nothing runs between the check and the read.
 *
 * `success` false: no leader confirmed the read within the read window
 * (kraft's KRAFT_READINDEX_TIMEOUT, on kraft's clock).  Nothing was read;
 * the read may be retried.
 *
 * @param server   Server handle
 * @param success  true if the read is safe now, false if refused
 * @param userData User context
 */
typedef void loopyReadCallback(loopyServer *server, bool success,
                               void *userData);

/**
 * Park a linearizable read (Raft thesis section 6.4, kraft's ReadIndex).
 *
 * On a leader the read takes its own ReadIndex round, begun after it
 * arrived, and is served once the round is confirmed and this node has
 * applied through the round's index.  On a follower it is forwarded to
 * the leader (kraftReadIndexForwardRequest), never redirected; the
 * leader's answer is a certificate (R, responder term), accepted when the
 * responder's term is at least this node's term when it asked, and the
 * read is served once this node has applied through R.
 *
 * The certificate is not checked against this node's own log at
 * (R, responder term): every index this node has applied is committed,
 * committed entries agree on every node (Log Matching), so the state at
 * lastApplied >= R already holds every write the leader committed
 * through R.
 *
 * @param server   Server handle
 * @param cb       Callback, fired once (required)
 * @param userData User context
 * @return true if the read was parked, false if it could not be (no
 *         server, no callback, or no memory); nothing fires then
 */
bool loopyServerReadLinearizable(loopyServer *server, loopyReadCallback *cb,
                                 void *userData);

/* ============================================================================
 * Properties
 * ============================================================================
 */

/**
 * Get our node ID.
 */
uint64_t loopyServerGetNodeId(const loopyServer *server);

/**
 * Get cluster ID.
 */
uint64_t loopyServerGetClusterId(const loopyServer *server);

/**
 * Get current term.
 */
uint64_t loopyServerGetTerm(const loopyServer *server);

/**
 * Get commit index.
 */
uint64_t loopyServerGetCommitIndex(const loopyServer *server);

/**
 * Get last applied index.
 */
uint64_t loopyServerGetLastApplied(const loopyServer *server);

/**
 * Get underlying platform.
 */
loopyPlatform *loopyServerGetPlatform(const loopyServer *server);

/**
 * Get/set user data.
 */
void *loopyServerGetUserData(const loopyServer *server);
void loopyServerSetUserData(loopyServer *server, void *userData);

/**
 * Set event callback.
 *
 * Can be called after creation to set or change the callback.
 */
void loopyServerSetCallback(loopyServer *server, loopyServerCallback *callback,
                            void *userData);

/**
 * Server statistics.
 */
typedef struct loopyServerStats {
    uint64_t commandsSubmitted;
    uint64_t commandsCommitted;
    uint64_t commandsRejected;
    uint64_t readsExecuted;
    uint64_t electionTimeouts;
    uint64_t termsServed;
    /* Gauge: the reads parked now, waiting for a certificate or for apply
     * (STATUS reads_parked). */
    uint64_t readsParked;
    /* Counter: forwarded-read refusals the parked reads consumed, each
     * sending its read back to be armed again (STATUS
     * read_forwards_refused). */
    uint64_t readForwardsRefused;
} loopyServerStats;

void loopyServerGetStats(const loopyServer *server, loopyServerStats *stats);

/* ============================================================================
 * Cluster Management
 * ============================================================================
 */

/**
 * Add a node to the cluster (dynamic membership).
 *
 * Only the leader can add nodes. Uses joint consensus.
 *
 * @param server Server handle
 * @param nodeId New node's ID
 * @param addr   New node's address
 * @param port   New node's port
 * @return true if membership change initiated
 */
bool loopyServerAddNode(loopyServer *server, uint64_t nodeId, const char *addr,
                        int port);

/**
 * Remove a node from the cluster.
 *
 * Only the leader can remove nodes.
 *
 * @param server Server handle
 * @param nodeId Node to remove
 * @return true if membership change initiated
 */
bool loopyServerRemoveNode(loopyServer *server, uint64_t nodeId);

/**
 * Transfer leadership to another node.
 *
 * @param server  Server handle
 * @param nodeId  Target node (0 for automatic selection)
 * @return true if transfer initiated
 */
bool loopyServerTransferLeadership(loopyServer *server, uint64_t nodeId);

#endif /* LOOPY_SERVER_H */
