#ifndef KRAFT_H
#define KRAFT_H

#include <assert.h>
#include <inttypes.h>  /* PRId64, PRIu64, etc */
#include <limits.h>    /* UINT_MAX, etc */
#include <pthread.h>   /* pthread_mutex_t for ReadIndex serialization */
#include <stdatomic.h> /* kraftLeaderSnapshot's coherent leader load */
#include <stdbool.h>
#include <stddef.h> /* ptrdiff_t */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>   /* memcpy, etc */
#include <sys/time.h> /* gettimeofday */

#include "../deps/kvidxkit/src/kvidxkit.h"
#include "../deps/kvidxkit/src/kvidxkitRegistry.h"
#include "vec.h"

#include "../deps/datakit/src/flex.h"
/* THE OWNED-STATE SUBSTRATE — the reader gate, the deferred-retirement
 * arena and the single-writer cell.  One physical datakit
 * (deps/kraft/deps/datakit is a symlink to it), so this adds no
 * dependency and duplicates no implementation; the substrate names no
 * symbol above datakit and takes its policy — the clock, the grace, the
 * HOLD line, the writer predicate — from the declarations below.  See
 * INV-OWNED-STATE-SINGLE-WRITER-GATED-READERS at its header, of which
 * both kraft invariants below are INSTANCES. */
#include "../deps/datakit/src/ownedState.h"

#include "bufferPool.h"
#include "chaos.h"
#include "crdt.h"
#include "metrics.h"
#include "profile.h"
#include "protoKit.h"
#include "snapshot.h"

#if defined(KRAFT_TEST) || defined(KRAFT_TEST_VERBOSE)
#include <stdio.h> /* for printf (debug printing), snprintf (genstr) */
#endif

/* Compile-time gate for joint-consensus lifecycle tracing (rpc.c +
 * rpcFollower.c).  Default OFF; flip to 1 for a proof run. */
#ifndef JC_LOG_ENABLE
#define JC_LOG_ENABLE 0
#endif

/* If not verbose testing, remove all debug printing. */
#ifndef KRAFT_TEST_VERBOSE
#define D(...)
#else
#undef D
/* Only print the filename as debug prefix, not entire file path.
 * Just: detect the last '/' in file path, then increment one after it.
 *       if no '/' detected, use entire filename. */
#define D(...)                                                                 \
    do {                                                                       \
        printf("%s:%d:\t", __func__, __LINE__);                                \
        printf(__VA_ARGS__);                                                   \
        printf("\n");                                                          \
        fflush(stdout);                                                        \
    } while (0)
#endif

typedef uint64_t kraftTerm;
typedef uint64_t kraftClusterId;
typedef uint64_t kraftNodeId;
typedef uint64_t kraftRunId;
typedef uint64_t kraftRpcUniqueIndex;
typedef uint64_t kraftTimestamp;
/* An embedder-chosen name for a thread that owns states (THE STATE'S
 * OWNER, at `ownerId` in kraftState).  0 is "no owner". */
typedef uint64_t kraftOwnerId;

typedef void kraftRpcEventLoop;

/* "Raft uses randomized election timeouts to ensure that split votes are rare
 * and that they are resolved quickly. To prevent split votes in the first
 * place, election timeouts are chosen randomly from a fixed interval (e.g.,
 * 150–300ms). This spreads out the servers so that in most cases only a single
 * server will time out; it wins the election and sends heartbeats before any
 * other servers time out. The same mechanism is used to handle split votes.
 * Each candidate restarts its randomized election timeout at the start of an
 * election, and it waits for that timeout to elapse before starting the next
 * election; this reduces the likelihood of another split vote in the new
 * election. Section 9.3 shows that this approach elects a leader rapidly."
 *
 * THE DRAW IS THE EMBEDDER'S.  Timers here are entirely embedder
 * callbacks, so this header owns no randomized-timeout helper: the
 * draw, its interval and its PRNG belong to the adapter that arms the
 * slots, and it seeds per node so two processes booting in the same
 * millisecond still differ.  A header-level helper over process-global
 * rand() cannot make that guarantee — under a shared seed every node
 * draws the SAME sequence, which is the one anti-pattern the passage
 * above forbids — so none is offered. */

typedef enum kraftRpcStatus {
    KRAFT_RPC_STATUS_OK = 1,
    KRAFT_RPC_STATUS_REJECTED_SELF_RUNID,
    KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH,
    KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD,
    KRAFT_RPC_STATUS_REJECTED_VOTE_TERM_TOO_OLD,
    KRAFT_RPC_STATUS_REJECTED_VOTE_ALREADY_VOTED,
    KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT,
    KRAFT_RPC_STATUS_INVALID_SELF_ROLE,
    /* This node has ANNOUNCED participation PAUSED and withholds its
     * vote.  Distinct from ALREADY_VOTED because the two are different
     * facts: one says "this term is spoken for", this says "I am
     * standing down and will grant nothing until my embedder brings me
     * back".  Appended at the END so no existing value renumbers. */
    KRAFT_RPC_STATUS_REJECTED_VOTE_PARTICIPATION_PAUSED,
    /* The requester is a MEMBER of this state's configuration whose
     * role is LEARNER in every run that names it: a member that
     * receives the log and never votes asking to lead.  Refused by its
     * role, anonymously (a learner has not left the group, so
     * NOT_A_MEMBER would be a wrong diagnosis).  Appended at the END so
     * no existing value renumbers. */
    KRAFT_RPC_STATUS_REJECTED_VOTE_LEARNER,
    /* Not a status: one past the last value, so the name table below is
     * checked against the enum at compile time.  A new status is
     * appended ABOVE this line and given its row in the table. */
    KRAFT_RPC_STATUS__COUNT,
} kraftRpcStatus;
/* THE status-name table, keyed by the enum value each row names.
 * Designated initializers make a row's position its value, so a name can
 * never drift onto a neighbouring status, and the assertion below
 * refuses a table that stops short of the last status.  Index 0 is no
 * status. */
// extern char *kraftRpcStatuses[];
static char *kraftRpcStatuses[] = {
    [0] = "_UNDEFINED_",
    [KRAFT_RPC_STATUS_OK] = "OK",
    [KRAFT_RPC_STATUS_REJECTED_SELF_RUNID] = "REJECTED — SELF RUN ID",
    [KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH] =
        "REJECTED — INDEX+TERM MISMATCH",
    [KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD] =
        "REJECTED — RPC TERM TOO OLD",
    [KRAFT_RPC_STATUS_REJECTED_VOTE_TERM_TOO_OLD] =
        "REJECTED — RPC VOTING TERM TOO OLD",
    [KRAFT_RPC_STATUS_REJECTED_VOTE_ALREADY_VOTED] =
        "REJECTED — ALREADY VOTED THIS TERM",
    [KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT] =
        "REJECTED — RPC LOG OLDER THAN SELF LOG",
    [KRAFT_RPC_STATUS_INVALID_SELF_ROLE] = "INVALID — WRONG SELF ROLE",
    [KRAFT_RPC_STATUS_REJECTED_VOTE_PARTICIPATION_PAUSED] =
        "REJECTED - PARTICIPATION ANNOUNCED PAUSED",
    [KRAFT_RPC_STATUS_REJECTED_VOTE_LEARNER] = "REJECTED - LEARNER MEMBER",
};
_Static_assert(sizeof(kraftRpcStatuses) / sizeof(kraftRpcStatuses[0]) ==
                   KRAFT_RPC_STATUS__COUNT,
               "kraftRpcStatuses[] must name every kraftRpcStatus value");

/* A status's name, bounded: a value outside the enum (an unmapped status
 * the reply path counts and refuses) reads as unmapped rather than
 * indexing past the table. */
static inline const char *kraftRpcStatusName(const kraftRpcStatus status) {
    const uint32_t v = (uint32_t)status;
    return (v < (uint32_t)KRAFT_RPC_STATUS__COUNT && kraftRpcStatuses[v])
               ? kraftRpcStatuses[v]
               : "_UNMAPPED_";
}

typedef enum kraftProtocolStatus {
    KRAFT_PROTOCOL_STATUS_RPC_POPULATED = 1,
    KRAFT_PROTOCOL_STATUS_NO_RPC,
    KRAFT_PROTOCOL_STATUS_PARSE_ERROR,
    KRAFT_PROTOCOL_STATUS_SYSTEM_ERROR,
} kraftProtocolStatus;
// extern char *kraftProtocolStatuses[];
static char *kraftProtocolStatuses[] = {"_UNDEFINED_", "POPULATED",
                                        "NO RPC IN BUFFER", "PARSE ERROR",
                                        "SYSTEM ERROR"};

typedef enum kraftRole {
    KRAFT_CANDIDATE = 1, /* Passive, voting for self to become Leader */
    KRAFT_FOLLOWER = 2,  /* Passive, only responds to Leader */
    KRAFT_LEADER = 3,    /* Active, interacts with clients, updates Followers */
    KRAFT_PRE_CANDIDATE = 4, /* Pre-vote phase before becoming candidate */
} kraftRole;
// extern char *kraftRoles[];
static char *kraftRoles[] = {"_UNDEFINED_", "CANDIDATE", "FOLLOWER", "LEADER",
                             "PRE_CANDIDATE"};

typedef enum kraftNodeStatus {
    KRAFT_NODE_UNVERIFIED = 1, /* Client exists, but no action taken yet. */
    /* 2 is a REMOVED DEFINITION (a handshake state kraft no longer
     * writes); the values below keep their numbers. */
    KRAFT_NODE_VERIFIED = 3, /* Known peer: seated or held */
} kraftNodeStatus;
// extern char *kraftRoles[];
static char *kraftNodeStatuses[] = {"_UNDEFINED_", "UNVERIFIED",
                                    "REMOVED DEFINITION", "VERIFIED"};

typedef enum kraftTimerAction {
    KRAFT_TIMER_START = 0xbe,
    KRAFT_TIMER_STOP,
    KRAFT_TIMER_AGAIN,
} kraftTimerAction;

/* Note: RPC CMD is limited to 1 byte (255 max values). */
/* These numbers establish the Kraft Line Protocol and should
 * be incorporated into a formal protocol design document. */
typedef enum kraftRpcCmd {
    /* RPCs definied by Raft */
    /* "Invoked by leader to replicate log entries (§5.3)" */
    /* "also used as heartbeat (§5.2)" */
    KRAFT_RPC_APPEND_ENTRIES = 1, /* actual data */
    /* "Invoked by candidates to gather votes (§5.2)" */
    KRAFT_RPC_REQUEST_VOTE = 2, /* voting */

    /* RPCs only used for Kraft-specific replies */
    /* (RequestVote receiver implementation) */
    /* "grant vote (§5.2, §5.4)" */
    KRAFT_RPC_VOTE_REPLY_GRANTED = 4,
    /* "Reply false if term < currentTerm (§5.1)" */
    KRAFT_RPC_VOTE_REPLY_DENIED = 5,

    /* Multi-valued success result:
     * "true if follower contained entry matching
     * prevLogIndex and prevLogTerm" */
    /* (AppendEntries receiver implementation, these
     *  replies go back to the Leader) */
    /* "Reply false if term < currentTerm (§5.1)" */
    KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH = 6,
    /* "Reply false if log doesn’t contain an entry at prevLogIndex whose term
     *  matches prevLogTerm (§5.3)" */
    KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH = 7,

    KRAFT_RPC_APPEND_ENTRIES_REPLY_OK = 8,

    /* The install (§7 - Log compaction).  The request is ONE logical
     * frame — `term` the leader's, `previousIndex` / `previousTerm` the
     * covered (index, term) its payload states — handed to
     * kraftRpcProcess once the embedder has assembled and verified its
     * chunks in the receiver's snapshot manager.  The reply carries the
     * covered pair back in `previousIndex` / `previousTerm`; the leader
     * credits matchIndex = covered and nextIndex = covered + 1. */
    KRAFT_RPC_INSTALL_SNAPSHOT = 12,
    KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK = 13,

    /* Pre-Vote Protocol (Raft thesis §9.6)
     * Prevents disruption when partitioned nodes reconnect */
    KRAFT_RPC_REQUEST_PREVOTE = 14,
    KRAFT_RPC_PREVOTE_REPLY_GRANTED = 15,
    KRAFT_RPC_PREVOTE_REPLY_DENIED = 16,

    /* Leadership Transfer (Raft thesis §3.10)
     * Enables zero-downtime leader changes for maintenance */
    KRAFT_RPC_TIMEOUT_NOW = 17,

    /* Follower/embedder-forwarded ReadIndex (Raft thesis §6.4).
     * A node holding only a follower replica of a group cannot arm a
     * committed-consistent readIndex locally, so it forwards a request
     * to the group leader, which runs its readIndex protocol and replies
     * the confirmed readIndex.  Read-only: never appends to the log nor
     * mutates state.  Payload rides the generic `entry` flex. */
    KRAFT_RPC_READ_INDEX = 18,      /* requester -> leader */
    KRAFT_RPC_READ_INDEX_RESP = 19, /* leader -> requester */

    /* Follower/embedder-forwarded write proposal.  A node holding only
     * a follower replica of a group cannot append to the replicated
     * log, so it forwards the serialized entry bytes it would have
     * proposed to the group leader.  The leader appends through its
     * normal custom-submit path (kraftRpcLeaderSendRpcCustomV2 — index
     * assignment + append + broadcast, one act of the state's owner)
     * and replies the kraft-assigned [first, last] index range
     * immediately; the REQUESTER then awaits its OWN local commit +
     * apply of that range, so its reply ships committed-consistent.
     * Payload rides the generic `entry` flex. */
    KRAFT_RPC_PROPOSAL_FORWARD = 20,      /* requester -> leader */
    KRAFT_RPC_PROPOSAL_FORWARD_RESP = 21, /* leader -> requester */

    /* Connection control; not a Raft RPC.  kraft sends it to a node a
     * configuration change left out (serverKit.h).  9 and 11 are
     * REMOVED DEFINITIONS (a connection handshake kraft no longer
     * carries): wire values are never reused. */
    KRAFT_RPC_GOAWAY = 10,
} kraftRpcCmd;
// extern char *kraftRpcCmds[];
static char *kraftRpcCmds[] = {
    "_UNDEFINED_", "AppendEntries", "RequestVote", "REMOVED DEFINITION",
    "Reply to vote — GRANTED", "Reply to vote — DENIED",
    "ERROR — Term Mismatch", "ERROR — Log Mismatch", "AppendEntries Reply OK",
    "REMOVED DEFINITION", "CLIENT GOAWAY", "REMOVED DEFINITION",
    "InstallSnapshot", "InstallSnapshot Reply OK", "RequestPreVote",
    "PreVote Reply — GRANTED", "PreVote Reply — DENIED", "TimeoutNow",
    "ReadIndex Forward", "ReadIndex Forward Reply", "Proposal Forward",
    "Proposal Forward Reply",
    /* 22, 23: the not-a-member vote replies,
     * whose own declaration continues this
     * numbering.  They were reading
     * <OUT-OF-PROTOCOL> here — which is the
     * right answer for a PEER built before
     * they existed, and the wrong one for
     * THIS build's own diagnostics, which
     * implement them. */
    "PreVote Reply — NOT A MEMBER", "Vote Reply — NOT A MEMBER",
    /* 24: the invitation's return leg.  A
     * TimeoutNow is one-way, so a target
     * that will not campaign had no way to
     * say so and the origin paid an election
     * timeout to infer it from silence. */
    "TimeoutNow — DECLINED",
    /* 25: a receiver's answer to one chunk
     * of an install. */
    "InstallSnapshot Extent",
    /* 26: a refused install's answer. */
    "InstallSnapshot Reply REFUSED"};

/* WHY THE TARGET COULD NOT CAMPAIGN, carried in the declined frame
 * (`KRAFT_RPC_TIMEOUT_NOW_DECLINED`, whose wire value is declared with
 * the other continued numbering further down).  The reason lives HERE,
 * beside the command name table, because the send declaration needs the
 * type long before that point.
 *
 * ONE ARM, STRUCTURAL — a learner, a persist fault,
 * or a config asymmetry.  The target will refuse again on every tick,
 * so the leader CANCELS and ends the write freeze at once.  Asking twice
 * cannot help, and holding writes for two election timeouts to discover
 * that is the behaviour this replaces.  (A transient arm existed while
 * the target's vote binding was a lock another thread could hold; the
 * binding is its owner's program order now, so no refusal is transient.
 * The wire slot keeps carrying the reason, and the leader reads every
 * value as this one arm.) */
typedef enum kraftTimeoutNowDeclineReason {
    KRAFT_TIMEOUT_NOW_DECLINE_STRUCTURAL = 0,
} kraftTimeoutNowDeclineReason;

typedef enum kraftStorageCmd {
    /* Commands persisted to storage for later replay. */
    KRAFT_STORAGE_CMD_APPEND_ENTRIES = 100, /* actual data */
    KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START = 101,
    KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END = 102,
    /* Newly-elected-leader no-op marker (Raft thesis §5.4.2): the
     * "extra condition on commitment" requires the leader to commit
     * an entry from its CURRENT term before pre-term entries can be
     * safely committed by counting replicas.  Without a no-op, an
     * idle leader after election cannot advance commitIndex past
     * entries replicated under the previous leader.  Embedders' data
     * apply hook should treat this cmd as a no-op (no state machine
     * mutation) — only the commit-index advancement matters. */
    KRAFT_STORAGE_CMD_NOOP_ON_ELECTION = 103,
    /* A STANDALONE embedder's data write took this index.  The write's
     * bytes live in the embedder's own store (its WAL rows are the
     * carrier); the row exists so the index space stays contiguous
     * with the control entries that share this log, and so an index
     * a bracket or an outcome cell binds to has a row behind it.  The
     * apply loop advances past it exactly as it does NOOP_ON_ELECTION:
     * no data, no embedder apply hook — an APPEND_ENTRIES row with no
     * body is a producer fault the apply hook must refuse, and this
     * command is what keeps that refusal honest.  A standalone state
     * mints it; a raft state never does (its data path ships the
     * embedder's custom source as real entries). */
    KRAFT_STORAGE_CMD_LOCAL_INDEX = 104,
    /* The group's founding configuration: the first entry of the log
     * (index 1, term 0), written locally by each founding member with
     * identical bytes.  Its payload names the founding members; folding
     * it makes them the baseline voter set, replacing whatever the
     * baseline held.  Applying it does nothing further.  Payload layout
     * and the bootstrap call: kraftGenesisPayloadBuild and
     * kraftStateBootstrapGenesis (rpc.h). */
    KRAFT_STORAGE_CMD_CONFIG_GENESIS = 105,
    /* A whole configuration an operator's FORCE has a surviving member
     * write: the FIRST append of that member's leadership, at the term
     * it won in an election counted over the configuration's own voters
     * — an entry like every other, written only by the winner of its
     * term.  Its body is THE FORCED ROW (rpc.h): the forced
     * configuration (member records exactly as kraftConfigPayloadBuild
     * writes them, with NO trailer: the whole configuration, not a change
     * to one), then the members of the winner's baseline it leaves out.
     * Its fold seats the configuration part and is the genesis
     * fold's — the named members replace whatever the baseline held —
     * so a later whole entry supersedes an earlier one and a joint round
     * after it composes as one after genesis does.  Unlike genesis it
     * OVERRIDES a round it meets open: the round is unwound by the
     * reverts a truncation applies, its undo records consumed, and then
     * the fold runs.  Applying it changes no membership; it hands the
     * row to the embedder's apply_forced hook, when one is installed.
     * The forcing call: kraftStateForceConfiguration (rpc.h). */
    KRAFT_STORAGE_CMD_CONFIG_FORCED = 106,
    KRAFT_STORAGE_CMD_MAX,
} kraftStorageCmd;
// extern char *kraftStorageCmds[];
/* static char *kraftStorageCmds[KRAFT_STORAGE_CMD_MAX];
kraftStorageCmds[KRAFT_STORAGE_CMD_APPEND_ENTRIES-1] = "STORAGE — APPEND
ENTRIES";
kraftStorageCmds[KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START-1] = "STORAGE — START
JOINT CONSENSUS";
*/

/* THE INSTALL AWAIT — what a peer's install repair waits on while no
 * install occupies its slot (leaderData.installAwait).  ONE record per
 * peer, ONE release per kind, each the event that produces what the wait
 * needs and never a cadence standing in for it:
 *
 *   INDEX — the producer declined because this leader has not applied far
 *     enough (NO_FLOOR above its applied-through index, a cross-shard
 *     decision it has not applied, a configuration that does not yet name
 *     the receiver).  Released by this leader's own apply pass when
 *     min(commit, materializedIndex) reaches `index`
 *     (kraftLeaderInstallAwaitApplyEdge, at every exit of the pass).
 *   PEER  — the peer refused the install and is RE-HOSTING its store
 *     (a refusal answer naming floor 0): an install now would meet the
 *     store being dropped.  Released by the peer's next refusal that names
 *     a floor — the re-hosted seat's announcement when it publishes, or
 *     the seat's refusal of any later frame — or, for a seat that never
 *     answers, by the in-flight backstop's budget from `sinceMs` /
 *     `beatMark`, counted on the same backstop counter.
 *   BEAT  — the transient class: the producer or the transport failed for
 *     a reason no event of this group ends (a store read, an encode, a
 *     queue that could not take the frame, a request not taken), or the
 *     receiver refused for a reason of its own.  Released by the
 *     catch-up drain, the heartbeat's cadence, by name.
 *   STORE — the producer declined for its STORE's own reason (a row or a
 *     base its cut refuses): no beat changes a store, so the drain does
 *     not release it.  Released by the embedder's statement that the
 *     group's store completed a pass (kraftLeaderInstallStoreEdge).
 *
 * While any kind stands the drive's install branch ships nothing, so a
 * write or a heartbeat reaching the peer re-asks nothing.  Plain owner
 * fields; reset with the peer's record (promotion, observed restart) and
 * cleared by the INSTALL_OK that lands. */
typedef enum kraftInstallAwaitKind {
    KRAFT_INSTALL_AWAIT_NONE = 0,
    KRAFT_INSTALL_AWAIT_INDEX,
    KRAFT_INSTALL_AWAIT_PEER,
    KRAFT_INSTALL_AWAIT_BEAT,
    KRAFT_INSTALL_AWAIT_STORE,
} kraftInstallAwaitKind;

typedef struct kraftInstallAwait {
    uint8_t kind;      /* kraftInstallAwaitKind */
    uint64_t index;    /* INDEX: the applied-through index releasing it */
    uint64_t sinceMs;  /* PEER: the answer's monotonic instant (never 0) */
    uint64_t beatMark; /* PEER: the state's cadenceBeats at the answer */
} kraftInstallAwait;

/* THE EMBEDDER'S ANSWERS TO ONE TAKEN INSTALL REQUEST
 * (kraftLeaderInstallAnswered, rpc.h), each posted to the state's owner:
 *
 *   READY    — the payload is PRODUCED and held by the embedder under
 *              `shipId` (never 0), `sizeBytes` long (never 0), to be sent
 *              in chunks of `chunkBytes` (never 0).  Nothing is on the
 *              wire.  The slot moves RESERVED -> SHIPPING and the leader
 *              asks for ranges of it (internals.snapshot.ship_chunks).
 *   RANGE    — the chunks of the range last asked are ENQUEUED on the
 *              peer's link through byte `through` (the embedder answers
 *              only after the last enqueue returned).  `through` at the
 *              range's start says nothing was enqueued.
 *   DECLINED — nothing was produced (answering the request), or the
 *              payload can no longer be sent (answering a range asked of
 *              it: the ship ends and its payload is released through
 *              ship_end): the slot is retired and the
 *              peer's install await records what the repair waits on
 *              (kraftInstallAwait): `awaitIndex` non-zero is the
 *              applied-through index whose apply releases it (INDEX);
 *              otherwise `store` true is the store class (STORE) and
 *              false the transient class (BEAT). */
typedef enum kraftInstallAnswerKind {
    KRAFT_INSTALL_ANSWER_READY = 1,
    KRAFT_INSTALL_ANSWER_RANGE,
    KRAFT_INSTALL_ANSWER_DECLINED,
} kraftInstallAnswerKind;

typedef struct kraftInstallAnswer {
    kraftInstallAnswerKind kind;
    uint64_t shipId;     /* READY */
    uint64_t sizeBytes;  /* READY */
    uint32_t chunkBytes; /* READY */
    uint64_t through;    /* RANGE */
    uint64_t awaitIndex; /* DECLINED */
    bool store;          /* DECLINED */
} kraftInstallAnswer;

/* WHAT ADMITTED AN INSTALL REQUEST — the release that ended the last
 * install await before the leader's take, one value per release:
 *   FRESH       no release since the last take, the record's seed or the
 *               INSTALL_OK that landed (each resets the cause);
 *   APPLY       this leader's apply passed an INDEX await (the apply
 *               edge, or a decline naming an index already applied);
 *   PEER_FLOOR  the peer named an install floor (a refusal above the
 *               install out, or a floor releasing a PEER await);
 *   DRAIN       the catch-up drain released a BEAT await;
 *   BACKSTOP    a PEER await expired its one-frame budget;
 *   AFTER_LOSS  the previous install was retired lost on its link;
 *   STORE       the group's store completed a pass (the store edge
 *               released a STORE await).
 * The take counts its request once under the cause standing
 * (`installRequestTotal`, kraftConsensus.leaderData) and resets it to
 * FRESH.  A REPORT: no arm decides on the cause or its counts.  The name
 * table (kraftInstallDriveCauseName) is the one spelling. */
#define KRAFT_INSTALL_DRIVE_CAUSES(X)                                          \
    X(FRESH, "fresh")                                                          \
    X(APPLY, "apply")                                                          \
    X(PEER_FLOOR, "peer_floor")                                                \
    X(DRAIN, "drain")                                                          \
    X(BACKSTOP, "backstop")                                                    \
    X(AFTER_LOSS, "after_loss")                                                \
    X(STORE, "store")

typedef enum kraftInstallDriveCause {
#define KRAFT_INSTALL_DRIVE_ENUM_(name, str) KRAFT_INSTALL_DRIVE_##name,
    KRAFT_INSTALL_DRIVE_CAUSES(KRAFT_INSTALL_DRIVE_ENUM_)
#undef KRAFT_INSTALL_DRIVE_ENUM_
        KRAFT_INSTALL_DRIVE__COUNT
} kraftInstallDriveCause;

/* THE COMMITTED-CONFLICT LATCH's three values (kraftState
 * .committedConflictLatch, set by the one committed-conflict disposition,
 * rpcFollower.c).  NONE: no leader frame has contradicted this state's
 * committed prefix.  REBUILD: one did, and the install chain replaces the
 * member's store (the refusal named an install floor).  HOLD: one did,
 * and no term predicate can say which copy is the group's, or a conflict
 * does not rebuild the state (kraftStateConflictRebuilds) — nothing in
 * the protocol releases it, so the member WITHHOLDS APPENDS
 * (KRAFT_RPC_FLAG_APPLY_WINDOW_FULL) and the leader stops resending to
 * it.  Frames only raise it, and HOLD dominates: NONE -> REBUILD, REBUILD ->
 * HOLD, NONE -> HOLD.  Every change of its value, of the least divergence the
 * frames named or of their weakest class, is offered to the embedder's durable
 * record (persistState.saveCommittedConflict), and the activation restores it
 * from that record before the state is published
 * (kraftStateRestorePersistentCommittedConflict), so a held member stays
 * held across its own reboots until the divergence ends.  Readers that
 * refuse a contradicted member test it against NONE. */
typedef enum kraftCommittedConflictLatch {
    KRAFT_COMMITTED_CONFLICT_NONE = 0,
    KRAFT_COMMITTED_CONFLICT_REBUILD = 1,
    KRAFT_COMMITTED_CONFLICT_HOLD = 2,
} kraftCommittedConflictLatch;

/* THE COMMITTED-CONFLICT RECORD'S CLASS — the value its class slot
 * carries, which names the record's writer and what restores it.
 *   TAIL_LOST  the embedder's own boot judgement (a durable fold above the
 *              log's durable tail), never offered by the library; also the
 *              class an END carries (divergence 0).
 *   PROVABLE   the disposition's provable class: R > s and T != s.  A
 *              state with install authority restores it as REBUILD with
 *              the divergence as its floor; one without restores HOLD.
 *   HELD       every other disposition (R <= s, or T == s over another
 *              prefix, or a REBUILD escalated to HOLD), and a record any
 *              non-provable frame met: restored as HOLD, whose release is
 *              the operator's.
 * The name table (kraftCommittedConflictClassName) is the one spelling of
 * each value on every line that prints a record. */
typedef enum kraftCommittedConflictClass {
    KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST = 0,
    KRAFT_COMMITTED_CONFLICT_CLASS_PROVABLE = 1,
    KRAFT_COMMITTED_CONFLICT_CLASS_HELD = 2,
    KRAFT_COMMITTED_CONFLICT_CLASS__COUNT
} kraftCommittedConflictClass;

/* THE ACTIVATION'S VERDICT on the record
 * (kraftStateRestorePersistentCommittedConflict), one value per outcome:
 * the record could not be read (the caller stops the activation), no
 * record stands, the latch was restored from it, or the record was ENDED
 * by one of the five proofs that its divergence is gone — the bound is a
 * SEAT (the log was unlinked), the bound is a CUT past d or at d under
 * another term (an install landed), the log holds another term at d, a
 * PROVABLE record's d lies above the seeded commit (a leader's frame
 * truncates it legally; a HELD record's d may be an upper bound of the
 * fork — the gate's digest arm, the escalation — and this proof does not
 * end it), or the log's tail term exceeds R (a later leader of the
 * recorded lineage appended here).  Its name table
 * (kraftCommittedConflictRestoreName) spells the ENDED line's `why=`.
 * ENDED_INSTALLED reads "a CUT bound covers d": on a state whose
 * embedder declares a conflict holds (internals.snapshot.conflictHolds)
 * and cuts the log at d before the activation, a self-cut never stands
 * above a recorded d — no cut runs while the latch stands, and the
 * embedder's boot refuses a record at or below its bound — so the name
 * stays the install's. */
typedef enum kraftCommittedConflictRestore {
    KRAFT_COMMITTED_CONFLICT_RESTORE_UNREADABLE = 0,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ABSENT,
    KRAFT_COMMITTED_CONFLICT_RESTORE_RESTORED,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SEAT,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_INSTALLED,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_OVERWRITTEN,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_ABOVE_COMMIT,
    KRAFT_COMMITTED_CONFLICT_RESTORE_ENDED_SUPERSEDED,
    KRAFT_COMMITTED_CONFLICT_RESTORE__COUNT
} kraftCommittedConflictRestore;

typedef struct kraftConsensus {
    /* "Each server stores a current term number,
     * which increases monotonically over time."
     *
     * OWNERSHIP.  Writer: the state's owner (`ownerId`) — every term
     * adoption is one of its acts (kraftAdoptHigherTermIfAny and the
     * RequestVote arm, rpc.c), and so are the campaign self-increment
     * and its persist-failure rollback (the election owner pass) — one
     * thread, never two.  Readers: the owner, whose take of the group
     * snapshot (kraftGroupSnapshotPublish) is how every other thread
     * learns the term a leader WON, beside the leader it names; plus the
     * off-thread readers that take ONE kraftConsensusSnapshot (the
     * term-runaway evaluator on the maintenance tick, an embedder's
     * leadership read), plus STATS repliers on embedder worker threads.  Order:
     * RELEASE on every store, and the
     * store lands BEFORE the `role` store of the same transition, so
     * `role`'s release publishes it; ACQUIRE on a decision-gating read;
     * RELAXED on an observability read.  A reader that needs term AND
     * role together takes ONE kraftConsensusSnapshot — two loads of a
     * pair written by another thread can straddle the transition. */
    _Atomic kraftTerm term;

    /* Highest index and term written to log.
     *
     * OWNERSHIP (currentIndex).  ONE writer, the state's owner: the
     * leader's mint and the follower's AppendEntries arm with its
     * truncation refresh are both its acts, separated by ROLE and
     * ordered by its program order.  Readers: the owner's own reply arms
     * (the three processAppendEntriesOk sites — the peer-record clamp,
     * the `leaderMaxIndex` Leader Completeness cap, the catch-up pump
     * predicate) and STATS off the owner.  Order: RELEASE on every
     * store; ACQUIRE at the cap/clamp reads; RELAXED for observability.
     * The atomic exists for the off-owner readers.
     *
     * INV-LOG-TAIL-DURABLE.  The published tail never names a row that
     * is not yet durable: every restatement is sequenced AFTER the
     * commit that made its row durable, on the committing thread —
     * the leader after leaderLogTxnCommit (both mint twins, inside the
     * mint's act), the follower inside followerLogTxnCommit (from the
     * chain the commit published, or the one an abort left), the
     * standalone submit after its autocommitted insert, BECOME(LEADER)
     * and boot from storage.  The mint itself is LOCAL (a counter of the
     * owner's, seeded from the restated tail); kraftLogAppendRow is the
     * store only.  So an acquire of this level admits a
     * follower report only at a durable index, and an abort has nothing
     * to take back.  This closed the ordering defect the threading
     * matrix §2.5(b) named and this docblock used to carry as OWED.
     *
     * OWNERSHIP (currentTerm).  The same one writer; read off the owner
     * by STATS only.  It is the LOG TAIL's term — the term of the entry
     * at `currentIndex` — and never the raft current term (`term`
     * above), which a higher-term adoption moves before any entry of
     * that term is written.  Same orders. */
    _Atomic kraftRpcUniqueIndex currentIndex;
    _Atomic kraftTerm currentTerm;

    /* OWNERSHIP.  Writer: the kraft processing context — the transport
     * recv loop (the step-down funnel, candidate-sees-leader) and the
     * election entry on the adapter tick (campaign, promote, pre-vote)
     * — one thread class per state.  Readers: every thread class, and
     * almost all of them through the IS_LEADER / IS_FOLLOWER /
     * IS_CANDIDATE / IS_PRE_CANDIDATE family, which is THE accessor and
     * loads ACQUIRE; observability renders it RELAXED.  Order: RELEASE
     * on the store, and the store is the LAST act of its transition, so
     * acquiring the new role publishes every field the transition wrote
     * before it — `term` above, in particular.  BECOME() is the only
     * writer; do not assign this field directly. */
    _Atomic kraftRole role;

    /* The term in which THIS node last won leadership (stamped at
     * BECOME(LEADER)).  Leader-side log appends stamp entries with
     * leaderTerm, NEVER the live `term`: a concurrent step-down on the
     * transport loop can advance `term` out from under a submit thread
     * that is mid-append on a different thread, and stamping the bumped
     * term would fork the log at the same (term,index) as the true
     * leader's entry — a permanent State Machine Safety violation the
     * follower's term-only conflict check cannot repair.  A deposed
     * leader instead stamps its OLD leaderTerm, which the follower
     * truncates-and-overwrites like any stale-term entry.  For a valid
     * leader leaderTerm == term, so this is a no-op on the happy path. */
    kraftTerm leaderTerm;

    /* THE ELECTION'S OWN RECORD, taken at the transitions that make it
     * (both owner acts of the election entry): `campaignStartedUs` is
     * stamped when this node leaves FOLLOWER to campaign (PRE_CANDIDATE
     * or CANDIDATE; a pre-vote that proceeds to a real round and a
     * candidacy that re-probes keep it — the figure is end-to-end
     * leadership acquisition); the promotion derives
     * `lastElectionDurationUs` from it and clears it.  A seat taken with
     * no campaign (a forced electorate, a role set outside the election
     * path) derives 0.  The embedder TAKES the duration
     * (kraftStateTakeElectionDurationUs) on its owner pass: the value
     * persists until taken, so an election shorter than any sampling
     * cadence is still recorded exactly once.  kraftStateNowUs's clock. */
    uint64_t campaignStartedUs;
    uint64_t lastElectionDurationUs;

    struct {
        /* "index of the next log entry to send to that server
         * (initialized to leader last log index + 1)"
         *
         * THE RECORD NAMES THE END OF THE LAST FRAME SENT TO THE PEER
         * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): a sent
         * broadcast frame advances it to the frame's last index + 1,
         * and a catch-up batch that reached the frontier advances it to
         * the batch's last encoded index + 1 — so the next mint's frame
         * is SENT behind the one in flight rather than skipped for a
         * batch.  It steps DOWN on a refusal (to the position the
         * refusal names, never up) and on a flagged non-advancing OK
         * (to max(match, reported) + 1), and only this peer's incarnation
         * change resets it.  A send HINT, never a confirmation: no commit
         * or quorum decision reads it; `matchIndex` below is the
         * confirmed prefix, and a stalled peer reads as a frozen
         * matchIndex under a nextIndex that rides the tail.
         *
         * _Atomic (materializedIndex's precedent): written only by
         * the group's owner (the drive, and the reply arms, which run
         * in the owner's frame run), but READ by worker threads
         * on the client write path (the broadcast skip-behind
         * check) — a single-writer/multi-reader visibility hazard.
         * Release on write, acquire on decision-gating reads,
         * relaxed for observability. */
        _Atomic kraftRpcUniqueIndex nextIndex;

        /* "index of highest log entry known to be replicated on server
         * (initialized to 0, increases monotonically)"
         *
         * _Atomic for the same reason — with higher stakes: readIndex
         * quorum counting, sync barriers, reshard drains, and
         * leadership transfer all gate REAL decisions on this value
         * from non-writer threads. */
        _Atomic kraftRpcUniqueIndex matchIndex;

        /* The highest store-visible index this peer has REPORTED in an
         * AppendEntries OK that survived the stale-term guard and the
         * same-chain proof (processAppendEntriesOk), never above the
         * match point that reply confirmed.  Monotone within a
         * leadership; reset with the record by every seed of it
         * (kraftLeaderPeerRecordSeed: promotion, the observed restart,
         * a first contact, a re-seat out of the known-peers table).  The
         * every-voter acknowledgement predicate (kraftEveryVoterVisible)
         * reads it from off-owner threads, so it is _Atomic like its
         * siblings: release on write, acquire on the decision read. */
        _Atomic kraftRpcUniqueIndex visibleIndex;

        /* Per-peer send records for the embedder's latency histograms:
         * the monotonic send time of the last entry-bearing
         * AppendEntries and of the last heartbeat to this node, each
         * beside the send-identity stamp (`kraftRpc.timestamp`, minted
         * by kraftLeaderSendStampNext) that frame carried.  Zero before
         * the first send; a stamp of zero names no frame.
         *
         * WHY THE IDENTITY RIDES BESIDE THE TIME.  Every reply to a
         * stamped AppendEntries — a heartbeat's included — is an
         * APPEND_ENTRIES_REPLY_OK, and it echoes the stamp of the ONE
         * frame it answers.  A sample is the latency of exactly that
         * frame, so the receive side records into a histogram only when
         * the echoed stamp equals the stamp recorded here for that
         * histogram's class; a reply to a frame this record no longer
         * names yields no sample, never a wrong one.  Sampling
         * `now - lastRealAppendSendUs` on every reply instead measured
         * the AGE of the last entry-bearing send on each heartbeat
         * reply — seconds on an idle cluster — which is what the
         * replication histogram reported before this pair existed.
         *
         * OWNERSHIP.  Writer: the leader's send path, on the state's
         * owner.  The STAMPS are plain owner fields: their one reader is
         * the owner's reply sampler (kraftNode...SendUsOfStamp).  The
         * TIMES stay _Atomic because the STATS peer-row builder on a
         * worker thread reads them alone, relaxed: a row a poll stale is
         * a row. */
        _Atomic uint64_t lastRealAppendSendUs;
        uint64_t lastRealAppendSendStamp;
        _Atomic uint64_t lastHeartbeatSendUs;
        uint64_t lastHeartbeatSendStamp;
        /* (retired) The per-peer catchup-on-write throttle lived here.
         * It guarded an inline 2 MB catchup encode on the BROADCAST
         * path, and bounded how OFTEN that ran while saying nothing
         * about what it COST — one occurrence held the serial kraft
         * stage for tens of seconds.  The inline send is gone (see the
         * skip-behind branch in rpc.c), so the throttle has no
         * subject; removed rather than left as a dead field. */

        /* Deferred-catchup request: "a reply said this peer is owed
         * entries it was never sent".  Set by the reply arms — a refusal's
         * walk, an OK after which the record (`nextIndex`) still names
         * an unsent entry (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES:
         * never on the match alone, which under pipelining trails the
         * frontier for every peer after every write), the install
         * answers; cleared by the restart reset and by promotion;
         * consumed by the catch-up
         * drive (leaderCatchupDriveOne_), which runs in two acts of the
         * state's owner — the skip arm of an entry broadcast, for the
         * peer it skips, and the heartbeat's drain.  The reply arms
         * never encode a catchup inline: a stale leader looping
         * MISMATCH->encode starves the very frames (higher-term RPCs)
         * that would depose it — a wedge that regenerates its own cause.
         * The drive's one-outstanding gate bounds the ship RATE (one per
         * round trip per peer) while the batch caps bound the per-ship
         * COST; the follower's next reply re-flags if it is still
         * behind, so repair converges batch by batch.  _Atomic: written
         * and consumed on the owner; read by the STATS peer row. */
        _Atomic bool catchupPending;

        /* ReadIndex freshness accounting (Raft thesis §6.4).
         *
         * The legacy readIndex confirmation judged a peer "up to date"
         * from its CUMULATIVE stored matchIndex (readIndex.c
         * kraftReadIndexProcess).  matchIndex only ever ratchets
         * forward, so a fully-partitioned leader — whose peers' stored
         * matchIndex never decays — kept confirming EVERY read the
         * instant it was armed, forever, with zero live acknowledgement.
         * That served stale reads with no quorum behind them.
         *
         * Correct ReadIndex requires each confirming peer to acknowledge
         * an AppendEntries the leader sent AT OR AFTER the read was
         * armed.  These three counters implement that without any wire
         * change:
         *
         *   appendSendTotal    — monotonic count of AppendEntries
         *     (heartbeat, catchup, or entry-bearing) this leader has put
         *     on the wire to this peer; a commit notice and a farewell ask
         *     no answer and are not counted.  Bumped at EVERY other
         *     send site (kraftRpcSendSingle + the two AppendEntries exits
         *     of eventLoopSendOneNode) so it covers every AE that can
         *     elicit an AE-OK.  Completeness is soundness-critical: a
         *     missed send site would let acks outrun their counted sends
         *     and confirm a partitioned leader falsely — see the
         *     pigeonhole argument in kraftReadIndexProcess.
         *   appendAckTotal     — monotonic count of AppendEntries-OK
         *     replies this leader has accepted from this peer, counted
         *     AFTER the stale-term guard in processAppendEntriesOk so
         *     only current-term acks (which prove the peer recognises
         *     THIS leader at THIS term) contribute.
         * CONFIRMATION no longer compares these counts (they are
         * observability now, exported to STATS): the cumulative
         * ack-count-vs-send-count pigeonhole was retired because any
         * loss window (peer restart, pause, partition — sends dead
         * with the connection or dropped at recv) permanently widened
         * the send-vs-ack offset, and every later readIndex confirm
         * then needed gap-many EXTRA heartbeat acks — reads starved
         * past every bounded window while replication stayed healthy
         * (measured: send=196 ack=176 matchIndex current, every
         * forwarded confirm timing out forever).  Confirmation now
         * rides send IDENTITY: lastEchoedSendStamp below vs the
         * read's armStamp — see kraftReadIndexProcess.
         *
         * _Atomic for the same single-writer/multi-reader reason as
         * matchIndex/nextIndex above: the send path writes
         * appendSendTotal + the stamp sequence; the AE-recv path
         * writes appendAckTotal. */
        _Atomic uint64_t appendSendTotal;
        _Atomic uint64_t appendAckTotal;
        /* Highest AE send-stamp this peer has ECHOED back in a
         * current-term reply: an accepted AE-OK, or a stamped
         * IDX_TERM_MISMATCH refusal, whose contact the refusal arm
         * records at its head (both replies copy the request's
         * timestamp field, which the AE send path stamps from the
         * state's monotone send-stamp sequence).  Carries send
         * IDENTITY: a value > some read's armStamp proves the peer
         * processed an AppendEntries issued strictly after that arm —
         * the §6.4 freshness requirement — immune to the lost-send
         * drift that broke the cumulative-counter comparison.  A plain
         * owner field: written (the two reply arms) and read
         * (readIndex) only by the state's owner. */
        uint64_t lastEchoedSendStamp;
        /* THE FRONTIER THE LAST CATCH-UP TO THIS PEER SHIPPED TOWARD.
         *
         * A plain owner field: written and read only by the state's
         * owner — the catch-up drain, every seed of the record
         * (kraftLeaderPeerRecordSeed), and the reply arm, which clears the
         * memory the moment it learns the peer's log no longer reaches
         * it: a follower that lost durable entries answers
         * IDX_TERM_MISMATCH, and the arm that walks the per-peer record
         * back must not leave a frontier memory standing over a prefix
         * that peer does not hold.  It is a
         * SUPPRESSION HINT and never a decision about the log.
         *
         * It exists because the owner's catch-up drive has TWO drivers
         * that can name the same peer — a reply-driven flag and a
         * submit's broadcast that skips the peer as behind — and the
         * drive's "is this peer behind" predicate is level-triggered, so
         * without a memory of what was already shipped a burst of writes
         * faster than one round trip re-encodes the same unacked prefix
         * once per drive.  A reply-driven flag ALWAYS ships regardless of
         * this value (a MISMATCH or an OK-backstop is new evidence
         * about the peer, not a repetition of ours), so convergence
         * after a lost frame is untouched: a capped batch that did not
         * reach the frontier is re-driven by the follower's own next
         * reply. */
        uint64_t lastCatchupThroughIndex;

        /* ── INV-CATCHUP-BOUNDED-REPAIR ──────────────────────────────
         *
         * THE OUTSTANDING CATCH-UP BATCH for this peer: at most ONE per
         * (consensus state, peer) at any instant.  `...SinceMs` is the
         * MONOTONE millisecond stamp taken at the SHIP and is the arm
         * state — 0 means nothing is outstanding, and no clock reads it;
         * `...Through` is the frontier that batch was shipped toward and
         * is diagnostic only (it names the batch in the drive's lines).
         *
         * WHY IT EXISTS.  The drain's frontier memory above suppresses
         * the APPEND driver and nothing else: `catchupPending` WAS
         * raised on EVERY AE-OK from a peer whose matchIndex trails the
         * leader's frontier (since INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-
         * BY-BATCHES it is raised only when the record names an unsent
         * entry), so under sustained writes a lagging peer
         * re-armed the flag as fast as the drain cleared it, and the
         * flagged arm shipped unconditionally.  Every tick pass and every
         * submit's append post then encodes a fresh batch — up to the
         * builder's byte and entry caps — whether or not the previous
         * one is still on the wire or still being applied, so the
         * repair's cost grows with the lag instead of shrinking it.
         * Measured: two peers of a three-node cluster exchanging over a
         * gigabyte to carry ~9,000 entries (117x and 150x the honest
         * payload) while the third voter of the same groups, on the
         * same host, exchanged 13 MB and stayed current.  The bounds
         * that existed bound ONE BATCH; this one bounds the RATE, which
         * is the quantity a repair drive must bound.
         *
         * RETIRED BY A REPLY, NEVER BY A CLOCK: the answer to the batch,
         * or to any frame sent after it on the same link, told by the send
         * stamp the reply echoes against `catchupInFlightSendStamp`, the
         * stamp the batch FRAME itself carried:
         *
         *   - an AE-OK at this leader's term echoing the batch's own stamp
         *     is the batch's answer, whatever position it names.  Above
         *     `catchupInFlightFrom` (the prefix the batch asserted) the
         *     follower appended it; at From it DECLINED to (an announced
         *     PAUSE, the matchIndex-withhold level: the resume hold
         *     below); below From (the follower's defensive (0, 0) report)
         *     it took nothing either, and the batch is retired with no
         *     hold.  Requiring an ADVANCE is how an earlier form of this
         *     slot LATCHED: a paused follower answers without advancing.
         *   - an AE-OK at this term echoing a LATER stamp proves the batch
         *     or its answer LOST on the link, by four FIFO orderings:
         *     every frame minted after the batch takes a larger stamp and
         *     queues behind it on the one per-peer queue; the follower
         *     handles one group's frames in that order on one owner; it
         *     answers a batch inside the batch's own handler (no follower
         *     arm defers an AppendEntries answer, so a flagged later
         *     answer proves the order as an unflagged one does); and the
         *     answers return FIFO.  The batch is retired and the LOST hold
         *     below is stamped.
         *   - an AE-OK echoing an EARLIER stamp answers a frame queued
         *     AHEAD of the batch and retires nothing.  The heartbeat a
         *     beat broadcasts before its drain ships is anchored at the
         *     batch's own From, so a test of the position alone read its
         *     answer as the batch's decline and re-shipped the region
         *     while the first copy was still being digested, and that
         *     copy's answer then falsely declined the next: a standing
         *     pipeline depth of two.
         *   - an IDX_TERM_MISMATCH at this term echoing the batch's stamp
         *     or a later one, whatever the walk then does with it: the
         *     walk asks where the record may move (down to the named
         *     position, never up — rpc.h, kraftLeaderMismatchWalkOf), and
         *     retirement asks whether the peer answered.  It stamps no
         *     LOST hold.  A refusal echoing a stamp BELOW the batch's
         *     answers a frame queued ahead of it and retires nothing AND
         *     walks nothing (the pre-batch gate in the mismatch arm): the
         *     batch's own answer says what that refusal would.
         *   - a refusal naming an install floor, unconditionally: a floor
         *     is an answer, whatever frame it names.
         *   - the drive, when the peer comes to need an install.
         *   - the peer record's RESET (the promotion walk, or the
         *     observed-restart reset): nothing this leader believed
         *     about that peer survives, the outstanding batch included.
         *
         * A PEER THAT ANSWERS NOTHING AT ALL KEEPS ITS BATCH.  A re-ship
         * would draw the same silence; the peer returns by its first
         * answer, by an install it comes to need, or by its record's
         * reset.  A clock could only add a duplicate: the time bound this
         * slot once carried (the followers' election lower bound, OR'd
         * with as many heartbeat beats) was reached by LIVE followers
         * whose answer took longer — a 2 MiB batch's durable commit under
         * a per-entry fsync, an owner's queue of other groups' frames —
         * and re-shipped the batch with nothing lost.
         *
         * THE BOUND IS THEREFORE ONE BATCH PER ROUND TRIP, which is the
         * invariant's own words — "a function of the peer's round-trip
         * time and never of the local write rate".  What it removes are
         * exactly the drivers that scaled with WRITES: every tick pass
         * AND every submit used to encode a fresh batch, and a submit's
         * broadcast that skips the peer now finds one outstanding and
         * declines.
         *
         * STAMPED ONLY ON A SHIP THAT HAPPENED.  A builder that encoded
         * nothing put no frame on the wire, so there is no outstanding
         * batch to suppress against and no reply will ever come;
         * stamping it would silence this peer's repair until its next
         * answer on the strength of a frame that does not exist.
         *
         * `catchupInFlightSendStamp` is the per-peer send record's
         * `lastRealAppendSendStamp` read after the builder returned true:
         * the stamp kraftRpcSendSingle minted for this batch frame, never
         * the state's sequence, which may name a later frame or, for an
         * unstamped one, an earlier one.  The drive reaches members only
         * (a broadcast's skip arm and the drain walk the replication
         * sets), so a batch is always stamped; the departing member's
         * last catch-up bypasses the drive and writes no slot.  Zeroed
         * with the batch.
         *
         * Plain owner fields, like the frontier memory above: the
         * state's owner stamps a BATCH and clears on its send path, and
         * clears and stamps the ARM of a RESERVED install (below) on its
         * reply path — the one stamp that must be serialized with the
         * install's own reply; no batch ships while the reservation
         * stands. */
        uint64_t catchupInFlightSinceMs;
        uint64_t catchupInFlightFrom;
        uint64_t catchupInFlightThrough;
        /* THE BUILDER'S OWN ANCHOR — the previous index its last batch
         * asserted, after the cut clamp and the restart-from-start —
         * recorded by the builder's final call and read by the slot's
         * stamp (`catchupInFlightFrom`), never read back from
         * `nextIndex`: under INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES
         * a batch that reached the frontier leaves the record at its
         * LAST ENCODED INDEX + 1 (so the next mint's frame is sent behind
         * it), and the record no longer names the batch's start.  A plain
         * owner field. */
        uint64_t catchupBuilderFrom;
        uint64_t catchupInFlightSendStamp;

        /* ── A BATCH THE PEER DECLINED: THE DRIVE RESUMES ON ITS NEXT
         * REPLY, OR ON THE BEAT FOR A PEER THAT ANSWERS NOTHING ───────
         *
         * 0 when no decline stands; otherwise the state's `cadenceBeats`
         * value at or after which the drive may ship to this peer again
         * even with no reply (the beat AFTER the one the decline was
         * learned in).
         *
         * SET by the batch's OWN AE-OK (echoing its send stamp) at
         * exactly the prefix it asserted — `previousIndex ==
         * catchupInFlightFrom`: the peer appended nothing (the
         * matchIndex-withhold level, an announced PAUSE) — when it does
         * not announce the apply window full (that arm has its own exact
         * resume edge: the frame that clears the announcement).  That
         * reply raises no catch-up flag.
         *
         * WHY.  The drive runs in every entry broadcast that skips the
         * peer, so a peer that answers each batch at once with no advance
         * would otherwise draw a fresh `[match + 1 .. frontier]` read and
         * encode per write under a stream.  While the mark stands the
         * drive ships nothing; it is an O(1) compare.  A ship to a held
         * peer needs a release, and a release needs a reply of the peer,
         * which answers only frames sent to it — entry-less ones (beats,
         * read confirms, transfer re-drives) and batches each shipped
         * after a release — so its ships follow those broadcasts, never
         * the write rate.
         *
         * CLEARED by the peer's NEXT AE-OK that is not itself a decline,
         * advancing or not (the peer answered after judging its log
         * again: one drive is re-admitted, and a second decline holds
         * again), by INSTALL_OK, by an admitted MISMATCH walk-back (the
         * walk earned its probe), by either record reset, and by the drive
         * that resumes on the beat — for a peer that answers nothing after
         * declining, which then ships as on a flag.  The beat is the
         * heartbeat TIMER's own expiry (`kraftRpcHeartbeatTimerFired`, the
         * sole writer of `cadenceBeats`), and every heartbeat pass, an
         * inline one included, re-arms that timer, so an act that beats
         * faster than the interval suppresses the beat: the reply, never
         * the beat alone, is the release.
         *
         * EXCLUSIVE WITH A BATCH in the slot above and with the LOST hold
         * below: only the reply that empties the slot sets either, one
         * per reply, and only a ship stamps a batch again, which each
         * forbids until it is consumed.  The drain's install arm runs
         * before the holds, so an install may be reserved while one
         * stands; INSTALL_OK clears both.  A plain owner field, like the
         * slot. */
        uint64_t catchupResumeBeat;

        /* ── A BATCH LOST ON ITS LINK: THE DRIVE RESUMES AFTER ONE FRAME
         * OF CADENCE, NEVER ON A REPLY ─────────────────────────────────
         *
         * `catchupLostAtMs` is 0 when no LOST hold stands; otherwise the
         * monotone millisecond stamp (`kraftStateNowMs`, the clock the
         * PEER install await reads; written as 1 at monotonic zero) at
         * which an AE-OK echoing a stamp ABOVE the outstanding batch's
         * proved the batch or its answer lost.  `catchupLostBeat` is the
         * state's `cadenceBeats` at that reply, read only while
         * `catchupLostAtMs` stands, so a clear of the stamp is a clear of
         * the hold.
         *
         * WHY.  A peer that loses its batches' answers still answers every
         * entry-less broadcast, and those come at the client's
         * read-confirm rate or a transfer's re-drive rate, so a re-ship per
         * answer would ship a batch per answer.  The drive therefore ships
         * nothing while `now - catchupLostAtMs` is below one heartbeat
         * interval AND `cadenceBeats <= catchupLostBeat`; at or past
         * EITHER unit it clears both and ships as on evidence.  The two
         * units are one frame of cadence: the millisecond one releases
         * under beat suppression (every heartbeat pass, an inline one
         * included, re-arms the heartbeat timer), the beat one in an
         * embedder whose cadence runs on a clock other than the state's
         * (one that ticks the cadence without installing its clock in
         * `internals.clock`).  A RATE LIMITER,
         * never a verdict: it retires nothing, and it acts only after a
         * reply has proved the loss.  Where the embedder's heartbeat timer
         * runs on the state's clock (kraftStateNowUs), the millisecond unit
         * and the beat it stands in for share one clock.
         *
         * NO REPLY RELEASES IT: the reply release is the decline hold's
         * alone.  CLEARED by the drive's release, by an admitted MISMATCH
         * walk-back (the walk earned its probe), by INSTALL_OK, and by
         * either record reset.  Plain owner fields. */
        uint64_t catchupLostAtMs;
        uint64_t catchupLostBeat;

        /* THE INSTALL IN THE SAME SLOT.  A peer this leader cannot feed
         * by entries (its next index at or below this log's bound, or an
         * install floor it reported) is shipped ONE install through
         * `internals.snapshot.ship_install`, and the install OCCUPIES the
         * outstanding-repair slot above, in three states:
         *
         *   RESERVED — the embedder TOOK request `installRequest` and is
         *     producing it; nothing is on the wire, so nothing is stamped
         *     (`catchupInFlightSinceMs` is 0) and no reply judges it.  The
         *     drive takes no second request and ships no batch.
         *   SHIPPING — the embedder answered READY: the payload is
         *     produced and its chunks go out a range at a time (the ship,
         *     below); still nothing is stamped.
         *   ARMED — the peer holds the whole payload (its acknowledged
         *     extent reached the payload's size): `catchupInFlightSinceMs`
         *     is stamped, which is what tells ARMED from the two states
         *     before it, and no clock reads it: the first
         *     unflagged answer to a later frame retires an install whose
         *     answer never came (the install-loss predicate, rpcLeader.c).
         *
         * THE SLOT IS ARMED BY THE PEER HOLDING THE WHOLE PAYLOAD AND
         * RETIRED BY THE ANSWER TO IT —
         * the peer's reply (INSTALL_OK, or the refusal answer a refused
         * install sends once, echoing its covered pair), a refusal naming
         * a higher floor, or the peer's answer to a frame sent after the
         * arm, which proves the install's own answer lost on the link —
         * and reset with the record by every seed of it
         * (kraftLeaderPeerRecordSeed).  A producer that declines answers
         * its request too (RESERVED -> empty), so a deferral never reads
         * as a lost reply; what the declined repair then waits on is
         * `installAwait` below.
         *
         * `installMinCovered` is the covered floor the ship asked for,
         * non-zero exactly while the slot holds an install (either
         * state): the reply arms read it to tell the install's answer
         * from the heartbeat refusals an installing follower gives, which
         * answer nothing about the install, and the live cut fence holds
         * the leader's cut at or below it in either state
         * (kraftLeaderCutFenceIndex).  `installRequest` is the
         * identity of the request the slot holds
         * (state->installRequestSeq), 0 when none.  `installArmStamp` is
         * this state's send-stamp sequence (`readIndex.sendStampSeq`) read
         * when the slot was armed (the peer's reply naming the whole
         * payload held), 0 otherwise.  The embedder enqueues every chunk
         * of a range before it answers RANGE, and every stamped
         * AppendEntries sent afterwards takes a larger one, so on the one
         * FIFO link to the peer every surviving chunk precedes such a
         * frame, and the peer answers the install before it answers the
         * frame.  An unflagged AE-OK or IDX_TERM_MISMATCH echoing a stamp
         * above `installArmStamp`, from this term, with the slot still
         * ARMED, therefore proves the install's answer will never come:
         * the slot is retired on it.  Zeroed wherever `installMinCovered`
         * is.
         *
         * `installFloor` is the install floor the peer's refusals report
         * (`leaderCommit` on IDX_TERM_MISMATCH, named by the refusing
         * arm): a SEAT's bound — an install below it would lower the
         * seat's vote floor — or a committed conflict's divergence index
         * — entries cannot replace the ghost the peer applied there.
         * Either way the covered index any install to it must reach.
         * Cleared by the INSTALL_OK that reaches it.
         *
         * `installAwait` is what the install repair waits on while the
         * slot is empty — the leader's apply (INDEX), the re-hosting
         * peer's next floor (PEER), or the cadence for the transient
         * class (BEAT); contract at kraftInstallAwait.  The drive's
         * install branch ships nothing while it stands.
         *
         * Plain owner fields like the slot above; reset with the record
         * by every seed of it (kraftLeaderPeerRecordSeed: promotion, the
         * observed restart, a first contact, a re-seat out of the
         * known-peers table). */
        uint64_t installMinCovered;
        uint64_t installArmStamp;
        uint64_t installFloor;
        uint64_t installRequest;
        kraftInstallAwait installAwait;

        /* THE SHIP — the install's payload on its way, between RESERVED
         * and ARMED.  The embedder answers READY when the payload is
         * produced (`shipId`, never 0 while a ship stands; `shipSize`
         * bytes; chunks of `shipChunk`), and the slot is SHIPPING: the
         * leader asks the embedder for ONE RANGE of chunks at a time
         * (internals.snapshot.ship_chunks), at most the window past what
         * the peer has acknowledged, and asks the next only when the peer
         * holds everything sent.
         *
         *   `shipRangeAsked`   a range is asked and its RANGE answer is
         *                      owed; nothing more is asked meanwhile.
         *   `shipSentThrough`  bytes [0, sent) are enqueued on the link
         *                      (the RANGE answer).
         *   `shipAckedThrough` bytes [0, acked) are held by the peer's
         *                      assembly of this id (its EXTENT replies,
         *                      and the extent every reply of it states).
         *   `shipRangeStamp`   this state's send-stamp sequence read when
         *                      the last RANGE answer ran here: every
         *                      stamped AppendEntries after it queues behind
         *                      that range's chunks on the one FIFO link.
         *
         * THE REWIND, the ship's one resend, on proof and never on a
         * clock: an unflagged AppendEntries reply of this term echoing a
         * stamp above `shipRangeStamp`, with no range asked, states the
         * extent the peer held AFTER every chunk sent so far reached it or
         * was lost; an extent below `shipSentThrough` is a loss, and sent
         * and acked return to it (`shipRewindTotal` counts each).  A reply
         * naming another id, or none, states extent 0.
         *
         * ARMED is entered when acked reaches `shipSize`: the in-flight
         * stamp and `installArmStamp` are written then, and the armed
         * slot's rules above hold from there.  The ship's fields stand
         * through ARMED and are zeroed, with one call of
         * internals.snapshot.ship_end, wherever the slot is retired or its
         * record seeded, and at this state's step-down, the peer's detach
         * and the state's destruct.  Plain owner fields. */
        uint64_t shipId;
        uint64_t shipSize;
        uint64_t shipSentThrough;
        uint64_t shipAckedThrough;
        uint64_t shipRangeStamp;
        uint32_t shipChunk;
        bool shipRangeAsked;

        /* THE INSTALL REQUESTS BY CAUSE (kraftInstallDriveCause).
         * `installDriveCause` is the release that ended the last await, a
         * plain owner field written by each release and by the loss on the
         * link, read and reset to FRESH by the take.
         * `installRequestTotal[cause]` counts every take under its cause
         * and `installLostTotal` every install retired lost on its link
         * (whether or not a take follows): monotone for the object's life,
         * never reset by a seed.  `installShippedRecord` counts the installs
         * answered READY for this peer since the record's last seed — zeroed by
         * every seed (kraftLeaderPeerRecordSeed) and zero at allocation, so it
         * names one record stint.  Single writer, the state's owner; stored
         * with release, read by the owner's take (kraftMemberPeerColumns)
         * and by an embedder's live walk with acquire.  REPORTS: no arm
         * decides on them. */
        uint8_t installDriveCause;
        _Atomic uint64_t installRequestTotal[KRAFT_INSTALL_DRIVE__COUNT];
        _Atomic uint64_t installLostTotal;
        _Atomic uint64_t installShippedRecord;
        /* Every rewind of a ship to this peer (the ship's contract above):
         * monotone for the object's life, single writer the owner, stored
         * with release.  A REPORT: the chunks resent. */
        _Atomic uint64_t shipRewindTotal;

        /* THE RECORD'S STINT — which record stint of this object the
         * owner's take was taken from.  Minted from one process-wide
         * monotone counter (kraftPeerStintMint) at the object's
         * allocation (kraftNodeNew) and at every seed of the record
         * (kraftLeaderPeerRecordSeed), the edges the seed's contract names
         * "a new stint"; stored with release, read with acquire.  Unique in
         * the process, so an object allocated at a freed one's address
         * never carries a stint a take recorded.  An IDENTITY, not a
         * reading: its one reader is the membership-only copy of the
         * owner's last take, which renders that take only while its stint
         * equals the live object's (kraftMemberPeerColumns). */
        _Atomic uint64_t stint;
    } leaderData;
} kraftConsensus;

typedef enum kraftIpFamily { KRAFT_IPv4 = 4, KRAFT_IPv6 = 6 } kraftIpFamily;
#define KRAFT_PORTSTRLEN 5        /* value of strlen("65536") */
#define KRAFT_INET6_ADDRSTRLEN 48 /* value of INET6_ADDRSTRLEN */
typedef struct kraftIp {
    char ip[KRAFT_INET6_ADDRSTRLEN];
    int port;
    kraftIpFamily family;
    bool outbound; /* 'true' if IP/Port is in our official client list.
                        (meaning: we can reconnect to this exact IP/Port)
                      'false' if the connection is on an inbound ephemerial port
                        (meaning: we can't reconnect to this IP/Port) */
} kraftIp;

/* ── A MEMBER OF A CONFIGURATION ──────────────────────────────────────
 *
 * A configuration names its members with a ROLE.  A VOTER is counted
 * by every quorum (commit, election, read-index, check-quorum) and may
 * campaign; a LEARNER (Ongaro §4.2.1) receives every entry a voter
 * receives, is seeded and repaired by the leader like any member, is
 * never counted by a quorum, is refused a vote by its role, and never
 * campaigns.  The role is a fact of the configuration entry, folded
 * from the log on every node, so no two nodes disagree about who is a
 * learner except by log divergence.
 *
 * THE RECORD LAYOUT, stated once.  A configuration payload is one flex
 * holding N >= 1 member records, each
 *
 *     [bytes address][unsigned port][unsigned role][bytes endpoint]
 *
 * followed by ZERO OR ONE trailing unsigned element (the genesis entry's
 * cluster id; a START carries none and ignores one).  `role` is the
 * enum's value on the wire.  `endpoint` is the member's transport
 * endpoint as `host:port` bytes, or empty when the author does not know
 * it (the embedder's transport then learns or derives it).  A payload
 * that does not parse as whole records is refused WHOLE before any
 * member is seated: the leader refuses it at submit, and a follower
 * seats nothing from it (kraftConfigPayloadParse, rpc.c). */
typedef enum kraftMemberRole {
    KRAFT_MEMBER_VOTER = 0,
    KRAFT_MEMBER_LEARNER = 1,
} kraftMemberRole;

/* The two runs of a configuration, as indices: C_old (the baseline, or
 * the old half of a joint window) and C_new (the new half). */
typedef enum kraftMemberRun {
    KRAFT_RUN_OLD = 0,
    KRAFT_RUN_NEW = 1,
} kraftMemberRun;
#define KRAFT_MEMBER_RUNS 2

/* `host:port` plus the terminator. */
#define KRAFT_MEMBER_ENDPOINT_LEN                                              \
    (KRAFT_INET6_ADDRSTRLEN + 1 + KRAFT_PORTSTRLEN + 1)
/* The default for kraftState.config.learnerCatchupThreshold. */
#define KRAFT_LEARNER_CATCHUP_THRESHOLD_DEFAULT 100u

typedef struct kraftMemberRecord {
    kraftIp ip;
    kraftMemberRole role;
    char endpoint[KRAFT_MEMBER_ENDPOINT_LEN];
} kraftMemberRecord;

static inline const char *kraftMemberRoleName(kraftMemberRole role) {
    switch (role) {
    case KRAFT_MEMBER_VOTER:
        return "voter";
    case KRAFT_MEMBER_LEARNER:
        return "learner";
    }
    return "unknown";
}

/* ── INV-KRAFT-VOTE-TALLY-SINGLE-OWNER ───────────────────────────────
 *
 * A consensus state's election TALLY is written and read by ONE thread:
 * the state's owner (`ownerId`).  A vote reply records ONE BALLOT PER
 * PEER PER ROUND into THAT PEER's own slot (`kraftNode::preVoteBallot` /
 * `::voteBallot`, plain owner fields) and folds at once; the owner's
 * pass folds too — `kraftElectionOwnerPass`, at the top of the
 * embedder's per-state pass — and the fold is where every tally
 * decision is taken: the pre-vote round's success, the real election's
 * majority, and the promotion.  Every write and read of a slot is the
 * owner's program order; no other thread touches the tally.
 *
 * WHY A FOLD RATHER THAN AN ACCUMULATOR.  Raft gives each voter at most
 * one grant per term per round, so the tally is not an accumulation at
 * all: it is a function of one fact per peer, and the fact's natural
 * home is the peer's own node object.  Majority then means "a majority
 * of DISTINCT voters" STRUCTURALLY — there is exactly one slot per voter.
 *
 * THE ROUND'S IDENTITY IS THE OWNER'S RESET EDGE.  At round start the
 * owner zeroes the round's slot on every node of both configurations,
 * then stamps its own, then broadcasts — so a ballot present in a slot
 * arrived after this round's reset.  That is sound because the reset
 * PROVABLY precedes the request that solicits the round's ballots (the
 * broadcast is the last statement of both campaign functions), and it
 * is what `vecClear` used to mean, minus the second mutator.  No round
 * counter is possible: a reply echoes nothing the candidate chose, and
 * pre-vote deliberately does not advance the term.
 *
 * THE VOTE BINDING IS A DIFFERENT OBJECT with a different rule.
 * `(consensus.term, votedFor)` and their durable record move as ONE act
 * of the state's owner — see THE VOTE BINDING on kraftState. */
typedef struct kraftVote {
    /* THE VOTE BINDING's memory half (Raft Figure 2, "votedFor").
     *
     * OWNERSHIP.  Every writer is the state's owner: the campaign's
     * self-vote and its persist-failure rollback, the grant inside the
     * frame's own turn (Figure 2: persisted and replied in that turn),
     * its revert, and every term adoption's clear.  What makes the pair
     * correct is the owner's program order, in which (test, term store,
     * vote store, persist) is one act.
     *
     * The `_Atomic` is FOR THE OBSERVER: STATS repliers on other
     * threads sample it lock-free, RELAXED, beside `termVoteBootLoads`
     * and `votesRefusedByDurableRecord`, which carry it for the same
     * reason. */
    _Atomic kraftRunId votedFor;
    /* Term when pre-vote was initiated.
     * Bug fix: Late pre-vote replies from previous attempts can trigger
     * double elections if not filtered by term. Track the pre-vote term
     * and reject replies that don't match.
     *
     * OWNER-ONLY, and that is the whole repair: the transport loop used
     * to compare against this word while the election entry wrote it.
     * It now stamps the ballot and the FOLD does the comparison, so the
     * field is not shared and needs no qualifier at all. */
    kraftTerm preVoteTerm;
    /* THE VOTE BINDING THE PROBE ROUND WAS OPENED UNDER — `votedFor` as
     * it stood when `preVoteTerm` was stamped.  The round's premise is
     * the triple (role PRE_CANDIDATE, term == preVoteTerm, votedFor ==
     * this), and the conversion into the real election re-tests all
     * three in the act that binds before it burns a term
     * (kraftRpcRequestVoteFromProbe).  The third member is what catches
     * a grant at this node's OWN term that lands WHILE the round is
     * open: such a grant moves neither the term nor the role, only the
     * binding, and a node that has just endorsed a candidate owes it one
     * election timeout (Figure 2) rather than a campaign at term+1 that
     * strands it.
     *
     * A grant that lands BEFORE the round opens is in the premise, so
     * the triple cannot see it — and the embedder's slot fire that opens
     * the round is not ordered against the grant's timer restart (they
     * are two threads).  That grant is judged by `voteGrantedAtMs`
     * below, under the same lock.
     * OWNER-ONLY, for the same reason as preVoteTerm above. */
    kraftRunId preVoteVotedFor;
    /* WHEN `votedFor` WAS LAST BOUND TO A CANDIDATE BY A GRANT — the
     * monotonic instant Figure 2's election timeout restarts from
     * ("If election timeout elapses without ... granting vote to
     * candidate: convert to candidate").  Written by the GRANT section,
     * read by the probe CONVERSION's premise test; both are acts of the
     * state's owner, so the word needs no qualifier.  The conversion of
     * a probe whose vote at this term is bound to ANOTHER candidate is
     * declined while this stamp is younger than one minimum election
     * timeout (kraftVoteGrantOwesTimeout, rpc.c); a vote bound to self
     * or to nobody is never judged by it. */
    uint64_t voteGrantedAtMs;
    /* Term when real election was initiated.
     * Used to reject stale vote replies from previous elections.
     * OWNER-ONLY, for the same reason as preVoteTerm above. */
    kraftTerm electionTerm;

    /* Raft Figure 2 persistent-record telemetry.  _Atomic for the same
     * single-writer/multi-reader reason as leaderData.appendSendTotal:
     * stamped only by the election/RPC thread, readable lock-free by
     * embedder STATS threads.
     *
     * termVoteBootLoads counts boot restores that found a PRESENT
     * durable (currentTerm, votedFor) record (virgin stores do not
     * count) — the observable that the durable election record
     * actually round-tripped a restart.
     *
     * votesRefusedByDurableRecord counts RequestVote refusals whose
     * ONLY cause is the boot-restored vote binding: same term, a
     * boot-restored votedFor for a DIFFERENT candidate.  This is the
     * double-vote fork tripwire firing — without the durable record,
     * each of these refusals would have been a second grant in an
     * already-voted term (two leaders committing different entries at
     * the same (term, index)). */
    _Atomic uint64_t termVoteBootLoads;
    _Atomic uint64_t votesRefusedByDurableRecord;

    /* Provenance of the CURRENT in-memory votedFor: true while it was
     * restored from the durable record at boot and has not been
     * re-stamped at runtime.  Cleared by kraftStatePersistTermVote —
     * the funnel every runtime term/vote mutation site calls
     * immediately after mutating — so the flag is true exactly when a
     * refusal is attributable to the restart-surviving record rather
     * than a vote cast in this process lifetime.  Election-thread
     * only (written and read on the RPC/election thread). */
    bool votedForFromBootRestore;

    /* THE FORCED-ELECTORATE INTENT (rpc.h, kraftStateForceConfiguration).
     *
     * A FORCE changes WHO VOTES and nothing else: while armed, every
     * election this state runs — the direct campaign, the probe and its
     * conversion — is counted over `voterIds` alone (a majority of
     * `voterCount`, the joint arms not applied), and the winner's FIRST
     * append at promotion is the CONFIG_FORCED entry: the forced row,
     * whose configuration part is `payload`.
     * Nothing is written before that win.
     *
     * OWNER-ONLY.  Armed (and composed by intersection) by the forced
     * act; read by the tally and the promotion; cleared by the promotion
     * (written or failed) and by the leader install of another node
     * (superseded) — every one an act of the state's owner.  The two
     * buffers are owned here and freed by the clear and the destructor.
     * `refused*` record the last voter of the electorate whose carried
     * log beat this node's (a REPORT, rpc.c), `refusalReportedTerm` the
     * campaign term its line was printed for. */
    struct {
        bool armed;
        kraftTerm armedTerm;
        uint8_t *payload;
        uint64_t payloadLen;
        kraftNodeId *voterIds;
        uint32_t voterCount;
        kraftNodeId refusedBy;
        kraftRpcUniqueIndex refusedLastIndex;
        kraftTerm refusedLastTerm;
        kraftTerm refusalReportedTerm;
    } forcedIntent;

    /* THE LAST FORCED OUTCOME: what became of the intent armed at
     * `armedTerm` (kraftForcedStanding) and, when WRITTEN, the forced
     * entry's (index, term).  OWNER-WRITTEN UNDER `logReadLock` and read
     * under it from any thread (kraftStateForcedOutcomeRead), so a
     * reader sees one consistent record: the embedder's record drain
     * runs on its own maintenance thread.  Only a fresh arm overwrites a
     * terminal outcome; the library moves CAMPAIGNING to WRITTEN, FAILED
     * or SUPERSEDED and nothing else. */
    struct {
        uint8_t standing;
        kraftTerm armedTerm;
        kraftRpcUniqueIndex index;
        kraftTerm term;
    } forcedOutcome;
} kraftVote;

#define KRAFT_VOTE(state) ((state)->vote)
/* The vote binding's memory half.  Reads and writes are ordinary
 * `_Atomic` accesses (sequentially consistent); every DECISION taken
 * over this word is one act of the state's owner with the term store
 * and the durable write. */
#define KRAFT_VOTED_FOR(state) ((state)->vote.votedFor)

/* ── THE BALLOT WORD's ENCODING ──────────────────────────────────────
 *
 * One `uint64_t` per peer per round kind, on the peer's own
 * `kraftNode` (see `preVoteBallot` / `voteBallot`).  ZERO means "no
 * ballot since the owner's reset", so the term is stored PLUS ONE and
 * a stored word is never zero.
 *
 *   bits 0..61  the granter's declared term + 1
 *   bit  62     the granter's frame carried the joint START
 *   bit  63     unused
 *
 * THE JOINT BIT IS A READING, NEVER A COUNTING CONDITION.  It is a fact
 * about the FRAME (`kraftRpcHasJointConsensusStart` compares the
 * granter's declared log length against this state's joint start
 * index), not about membership — so the fold cannot re-derive it and
 * the transport evaluates it at stamp time and carries the answer.
 * The fold credits a grant by the granter's MEMBERSHIP alone: in the
 * JOINT phase any member of C_new counts toward C_new's majority and
 * any member of C_old toward C_old's, a member of both in both
 * (INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY, rpcCandidate.c at
 * `electionTallyApproved_`).  Raft counts any C_new member's grant;
 * requiring the bit as well would be stricter than Raft, a liveness
 * cost with no safety return, because the grant already required the
 * candidate's log to be at least as up to date as the granter's.
 *
 * THE CANDIDATE'S OWN BALLOT HAS NO FRAME, so its owner evaluates the
 * SAME predicate against its OWN log at the stamp site
 * (`electionSelfBallot_`, rpcCandidate.c), so the reading means the
 * same thing for every ballot in the round.  It decides nothing:
 * INV-ELECTION-SELF-BALLOT-COUNTS-IN-THE-DECIDING-SET holds because
 * the fold counts self by membership like every other voter.
 *
 * WHY THE TERM IS IN THE WORD.  Dropping it and relying on the reset
 * alone would re-admit a PREVIOUS election's grant that lands after the
 * new round's reset — precisely the ballot `rpc->term != electionTerm`
 * exists to reject, and precisely the Election Safety violation this
 * work closes.
 *
 * A term ABOVE `KRAFT_BALLOT_TERM_MAX` FAIL-STOPS at the stamp site:
 * the ballot is refused, `cluster.kraft.vote.tally_overflow_failstop_total`
 * moves (MUST STAY ZERO) and one `[KRAFT-INTEGRITY]` line names the
 * term.  NEVER a truncation — a truncated term is a ballot counted in a
 * round it does not belong to, which is the very defect this encoding
 * is part of repairing. */
#define KRAFT_BALLOT_TERM_MASK ((UINT64_C(1) << 62) - UINT64_C(1))
#define KRAFT_BALLOT_JOINT_START_BIT (UINT64_C(1) << 62)
#define KRAFT_BALLOT_TERM_MAX (KRAFT_BALLOT_TERM_MASK - UINT64_C(1))
#define KRAFT_BALLOT_PRESENT(b) (((b) & KRAFT_BALLOT_TERM_MASK) != 0)
#define KRAFT_BALLOT_TERM(b) (((b) & KRAFT_BALLOT_TERM_MASK) - UINT64_C(1))
#define KRAFT_BALLOT_JOINT_START(b) (((b) & KRAFT_BALLOT_JOINT_START_BIT) != 0)

/* THE CAMPAIGN HAS NO TRANSIENT REFUSAL.  The vote binding is one act of
 * the state's owner — the campaign, every grant and every term adoption
 * run on it — so `kraftRpcRequestVote`'s `false` is always STRUCTURAL (a
 * learner, the learner rule, a persist failure): the owner pass drains
 * the intent once and a refused one is dropped, counted. */
/* THE ANNOUNCED PARTICIPATION LEVEL — VOTE's sub-level.
 *
 * `lastContact` answers "did a frame arrive"; it cannot answer "will
 * this peer grant a vote, campaign, or advance its matchIndex",
 * because a node that has stood itself down keeps answering
 * heartbeats.  Conflating the two is what made a stood-down node read
 * as SILENT and handed every consumer of contact a wrong conclusion.
 *
 * So participation is ANNOUNCED, by the peer, on every frame it sends
 * — a level, never a Boolean derived from silence. */
typedef enum kraftParticipation {
    KRAFT_PARTICIPATION_ACTIVE = 0,
    KRAFT_PARTICIPATION_PAUSED = 1,
} kraftParticipation;

typedef struct kraftNode {
    kraftConsensus consensus;
    /* IDENTITY — WRITE-ONCE, DECLARED.  clusterId, nodeId and runId are
     * written exactly once, BEFORE the node is published into any node
     * set, and nothing in the tree writes them after publication:
     *   - self, embedder peers and harness peers: at construction, by
     *     the constructing thread (kraftNodeAllocateSelf, the embedder's
     *     and the harness's peer registration), and every one of them
     *     writes runId == nodeId — a runId is a node id under another
     *     name, and every in-tree sender fills the wire runId from self.
     * 0 is the UNSET sentinel for both nodeId and runId: a calloc'd
     * node reads 0 until its one write.  Every later access is a READ, from any
     * thread class (the transport loop, the tick, worker threads, STATS
     * repliers), and needs no synchronization: a value fixed before publication
     * is visible to every thread that can reach the pointer, because the
     * publication itself (the set insert under the membership critical
     * section, or the arena's release) is the edge that hands the
     * pointer over.  Plain types are therefore correct.  A future writer
     * after publication would need the membership critical section AND
     * an atomic type — do not add one without both. */
    kraftClusterId clusterId;
    kraftNodeId nodeId;
    kraftRunId runId;
    /* OWNERSHIP.  Writer: the state's owner, and only it —
     * kraftRpcProcess stamps this on every inbound frame, with the frame's
     * INTAKE instant (kraftRpc.intakeUs; now when unstated), raising it
     * only, and it runs on the owner (the transport loop routes every
     * inbound frame to its
     * group's owner and processes none); the follower's leader-contact
     * restamp in the same function is the same thread.  Readers: the
     * peer-liveness oracles (kraftNodeSilenceMs, kraftQuorumSurveyContact,
     * the leader's cut fence kraftLeaderCutFenceIndex) from embedder
     * worker threads, the kraft processing thread, inter-node read
     * workers, the group's owner and the adapter tick, plus the STATS
     * peer-row builder.  Order: RELEASE on the
     * stamp, ACQUIRE in the oracles — a silence verdict is a DECISION (it gates
     * check-quorum and every "is this peer gone" report), so it must not be
     * assembled from a stamp published without an edge — and RELAXED for
     * observability. */
    _Atomic kraftTimestamp lastContact;
    /* What this peer ANNOUNCED on its most recent frame.  Stamped
     * beside `lastContact` in kraftRpcProcess, from the frame's own
     * flag, on EVERY frame — request and reply alike — so a request
     * from a paused node can never flap the view back to ACTIVE.
     * ACTIVE for a node nothing has been heard from, because "no
     * evidence" is not "announced paused"; the distinction a consumer
     * needs there is carried by `lastContact`.
     *
     * OWNERSHIP.  Writer: the state's owner, sole, beside `lastContact`
     * (kraftRpcProcess, on the owner).  Readers: kraftNodeParticipation
     * from embedder worker threads, the kraft processing thread,
     * inter-node read workers and the group owner's pass that serves
     * forwarded proposals (the embedder's src/cluster/forward.c); the
     * STATS peer-row builder.  Order: RELEASE on the stamp, ACQUIRE in
     * kraftNodeParticipation (a PAUSED announcement withholds a vote and
     * is read as a decision),
     * RELAXED for observability. */
    _Atomic kraftParticipation participation;
    /* THE PEER'S APPLY WINDOW, as its most recent frame announced it
     * (KRAFT_RPC_FLAG_APPLY_WINDOW_FULL): true while that peer withholds
     * acceptance of further appends — its apply window is full, its
     * committed prefix is held by the committed-conflict disposition,
     * which no entry releases, or an install is applying (its hook's
     * store work is still running).  Same writer, same frame and same
     * orders as `participation` above; read by the leader's catch-up
     * reply arms and its drive, which ship such a peer nothing until a
     * frame clears it. */
    _Atomic bool applyWindowFull;
    /* Highest term this peer has ever declared to us, on ANY inbound
     * RPC (requests, replies, pre-votes alike).  Stamped beside
     * lastContact in kraftRpcProcess.
     *
     * Raft has no proactive way to notice that OUR term has run away
     * from the cluster's: its only downward-term mechanism is learning
     * a HIGHER term from someone else, which by definition never fires
     * for the node that already holds the highest.  A node whose
     * outbound is broken campaigns forever — nobody hears its
     * higher-term RequestVotes, so nobody adopts, so nobody ever
     * teaches it anything — and the two facts that would reveal this
     * (our term, and the cluster's) were never held side by side.
     * This field is the second one.
     *
     * Single-writer (the RPC receive path) / multi-reader (the tick
     * evaluator), so atomic with relaxed ordering — the same
     * discipline the per-peer leaderData send counters use.  It is
     * strictly an OBSERVATION: nothing in the consensus path reads it,
     * so a stale or missed sample can only delay a diagnostic, never
     * affect a decision. */
    _Atomic uint64_t lastObservedTerm;
    /* THIS PEER'S BALLOT IN THE ROUND THIS STATE'S ELECTION OWNER IS
     * RUNNING — one slot per peer per round kind
     * (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER, above `kraftVote`).
     *
     * OWNERSHIP.  Plain owner fields: written by the state's owner (one
     * store per reply frame, into the slot of the peer the frame came
     * from; the ROUND RESET that zeroes them; the admission reset) and
     * read by the same owner inside the fold.  A second reply from the
     * same peer in the same round supersedes the first, which is
     * CORRECT here (a voter has one vote).
     *
     * ZERO = no ballot since that reset.  Zero at creation (the node
     * allocator's calloc) and re-zeroed on ADMISSION to a verified set
     * (`kraftNodeForceVerify`), so a re-admitted peer cannot carry a
     * ballot from an earlier membership stint into a round at the same
     * term.  Encoding and its fail-stop: KRAFT_BALLOT_* above. */
    uint64_t preVoteBallot;
    uint64_t voteBallot;
    struct kraftClient *client;
    /* status — TWO WRITERS, OWNER-ONLY READERS, DECLARED.  VERIFIED is
     * written at construction (embedder and harness peers), or by
     * kraftNodeForceVerify inside the membership section that seats the
     * node.  Its readers
     * (kraftNodeDetach, the membership view build) run on the owner
     * inside a section, so no reader races a write.
     *
     * isOurself — WRITE-ONCE, DECLARED: set true for self by the
     * constructing thread before publication, never written after it;
     * read from any thread class without synchronization, by the same
     * publication-edge argument as the identity triple above.  Plain
     * types are correct. */
    kraftNodeStatus status;
    bool isOurself; /* local node: never a send target. */
    /* THIS NODE'S ROLE IN EACH RUN, indexed by kraftMemberRun.  A
     * member of both runs of a promotion round is a LEARNER in C_old
     * and a VOTER in C_new at the same instant, so one field could not
     * hold it.  `role[r]` is meaningful only while the node is in run
     * r's vec; it is written INSIDE the membership section by the seat
     * funnel (kraftNodeSeat), by the END's finalize and the genesis
     * fold (`role[OLD] = role[NEW]` over C_new before the swap) and by
     * the END undo (the record's prior roles).  The zero value is
     * VOTER, so a node seated by a push that names no role is a voter.
     * ITS READER IS THE SECTION'S OPENER: a plain word with one writer
     * thread at a time.  Any other thread asks kraftNodeIsVoter, which
     * answers it from a published view's rows and never loads this
     * word. */
    kraftMemberRole role[KRAFT_MEMBER_RUNS];
    /* THE MEMBER'S TRANSPORT ENDPOINT as the configuration entry stated
     * it (`host:port` bytes, empty when no entry stated one), written
     * by kraftNodeSeatRecord inside the membership section and copied
     * into the view row, so a builder carries it into the next
     * configuration and the embedder registers its transport peer from
     * the entry rather than from a row of its own. */
    char endpoint[KRAFT_MEMBER_ENDPOINT_LEN];
    /* THE LIFETIME REFERENCE to this node's client, set ONCE by
     * kraftNodeNew and released ONCE by kraftNodeFreeMemory.  Separate
     * from `client`, which is the ROUTING handle a detach NULLs so a
     * stale walker sends nothing: before this field the detach's NULL
     * was also the node's only reference, and every detached client
     * (and its receive buffer) leaked. */
    struct kraftClient *ownedClient;
    /* Set by the arena park; a second park is refused (idempotent).  A
     * parked node is in no membership vec and no known-peers row, so no
     * frame resolves it and no leader install meets it.  Owner-private:
     * every park is the owner's act. */
    bool parked;
} kraftNode;

/* Reference to a timer for each node to track hearbeats, election
 * timeouts, etc. */
typedef void kraftNodeTimer;

struct kraftState;
struct kraftClient;
struct kraftRpc;
struct kraftSnapshotBound;

/* What the receiver's install hook (`internals.snapshot.install_apply`)
 * says about the payload it was handed; contract at the slot. */
typedef enum kraftInstallApplyOutcome {
    KRAFT_INSTALL_APPLY_REFUSED = 0,
    KRAFT_INSTALL_APPLY_DONE,
    KRAFT_INSTALL_APPLY_PENDING,
} kraftInstallApplyOutcome;

/* ── INV-A-LOG-POSITION-IS-ITS-PREFIX: THE LOG'S CHAIN DIGEST ───────────
 *
 * A log position is named by (index, term, digest), where
 *
 *     digest_i = XXH64(LE64(i) ‖ LE64(term_i) ‖ LE64(cmd_i) ‖ LE64(ph_i),
 *                      seed = digest_{i-1})
 *
 * over one 32-byte tuple of fixed-width little-endian fields, with
 * digest_0 = KRAFT_LOG_CHAIN_SEED and ph_i the entry's PAYLOAD HASH by the
 * durable store's own rule (kraftLogChainPayloadHash): 0 for a NULL or
 * empty payload, else XXH64(bytes, len, 0) — never the hash of the empty
 * string, which no store row of a payload-less entry (its hash column is
 * NULL) could reproduce at a boot fold.  A result of 0 is stated as 1, so
 * 0 means NOT STATED wherever a digest travels: on the wire
 * (kraftRpc.previousDigest), in a bound record (a SEAT states none), and
 * in a chain whose seed was never stated (every digest folded from an
 * unstated one is unstated).  No length is folded: the payload hash
 * already separates lengths.
 *
 * DETERMINISM (PD-1).  Every input is a fixed-width field of the entry
 * itself, never a node-local fact, so two nodes that hold one entry
 * sequence compute one digest sequence.  Hence NO FALSE POSITIVE: a
 * mismatch at index i proves the two sequences differ at some index at
 * or below i (the seed carries every predecessor).  A false negative needs
 * a 64-bit collision at every compared index after the fork; the wire is
 * separately authenticated, so a forger is out of scope.
 *
 * BOUND-INDEPENDENCE (PD-5).  The digest at a CUT bound is the chain's
 * value there, STATED by whoever made the bound: the compactor states its
 * own chain's value at the cut (kraftStateCutCapture), an installer the
 * producer's (the install frame's previousDigest, recorded at the level's
 * rise), a boot the record it wrote.  By induction over those statements
 * every stated digest is the chain folded from index 1 over the stating
 * member's log, so two members cut at different indices compute one
 * digest at every index both hold.  A SEAT states 0 and is never a seed:
 * it refuses every frame until an install, which states the producer's
 * digest, turns it into a CUT. */
#define KRAFT_LOG_CHAIN_SEED UINT64_C(0x6b72616674636831)

/* ph_i by the store's rule: 0 when `data` is NULL or `len` is 0, else
 * XXH64(data, len, 0) — bit for bit the store's `args_xxh64` bind. */
uint64_t kraftLogChainPayloadHash(const void *data, uint64_t len);

/* digest_i from digest_{i-1} (`previous`, which must be stated: non-zero)
 * and the entry's (index, term, cmd, ph).  THE ONE DEFINITION: kraft's
 * append, the follower's decode loop, the boot fold and every embedder
 * that folds the chain from its own rows call this and nothing else.
 * Never returns 0. */
uint64_t kraftLogChainDigest(uint64_t previous, kraftRpcUniqueIndex index,
                             kraftTerm term, uint64_t cmd,
                             uint64_t payloadHash);

/* One position of the chain's per-index vector: the entry's term and its
 * chain digest. */
typedef struct kraftLogChainPosition {
    kraftTerm term;
    uint64_t digest;
} kraftLogChainPosition;

/* One row handed to the chain's fold (persistState.loadPayloadHashes):
 * the row's index, term, command tag and payload hash by
 * kraftLogChainPayloadHash's rule.  False stops the walk. */
typedef bool (*kraftLogPositionRowFn)(void *ctx, kraftRpcUniqueIndex index,
                                      kraftTerm term, uint64_t cmd,
                                      uint64_t payloadHash);

/* THE EMBEDDER'S TRANSPORT.  Returns the SEND OUTCOME: true when the
 * frame was taken (queued or written), false when the transport refused
 * it.  The library carries the outcome up through kraftRpcSendSingle, so
 * a request sender that parks a reply waiter can answer a refused send at
 * once instead of riding its budget. */
typedef bool(kraftSendRpcFn)(struct kraftState *ks, struct kraftRpc *rpc,
                             uint8_t *buf, uint64_t len, kraftNode *node);

/* THE DATA APPLY'S VERDICT (contract at `internals.data.apply`).  Three
 * values because a hold has two resumption shapes: a refusal with no
 * completion edge, re-probed on the apply pass budget's cadence, and a
 * hold the embedder releases on its own edge, which arms nothing. */
typedef enum kraftApplyVerdict {
    KRAFT_APPLY_HELD_TRANSIENT = 0,
    KRAFT_APPLY_APPLIED = 1,
    KRAFT_APPLY_HELD_EDGE = 2,
} kraftApplyVerdict;

typedef struct kraftInternals {
    struct {
        kraftSendRpcFn *sendRpc;
    } rpc;
    struct {
        bool (*begin)(struct kraftState *state, char *listenIP, int listenPort);
    } server;
    /*
    struct {
        bool (*logAppend)(struct kraftState *state, kraftTerm term,
                kraftRpcUniqueIndex index, kraftRpc *rpc);
        bool (*logCompact)(struct kraftState *state);
    } entriesLog;
    */
    struct {
        void (*timeout)(struct kraftState *state, void *data);
    } callbacks;
    struct {
        bool (*encodeRpc)(const struct kraftState *state,
                          const struct kraftRpc *rpc, uint8_t **buf,
                          uint64_t *len);
        void (*freeRpc)(void *buf);
        kraftProtocolStatus (*populateRpcFromClient)(struct kraftState *state,
                                                     struct kraftNode *node,
                                                     struct kraftRpc *rpc);
    } protocol;
    struct {
        /* Called once per member record after the fold has seated
         * every member the entry names (a START at append, a whole
         * configuration, the boot reconstruct, a bound or an install).
         * The embedder opens or re-arms its transport to the member; it
         * cannot change the configuration.  A member no transport
         * reaches is still a member.  Never called for an entry the
         * fold refused.  Optional. */
        void (*connectOutbound)(struct kraftState *state,
                                const struct kraftMemberRecord *member);
    } network;
    struct {
        bool (*vote)(struct kraftState *state);
        void (*sendHeartbeat)(struct kraftState *state);
        /* Optional event-driven leader-change notify.  Fires AFTER
         * the promotion BARRIER in kraftRpcPromoteToLeader — the role
         * flip, the fresh-stint cancel, the log-tail read and the
         * §5.4.2 current-term no-op append, all one act of the state's
         * owner, complete before this fires — with the new leader's
         * nodeId + term.  Embedders use this to synchronously publish
         * leadership state (e.g., a leader-hint emit on the embedder's
         * info bus) so cluster routing tables update immediately instead
         * of waiting for the next periodic republish tick.  Publishing
         * BEFORE the barrier aimed forwarded read-modify-writes at a
         * leader that could not yet commit anything, and the client
         * entry so aimed became the term's first entry.  NULL = no
         * embedder interest, fast-path skip.
         *
         * Threading: fires inline on whichever thread runs the
         * election state machine (kraft worker/tick thread), with NO
         * kraft lock held — a callback MAY submit (the runner's
         * barrier pin does, to place a client entry provably behind
         * the no-op); it must still return promptly. */
        void (*on_leader_change)(struct kraftState *state,
                                 kraftNodeId new_leader_id, kraftTerm new_term);
        /* Fires when THIS state's term ADVANCES: adopting a higher
         * remote term (both the AppendEntries/reply and RequestVote
         * adoption paths) AND the candidate self-increment — every
         * term advance in the tree, so an embedder binding handles to
         * a term sees every edge.  Always after the new term is
         * durably persisted and before role dispatch processes the
         * triggering RPC (for the self-increment: before any
         * RequestVote leaves this node).  This is the edge
         * where any entry this node appended as leader of an OLDER
         * term becomes at-risk of truncation by the new term's chain —
         * the embedder resolves its pending commit-await handles armed
         * under older terms HERE, strictly before a truncating apply
         * at the same indexes could satisfy a bare index comparison
         * with a DIFFERENT entry's arrival.  NULL = no embedder
         * interest, fast skip.
         *
         * Threading: inline on the RPC-processing thread; MUST NOT
         * re-enter kraft submit/append surface. */
        void (*on_term_adopted)(struct kraftState *state, kraftTerm new_term);
    } election;
    struct {
        /* Fires on the REQUESTER node when a forwarded ReadIndex reply
         * arrives from the operand shard's leader (KRAFT_RPC_READ_INDEX_RESP).
         * The embedder resolves the matching pending await (by requestId) and
         * wakes the parked worker.  NULL = no embedder interest, fast skip.
         *
         * Threading: fires inline on whichever thread runs the kraft RPC
         * ingress (recv thread); MUST NOT re-enter kraft submit/append.
         *
         * `responderTerm` is the RESPONDER's own consensus term at the
         * instant it answered.  A certificate is a claim about a
         * leadership view, so the view has to travel with it: without
         * the term a requester that has itself moved to a HIGHER term
         * cannot tell a fresh confirmation from one minted by a leader
         * the cluster has already replaced.  The requester refuses
         * one-sided — a term below its own is provably superseded, a
         * term at or above it is at least as fresh as the requester.
         *
         * `responderRoundId` is the id of the RESPONDER'S OWN round
         * that produced this certificate.  It travels for ATTRIBUTION:
         * a second reply naming a DIFFERENT round of the responder's
         * is a responder answering one round twice (or an id
         * collision), which the requester counts rather than resolves
         * on.  0 when the responder stated none — every refusal does,
         * because a refusal carries no certificate and there is
         * nothing to attribute. */
        void (*on_read_index_resp)(struct kraftState *state, uint64_t requestId,
                                   kraftRpcUniqueIndex readIndex, bool success,
                                   uint64_t responderTerm,
                                   uint64_t responderRoundId);
    } readIndexForward;
    struct {
        /* Fires on the REQUESTER node when a forwarded write-proposal
         * reply arrives from the group leader
         * (KRAFT_RPC_PROPOSAL_FORWARD_RESP).  The embedder resolves
         * the matching pending await (by requestId) and wakes the
         * blocked submitter.  `first`/`last` are the kraft-assigned
         * index range when success=true (the requester gates its own
         * local commit+apply wait on `last`); both 0 on refusal.
         * NULL = no embedder interest, fast skip.
         *
         * Threading: fires inline on whichever thread runs the kraft
         * RPC ingress (recv thread); MUST NOT re-enter kraft
         * submit/append. */
        void (*on_proposal_resp)(struct kraftState *state, uint64_t requestId,
                                 kraftRpcUniqueIndex first,
                                 kraftRpcUniqueIndex last, kraftTerm term,
                                 bool success);
    } proposalForward;
    struct {
        /* THE EMBEDDER'S ADMISSION OF ONE LEADER APPEND, asked at the MINT
         * POINT of both leader append funnels — kraftSubmitImpl (the
         * local submit, and the owner's run of a posted one) and
         * kraftRpcLeaderSendRpcCustomV2Ex (once per source entry: the
         * forwarded proposal) — before an index is minted.  `bytes` /
         * `len` are the entry's payload exactly as it would be appended.
         * False refuses the WHOLE submit, nothing minted and nothing
         * appended, under KRAFT_SUBMIT_REFUSAL_ADMISSION.
         *
         * Called ONLY on the state's owner, in the frame that appends: the
         * owner is the state's single writer of appends, so no other
         * append interleaves between the answer and the append it admits.
         * The hook reads and writes only owner-held fields; it may record
         * what it admitted (the answer is final in that frame).  MUST NOT
         * re-enter kraft submit/append.  NULL = admit everything: one NULL
         * test per submit. */
        bool (*admit)(struct kraftState *state, const uint8_t *bytes,
                      size_t len);
    } submit;
    struct {
        /* THE HEARTBEAT SLOT'S CONTRACT.  kraft calls START at
         * promotion, STOP at every departure and at every campaign, and
         * AGAIN at every exit of the heartbeat pass that leaves the state
         * leading (kraftRpcSendHeartbeat), a withheld check-quorum
         * verdict's included; neither entry traffic nor read rounds move
         * it (a round's confirming broadcast is kraftReadIndexConfirmArmed,
         * which is no heartbeat).  AGAIN on an armed one-shot slot
         * re-draws its due from now, so a one-shot slot (the fire consumes
         * it) is always re-armed while the state leads; a periodic slot
         * may treat AGAIN as a no-op or as a phase restart.  Every call is
         * made on the state's owner.
         *
         * THE ELECTION AND BACKOFF SLOTS EXPIRE ON THE INTAKE CLOCK
         * (clock.intakeUs): an embedder that queues frames fires them only
         * once its intake has passed their due, never on now alone, so a
         * current-term AppendEntries still waiting in its queue is the
         * restart Figure 2 owes the slot, not a campaign against a live
         * leader. */
        bool (*leaderContactTimer)(struct kraftState *state,
                                   kraftTimerAction timerAction);
        bool (*heartbeatTimer)(struct kraftState *state,
                               kraftTimerAction timerAction);
        bool (*electionBackoffTimer)(struct kraftState *state,
                                     kraftTimerAction timerAction);
    } timer;
    /* THE CLOCK.  Every time kraft reads — peer contact, check-quorum,
     * ReadIndex and forwarded-read ages, transfer and hold deadlines, the
     * election path, the apply pass budget and its re-drive, cadence
     * witnesses — is read through kraftStateNowUs / kraftStateNowMs, which
     * call `nowUs(ctx)`.  NULL (the default) is datakit's monotonic clock
     * (timeUtilMonotonicUs).  Under an installed (simulated) clock, work
     * that takes time must advance that clock for budgets to see it.
     *
     * AN EMBEDDER WITH ITS OWN MONOTONIC CLOCK INSTALLS IT here on every
     * state it builds, rather than comparing two clocks.  The choice also
     * chooses what time spent suspended means: datakit's default pauses
     * in macOS system sleep (mach_absolute_time), while CLOCK_MONOTONIC
     * counts it, so a leader resumed after a sleep sees the time pass and
     * its check-quorum and hold windows expire as if it had been
     * partitioned.
     *
     * MONOTONIC, PROCESS-LOCAL.  No value read from it is put on the wire
     * as a time or compared against a peer's: the AppendEntries
     * `timestamp` is a send SEQUENCE, not a clock.  So a wall-clock step
     * (NTP, a VM resume, a manual set) changes no decision.
     *
     * An embedder that compares its own readings against kraft's stamps
     * (e.g. the per-peer send records) reads kraftStateNowUs, never its own
     * CLOCK_MONOTONIC: on macOS datakit's clock is mach_absolute_time, which
     * pauses in system sleep while CLOCK_MONOTONIC does not.
     *
     * A simulator or test installs a virtual clock here before
     * kraftStateInitRaft and advances it itself. WRITE-ONCE before the
     * state's threads start; `nowUs` must be callable from every thread that
     * calls into kraft, and must never go backwards. */
    struct {
        uint64_t (*nowUs)(void *ctx);
        void *ctx;
        /* THE INTAKE CLOCK (INV-SILENCE-READS-THE-INTAKE-CLOCK): an
         * instant, on nowUs's clock, before which every frame the
         * embedder has taken in for `state` has been handed to
         * kraftRpcProcess.  A frame inside its own kraftRpcProcess has
         * been handed over: a clock that counts a frame only once its
         * processing returns reads, inside that frame, the instant of the
         * frame before it (after an idle spell, the last one before the
         * spell), and the §9.6 refusal of the pre-vote that frame carries
         * would read a long-gone leader as fresh.  Every silence the
         * library judges — a peer's
         * (check-quorum, kraftNodeSilenceMs, the cut fence), the
         * leader's (the §9.6 refusal, kraftStateLeaderHeard) and a vote
         * grant's age — is this instant minus a stamp, never now minus a
         * stamp: a frame still waiting in the embedder's queue counts as
         * heard, and a queue can delay a verdict of silence but never
         * produce one.  It is per state: frames taken in for another
         * state never hold it back.  It need not be monotone (a frame
         * taken in after an idle spell may lower it to the newest
         * handed-over frame's instant): every reader takes it as one
         * instant, and a lower one only lowers a silence.  NULL (the
         * default) reads nowUs: an embedder that hands every frame over
         * as it arrives has no queue to account for.  Callable from any
         * thread; the library clamps it to now. */
        uint64_t (*intakeUs)(const struct kraftState *state, void *ctx);
    } clock;
    struct {
        /* state is the kraftState whose log entry is being applied;
         * recover the embedder via state->adapterState.
         *
         * RETURNS the verdict (kraftApplyVerdict, above the struct):
         * APPLIED iff the entry was DURABLY applied to the embedder's state
         * machine.  Either HELD verdict means the index is NOT consumed:
         * kraftApplyCommitted rolls lastApplied back and stops, exactly like
         * the kvidxRead-miss hold, so "committed" and "durably applied" stay
         * inseparable (the #1317 replication-apply gap).
         *   HELD_TRANSIENT — a refusal with no completion edge (a sink not
         *     yet up, a storage refusal): the re-drive clock is armed at the
         *     apply pass budget's cadence.
         *   HELD_EDGE — the embedder has REGISTERED a re-drive of this state
         *     on its own release edge: nothing is armed, and the embedder's
         *     edge drives kraftUpdateCommitIndex on the state's owner.
         * A callback that cannot fail simply returns APPLIED. */
        kraftApplyVerdict (*apply)(struct kraftState *state, const void *data,
                                   const uint64_t len);
        /* Optional apply hook for a committed FORCED CONFIGURATION entry
         * (KRAFT_STORAGE_CMD_CONFIG_FORCED).  The entry's membership effect
         * took place when it was folded, at its append; this hook hands
         * the embedder the entry's ROW (rpc.h, THE FORCED ROW: read it
         * with kraftForcedRowRead) at its apply, so an effect the embedder
         * derives from the members the entry LEFT OUT is installed at the
         * entry's own index, once per log, in index order, on every node
         * that applies it.  `row` is this apply's own copy, valid for the
         * call.
         *
         * RETURNS the same verdict as `apply`, with the same hold: either
         * HELD verdict leaves the index unconsumed (lastApplied rolled
         * back, no notify_applied, no materialized store, the apply loop
         * stopped), HELD_TRANSIENT arming the re-drive clock and HELD_EDGE
         * nothing.  It runs BEFORE notify_applied(idx) and before the
         * materialized store of idx, on the thread that runs the apply
         * loop, under the no-reentry contract of notify_applied.  It is
         * NOT called for an index an install or a boot covers without
         * applying it.  NULL means "no embedder interest": the entry only
         * advances the commit position. */
        kraftApplyVerdict (*apply_forced)(struct kraftState *state,
                                          kraftRpcUniqueIndex idx,
                                          const uint8_t *row, size_t len);
        /* Optional post-apply notify hook.  Fires AFTER `apply`
         * returns, with the kraftRpcUniqueIndex (== lastApplied)
         * of the entry just applied.  Embedders that gate a reply
         * path on commitIndex+apply (synchronous persist-before-
         * reply semantics) install this to wake their per-
         * submission completion handles.  NULL means "no
         * embedder interest" — fast path skips the call.
         *
         * Threading: fires inline on whatever thread runs the
         * apply loop (in kraft itself this is the cluster's
         * dispatch thread for RAFT mode and the submitter's
         * own thread for STANDALONE mode).  The hook MUST NOT
         * call back into kraft's submit/append surface (re-
         * entrancy is undefined).
         *
         * A RANGE kraft completes without per-index effects (an
         * install's covered prefix, a standalone writer's range of
         * LOCAL_INDEX rows) reports ONE edge at its last index, here
         * and in notify_materialized alike: `idx` is an applied-
         * through watermark, never a promise that each index below
         * it was reported on its own. */
        void (*notify_applied)(struct kraftState *state,
                               kraftRpcUniqueIndex idx);

        /* Optional post-MATERIALIZATION notify hook.  Fires AFTER the
         * release store of state->materializedIndex at the apply
         * loop's completing-iteration tail — i.e. strictly after the
         * embedder apply's effects (WAL append + apply-mailbox
         * enqueue) are irrevocably in flight AND the cross-thread-
         * readable frontier has been published.  This is the wake
         * edge for embedder waiters whose predicate is an acquire
         * load of materializedIndex (the "store watermark, THEN
         * sweep waiters" ordering that makes arm-with-check parking
         * race-free): like notify_applied it fires for control
         * indices too (NOOP_ON_ELECTION / JOINT_CONSENSUS /
         * LOCAL_INDEX), whose M advance can satisfy a waiter no data
         * event ever would.  Same threading + no-reentry contract as
         * notify_applied.  NULL means "no embedder interest". */
        void (*notify_materialized)(struct kraftState *state,
                                    kraftRpcUniqueIndex idx);

        /* Optional readIndex-confirmation notify.  Fires from
         * kraftReadIndexProcess AFTER its walk of the pending reads,
         * whenever >=1 pending read newly confirmed —
         * the wake edge for embedder waiters parked on "readIndex
         * not yet quorum-confirmed" (level-triggered: the woken
         * waiter re-polls its own handle).  Same threading +
         * no-reentry contract as the hooks above.  NULL = no
         * embedder interest. */
        void (*notify_read_confirmed)(struct kraftState *state);

        /* Optional match-index-advance notify.  Fires from the
         * leader's AppendEntries-ack handler AFTER a voter's
         * `consensus.leaderData.matchIndex` has been advanced — the
         * wake edge for embedder waiters whose predicate is "every
         * voter has replicated through index N" (synchronous
         * replication barriers, operator convergence verbs).  Carries
         * the advanced peer's node id and its new matchIndex for
         * attribution; the waiter's own predicate re-reads the full
         * voter set, so this is a level-triggered hint, never the
         * value the waiter acts on.  Same threading + no-reentry
         * contract as the hooks above.  NULL = no embedder
         * interest — the fast path skips the call. */
        void (*notify_match_advanced)(struct kraftState *state,
                                      kraftNodeId peer,
                                      kraftRpcUniqueIndex matchIndex);

        /* Optional store-visible-advance notify.  Fires from the same
         * ack handler AFTER a peer's `leaderData.visibleIndex` has been
         * advanced — the wake edge for waiters whose predicate is
         * kraftEveryVoterVisible(N) (the every-voter acknowledgement
         * level).  Level-triggered hint, same attribution, threading and
         * no-reentry contract as notify_match_advanced.  Also fired on a
         * leader with its OWN node id, by kraftStateReportVisibleAdvance,
         * when the embedder reports its own frontier's advance (the self
         * term of that predicate).  NULL = no embedder interest. */
        void (*notify_visible_advanced)(struct kraftState *state,
                                        kraftNodeId peer,
                                        kraftRpcUniqueIndex visibleIndex);

        /* Optional stepped-down notify.  Fires ONCE from the one
         * step-down funnel (kraftStepDownToFollower) after this state
         * has become a FOLLOWER and retired its stint's transfer marker
         * and read rounds — the wake edge for waiters whose predicate
         * reads this state's LEADER records (kraftEveryVoterVisible):
         * a deposed leader's records stop advancing, so such a waiter
         * must answer from the step-down rather than from a clock.  Not
         * fired for a candidate or follower that was never leading
         * (the funnel returns early for a follower; a candidate's
         * step-down fires it — its waiters, if any, read nothing
         * stale).  NOT fired by the second departure funnel: a leader
         * that an END's commit removes or demotes leaves leadership
         * inline, inside the commit funnel, and its waiters are reached
         * by that commit's applied notify (the view is published first)
         * and, for a removed member, by notify_self_removed.  Same
         * threading + no-reentry contract as the hooks above; the caller
         * may be the transport loop or the tick.
         * NULL = no embedder interest. */
        void (*notify_stepped_down)(struct kraftState *state);

        /* Optional self-removed notify.  Fires ONCE at the
         * joint-consensus finalization that leaves SELF out of the
         * new voter configuration — the moment after which this
         * state will never again deliver applied-index notifies for
         * committed data (it is no longer a voter and stops
         * receiving the group's AppendEntries).  Embedders holding
         * per-entry bookkeeping keyed on this state's apply stream
         * (speculative-fold records, waiters) must resolve it here;
         * left pending it can never resolve through the normal
         * transitions.  Same threading + no-reentry contract as the
         * hooks above.  NULL = no embedder interest. */
        void (*notify_self_removed)(struct kraftState *state);
    } data;
    struct {
        /* Raft Figure 2 "Persistent state on all servers": currentTerm
         * and votedFor MUST be updated on stable storage BEFORE
         * responding to RPCs.  kraft keeps them in memory
         * (self->consensus.term / vote.votedFor); these slots give them
         * a durable home.  REQUIRED on any state run as a raft: with
         * saveTermVote NULL, kraftStatePersistTermVote FAIL-STOPS
         * (counted on kraftTermVotePersistNoHookTotal) and the node
         * grants no vote and starts no candidacy, because "recorded"
         * has no true reading when there is nowhere to record.  A store
         * that is merely in memory is a legitimate home — the contract
         * is that a write which lands can be read back and a write that
         * cannot land can say so.
         *
         * saveTermVote fires AFTER the in-memory mutation and BEFORE
         * the mutation is acted on (vote reply sent / RequestVote
         * broadcast / AppendEntries processed under the adopted term).
         * Returning false ABORTS the enclosing action: an unpersisted
         * vote grant is never sent, an unpersisted candidacy is rolled
         * back.  Acting on unpersisted term/vote state is exactly the
         * restart double-vote hole: a voter that granted term T, died,
         * and rebooted with a zeroed term/votedFor will grant T again
         * to a different candidate — two leaders in one term, whose
         * logs commit DIFFERENT entries at the SAME (term, index), a
         * permanent fork the follower log-matching check (terms only)
         * can never detect or repair.
         *
         * loadTermVote runs at boot via
         * kraftStateRestorePersistentTermVote, after the embedder has
         * seeded the log-tail coordinates and before any timer arms.
         * A missing durable record reports success with *term=0 /
         * *votedFor=0 (virgin).  Returning false means the store
         * itself errored, and the boot stops: a vote this node cannot
         * read is a vote it cannot keep.
         *
         * Threading: saveTermVote fires inline on whichever thread
         * runs the election/RPC state machine.  Durability contract:
         * once saveTermVote returns true the record must survive
         * process death. */
        bool (*saveTermVote)(struct kraftState *state, kraftTerm term,
                             kraftRunId votedFor);
        bool (*loadTermVote)(struct kraftState *state, kraftTerm *term,
                             kraftRunId *votedFor);

        /* THE COMMITTED-CONFLICT RECORD — the committed-conflict latch's
         * durable image (the disposition, rpcFollower.c): the divergence
         * index d this member's committed prefix was contradicted at,
         * the term s it held there, the contradicting RPC's term R, and
         * the class (kraftCommittedConflictClass), so a held or
         * rebuilding member stays so across its own reboots.
         *
         * WHEN.  Called inline by the disposition after the latch's release
         * store and before the refusal is sent, whenever the record it
         * states would change: at EVERY CHANGE of the latch's value — the
         * rise (NONE -> REBUILD, NONE -> HOLD) and the escalation
         * (REBUILD -> HOLD) — and, at an unchanged latch, when a frame
         * names a divergence BELOW the recorded one or the recorded class
         * is PROVABLE and the frame is not.  A frame that changes none of
         * (latch, d, class) offers nothing.  The record carries the LEAST
         * divergence any frame named, with the stored term there, the
         * latest RPC term (terms only rise on the member, so it is the
         * largest) and the WEAKEST class (HELD is weaker than PROVABLE):
         * the activation's judge ends a PROVABLE record whose d lies above
         * the seeded commit, which is sound only for the least index this
         * log does not share, and the control boot cuts a PROVABLE record
         * at d, which is sound only while no frame left the contradiction
         * unprovable.  A frame's class is PROVABLE when R > s and T != s
         * (the frame's entry term T), computed WITHOUT install authority —
         * under premises (b), every (term, votedFor) persists, and (c),
         * every electorate is a true majority, it proves the stored (d, s)
         * a ghost no future quorum includes (the induction at the
         * disposition) — and HELD otherwise.  The state keeps what it
         * offered (kraftState.committedConflictRecord*), whatever the slot
         * returned.
         *
         * THE END.  divergence 0 ENDS the record (storedTerm, rpcTerm and
         * the class 0): the install that lands calls it after it lowers
         * the latch, and the activation calls it when its judge proves
         * the divergence gone (kraftStateRestorePersistentCommittedConflict).
         * An end with a nonzero s or R is malformed and the embedder
         * refuses it.  An end need not survive power loss: a lost end
         * leaves a record the next activation's judge ends again — the
         * landed install's CUT bound lies at or above d.
         *
         * DURABILITY.  True on a record means it survives power loss.  The
         * refusal acknowledges nothing, so no persist-then-reply is owed.
         * A record a crash lost, or one the embedder refused, is offered
         * again at the record's next change in this process, or at the next
         * boot only when an applied effect at or above d is durable there
         * — the embedder's commit seed then puts d back at or below
         * commit, under this disposition; otherwise the suffix lies above
         * the seeded commit and a leader's frame truncates it legally.
         * False is the embedder's to count and name; the library acts on
         * nothing it returns.
         *
         * OPTIONAL: NULL means this state records nothing, and its latch
         * lives one process.  Threading: inline on whichever thread runs
         * the RPC state machine, as saveTermVote. */
        bool (*saveCommittedConflict)(struct kraftState *state,
                                      kraftRpcUniqueIndex divergence,
                                      kraftTerm storedTerm, kraftTerm rpcTerm,
                                      kraftCommittedConflictClass klass);
        /* THE RECORD'S LOAD, beside loadTermVote: run by the activation
         * through kraftStateRestorePersistentCommittedConflict.  True with
         * `*present` false for no record; true with every field filled
         * for a record that read; false for a record that is PRESENT and
         * cannot be read, or a store error — the caller stops the
         * activation, and never reads such a record as absent (absence
         * would serve the contradicted prefix).  OPTIONAL: NULL means no
         * record is ever restored. */
        bool (*loadCommittedConflict)(struct kraftState *state,
                                      kraftRpcUniqueIndex *divergence,
                                      kraftTerm *storedTerm, kraftTerm *rpcTerm,
                                      kraftCommittedConflictClass *klass,
                                      bool *present);

        /* THE THIRD MEMBER OF THE TRIPLE: the log's SNAPSHOT BOUND
         * (kraftSnapshotBound) — the (index, term) of the last entry the
         * log no longer holds a body for, the configuration in effect
         * there at its epoch, and the bound's SHAPE.  Raft Figure 2 keeps
         * `log[]` beside currentTerm and votedFor; a state whose prefix
         * is gone keeps this in its place, because the vote-currency
         * check, the NOT_A_MEMBER answer, the follower's log-match gate
         * and the leader's previous-entry derivations all read it.
         *
         * ONE RECORD, TWO SHAPES (kraftSnapshotBoundShape), never both
         * at once for one state: a SEAT holds no store and no entry at or
         * below its bound (a removed member's forgotten group); a CUT is
         * the start of a log whose prefix the store already folds (a
         * truncation, or an install).  The record is MONOTONE in index
         * across both shapes: an install at `covered >= index` turns a
         * SEAT into a CUT, and a forget whose removing END lies at or
         * above a CUT turns it into a SEAT.
         *
         * saveSnapshotBound is called through kraftStatePersistSnapshotBound
         * (a forget, the resume, the install's completion), and by
         * kraftStateTruncateBefore on a state with no orderSnapshotBound,
         * each BEFORE the body the bound covers is deleted.
         * An embedder that removes a body itself writes the record first:
         * the boot reads a SEAT beside a body without index 1 as that
         * write's crash window and removes the body.  True means the
         * record — `shape` included — survives process
         * death and power loss.  loadSnapshotBound runs at boot through
         * kraftStateRestoreSnapshotBound, BEFORE the log tail is read and
         * before any founding entry is written: an ABSENT record reports
         * true with `*present` false; a record that is present and
         * unreadable reports false (the caller stops the boot — a bound
         * this node recorded and cannot read is a vote floor it cannot
         * keep).  On a present record the loader fills every field,
         * `shape` included, and `out->config` with a zmalloc'd copy the
         * caller releases through kraftSnapshotBoundRelease.  The record it
         * answers is ON THE DEVICE, whatever process wrote it and by
         * whichever home: the boot removes rows on its word.
         *
         * Both optional: NULL means this state never forgets or cuts a
         * body (the truncation refuses), and the restore is a no-op. */
        bool (*saveSnapshotBound)(struct kraftState *state,
                                  const struct kraftSnapshotBound *bound);
        /* THE SAME RECORD, ORDERED: true means the record survives process
         * death, and that no write made after this returns reaches the
         * device before it does; a power loss may still take the record,
         * with every such write.  A cut's bound asks no more: what follows
         * it is the removal of rows the record covers, in a file of the
         * same device, and nothing outside this node is told of it.
         * OPTIONAL: NULL, and the cut writes through saveSnapshotBound. */
        bool (*orderSnapshotBound)(struct kraftState *state,
                                   const struct kraftSnapshotBound *bound);
        bool (*loadSnapshotBound)(struct kraftState *state,
                                  struct kraftSnapshotBound *out,
                                  bool *present);

        /* THE CHAIN'S FOLD SOURCE (INV-A-LOG-POSITION-IS-ITS-PREFIX): the
         * log's rows FROM `from` THROUGH `through` (`through` 0: through
         * the log's tail), handed to `row` in ascending index order as
         * (index, term, cmd, payload hash by kraftLogChainPayloadHash's
         * rule) — the door's range vocabulary (kraftLogRemoveRange), both
         * ends inclusive.  True when the walk completed or `row` stopped
         * it; false on a read error, which the caller refuses by name.
         * The library checks contiguity itself: the first row handed must
         * be `from` and each next its predecessor plus one, so a hole is
         * named as a hole, never skipped (a fold that skipped one would
         * compute a chain no peer holds).
         *
         * An embedder whose store keeps the per-row payload hash answers
         * from that column and reads no payload.  Called by the boot fold
         * (kraftStateLogChainRestore) and by the standalone writer's arm
         * after the embedder's writer appended rows the library did not
         * see (kraftRpcLeaderPersistCustomV2Ex).  OPTIONAL: NULL means the
         * library walks the log itself (kvidxReadNext) and hashes each
         * payload.  Threading: the caller's thread, `logReadLock` NOT
         * held. */
        bool (*loadPayloadHashes)(struct kraftState *state,
                                  kraftRpcUniqueIndex from,
                                  kraftRpcUniqueIndex through,
                                  kraftLogPositionRowFn row, void *ctx);
    } persistState;
    struct {
        bool (*encodeBulk)(struct kraftRpc *rpc, kraftTerm term,
                           kraftStorageCmd originalCmd, const size_t count,
                           const kraftRpcUniqueIndex idx[], const void *data[],
                           const size_t len[]);
        bool (*encode)(struct kraftRpc *rpc, kraftRpcUniqueIndex idx,
                       kraftTerm term, kraftStorageCmd originalCmd,
                       const void *entry, size_t len);
        bool (*decode)(struct kraftRpc *rpc, kraftRpcUniqueIndex *idx,
                       kraftTerm *term, kraftStorageCmd *originalCmd,
                       uint8_t **entry, size_t *len);
        void (*release)(struct kraftRpc *rpc);
    } entry;
    /* THE INSTALL PROTOCOL'S TWO EMBEDDER HALVES (Raft §7).  The library
     * owns the protocol — when a follower needs an install, the term and
     * leader gate on the frame, the "installing" level, the frontier
     * raise, the CUT bound and the INSTALL_OK reply — and the embedder
     * owns the two things it alone can do: produce a store's committed
     * prefix as bytes, and write such bytes into a store.  Set AFTER
     * kraftStateInit* returns, the same way the other slots are. */
    struct {
        /* LEADER SIDE.  The catch-up found that a peer cannot be fed by
         * entries — its next index lies at or below this log's bound, or
         * it reported a SEAT bound of its own (its install floor) — and
         * asks the embedder to produce it ONE install whose covered index
         * is at least `minCovered`.  The embedder produces the payload
         * off the kraft processing thread (its compacted store at its
         * floor, the configuration and term at that floor) into storage of
         * its own, and later sends ranges of it as INSTALL_SNAPSHOT chunks
         * whose `term` is this leader's term and whose `previousIndex` /
         * `previousTerm` name the covered (index, term) the payload states.
         *
         * `request` names this ask (never 0).  The slot is RESERVED for
         * it before the hook runs, so true means TAKEN: the embedder now
         * OWES exactly one answer naming `request`, through
         * kraftLeaderInstallAnswered on the state's owner — READY (the
         * payload is produced and held by the embedder: the slot is
         * SHIPPING, and the leader asks for it a range at a time through
         * `ship_chunks` until the peer holds it whole and the slot is
         * ARMED, held until INSTALL_OK, the refusal answer the receiver
         * sends once when it refuses the install, a refusal naming a
         * higher floor, or the peer's answer to a later frame, which
         * proves the install's answer lost) or DECLINED (nothing was
         * produced: the reservation is retired, and the decline names the
         * applied-through index whose apply releases it, the store class,
         * or the transient class — the leader re-asks on its own apply
         * edge, at the store's next completed pass, or on the cadence).
         * No timer stands in for a missing answer — time never decides it
         * — so every exit of the embedder's production answers, except
         * one whose state can no longer lead.  False means not taken: the
         * reservation is withdrawn at once and no answer is owed.
         *
         * REQUIRED on any state that truncates (kraftStateTruncateBefore
         * refuses without it): a cut nothing can install past would
         * strand every member below it.
         *
         * Threading: the state's owner, which must not block. */
        bool (*ship_install)(struct kraftState *state, kraftNodeId peer,
                             kraftRpcUniqueIndex minCovered, uint64_t request);

        /* LEADER SIDE, THE SHIP.  After the READY answer to `request`
         * (kraftInstallAnswer) the leader asks for bytes [from, to) of
         * that payload: the embedder enqueues them on the peer's link as
         * INSTALL_SNAPSHOT chunks, in order, off the processing thread,
         * and answers RANGE naming how far it enqueued.  ONE range is
         * asked at a time and never more than the window past what the
         * peer acknowledged, so the embedder's queue to the peer holds a
         * bounded part of any payload.  A range may be asked again from an
         * earlier byte (the rewind): the payload under one ship id never
         * changes.  True means taken (one answer is owed: RANGE, or
         * DECLINED when the payload can no longer be sent); false
         * means not taken, and the next drive asks again.
         * Threading: the state's owner, which must not block. */
        bool (*ship_chunks)(struct kraftState *state, kraftNodeId peer,
                            uint64_t request, uint64_t from, uint64_t to);

        /* LEADER SIDE, THE SHIP'S END: called exactly once for every
         * request that was answered READY, when the slot that holds it is
         * retired or its record goes — the peer's answer, a refusal, a
         * loss on the link, a record seed, this state's step-down, the
         * peer's detach, the state's destruct.  The embedder releases the
         * payload (after any range job already posted for it).  No answer
         * is owed.  Threading: the state's owner, which must not block. */
        void (*ship_end)(struct kraftState *state, kraftNodeId peer,
                         uint64_t request);

        /* RECEIVER SIDE.  The library has gated an assembled, verified
         * INSTALL_SNAPSHOT payload (term, leader, the covered pair the
         * frame names) and raised the "installing" level; the embedder
         * reads the payload through `reader` (kraftSnapshotReader: the
         * assembly's sink, `sizeBytes` long, valid until this install is
         * lowered, so a PENDING install's worker may read it until its
         * completion), writes it into its store and states what it
         * installed in `out`: the covered index and term, the epoch and
         * the configuration in effect at the covered index
         * (`out->config` zmalloc'd, owned by the library afterwards).
         *
         *   DONE    — the store holds the payload and its floor is the
         *             covered index; the library completes now.
         *   PENDING — the write continues off the processing thread; the
         *             embedder reads kraftStateInstallPendingGeneration
         *             here and, when the write is durable (or refused),
         *             completes on the state's owner (`ownerId`) through
         *             kraftStateInstallDone with that generation.
         *   REFUSED — the install did not complete; the level is lowered.
         *             A hook that refuses AFTER it changed the store (a
         *             payload row landed, a floor raised) MUST state
         *             `out->shape = KRAFT_BOUND_SHAPE_SEAT` on the refused
         *             result: such a store matches no log position a
         *             leader could feed from, so only a re-host repairs
         *             it.  A refusal that changed nothing may leave the
         *             shape unstated.
         *
         * A REFUSAL ANSWERS THE LEADER ONCE (kraftStateInstallComplete's
         * refused arms, inline or at the PENDING completion), and only
         * while this state's term is still the install frame's — a
         * PENDING install completed after a term rise answers nobody: the
         * refusal frame echoing the covered pair, naming the covered
         * index as its floor — or floor 0 when the embedder states, by
         * `out->shape = KRAFT_BOUND_SHAPE_SEAT` on the refused result,
         * that it RE-HOSTS this member (its store is dropped and a seat
         * will announce its own floor when published,
         * kraftStateSeatAnnounceFloor).
         *
         * NULL declares NO INSTALL AUTHORITY: a frame reaching such a
         * state is refused and counted
         * (kraftSnapshotInstallUnauthorisedTotal).
         *
         * Threading: the state's owner (`ownerId`); it must not block
         * (post the store work and answer PENDING). */
        kraftInstallApplyOutcome (*install_apply)(
            struct kraftState *state, const struct kraftSnapshotReader *reader,
            struct kraftSnapshotBound *out);

        /* A PROVABLE COMMITTED CONFLICT HOLDS ON THIS STATE although it
         * has install authority.  Authority answers "can a leader's image
         * replace this store"; this answers "may a live conflict be
         * repaired by one".  They differ for an embedder whose state is
         * rebuilt only at its next boot (a store folded into a structure
         * built once): such a state is installed only while EMPTY, so a
         * contradicted prefix must stop at the fork point and be cut at d
         * by the next boot, exactly as on a state without authority.
         * Read only through kraftStateConflictRebuilds, by the live
         * disposition and by the activation's restore, so the two always
         * agree.  Write-once, set before the state is published; false on
         * every construction path. */
        bool conflictHolds;
    } snapshot;

    /* THE INLINE-APPLY SAFETY PREDICATE.
     *
     * A SOLE VOTER commits the moment its entries reach the local log:
     * no ack can ever arrive to drive the reply-side advance, so the
     * submit itself walks the assigned range and commits — which runs
     * the whole apply chain INLINE, on the submitting thread, inside
     * the mint's own act.
     *
     * That is correct until the submitting thread is already inside
     * the durable store's own write section.  The embedder's write
     * path does exactly this: a data-shard append fires its
     * replication hook from INSIDE that shard's writer scope, the hook
     * submits, and on a sole voter the apply then opens a SECOND
     * handle on the shard file this very thread holds.  The store
     * refuses that as a self-deadlock class — the append returns 0,
     * the apply returns false, and kraft holds the entry to retry
     * against a condition that cannot clear while the caller is
     * blocked inside the hook.
     *
     * It is equally wrong whenever the embedder must act on the minted
     * index BEFORE any apply of it — an act its own submit path runs
     * right after the mint returns.  Inline, the apply would already
     * have run by then.
     *
     * With this predicate wired, a submitting thread that answers true
     * — for either reason; kraft does not ask which — still ADVANCES
     * THE COMMIT INDEX (the entries ARE committed — the quorum is this
     * node) and DEFERS the apply to the state's owner, through the same
     * re-drive clock a held apply uses (`applyRedriveDueUs`).  Nothing
     * is lost: apply is level-driven from commitIndex, in index order,
     * and the deferral costs one re-drive.
     *
     * Threading: called on the SUBMITTING thread, inside the mint, and
     * must do nothing but answer about that thread.  NULL is the fast
     * path and preserves the inline behaviour exactly. */
    struct {
        bool (*inline_unsafe)(void *ctx);
        void *inline_unsafe_ctx;
    } apply;
} kraftInternals;

/* THE CONFIGURATION EPOCH — the (term, index) of the last
 * CONFIGURATION ENTRY that TOOK EFFECT on a state.
 *
 * It is the instant at which two nodes' membership views become
 * COMPARABLE.  A view is a function of a log prefix, and the only name
 * both sides of a comparison can agree on for that prefix is a log
 * entry: by AppendEntries log matching, two logs holding the same
 * (index, term) agree on every entry at and below it, so two states
 * that took effect from the SAME configuration entry derived their
 * configuration from the same prefix.  Wall-clock instants, tick counts
 * and heartbeat rounds name nothing of the sort and must never be
 * substituted here.
 *
 * (0, 0) means NO configuration entry has ever taken effect on this
 * state — a genesis node whose voter set came from the embedder's seed,
 * or a joiner that has not yet applied the round admitting it.  That is
 * a POSITIVE reading ("this node's view names no entry"), not an
 * absence: it is what separates a not-yet-admitted learner from a
 * member that genuinely disagrees.
 *
 * Written ONLY by the configuration transition and its undo (rpc.c);
 * read through kraftStateViewConfigEpoch. */
typedef struct kraftViewConfigEpoch {
    kraftTerm term;
    kraftRpcUniqueIndex index;
} kraftViewConfigEpoch;

/* THE BOUND'S SHAPE — which of the two facts one durable record states.
 * The values are the record's durable encoding (the embedder stores the
 * number), so they are fixed here and never reordered.
 *
 *   SEAT  a group this state holds no copy of: a removed member's
 *         forgotten group, or a member re-hosted after a refused install,
 *         whose configuration still names it.  No store, no entry at or
 *         below the bound in any body, `lastApplied < index`.  The bound
 *         is a VOTE FLOOR, never a commit: it answers every ballot by its
 *         bound's pair, as a log ending there would, its NOT_A_MEMBER
 *         carries (0, 0), and it is NEVER a log-match point — entries
 *         alone cannot make a seat a member again (nothing beneath the
 *         bound is in its store), so a seat refuses every AppendEntries,
 *         stands for no election (the learner rule's `seated`), and is
 *         brought back by an install at or above its bound.
 *   CUT   the start of a log whose prefix the store folds: a truncation
 *         behind the member's own durable floor, or an install.
 *         `lastApplied >= index`; the body is empty or begins at
 *         `index + 1` (the first index is DERIVED, never scanned); the
 *         bound IS a log-match point, because every entry at or below it
 *         is committed (Raft §7).
 *
 * NONE is the state with no bound at all (`lastIncludedIndex` 0); it is
 * never written to a record. */
typedef enum kraftSnapshotBoundShape {
    KRAFT_BOUND_SHAPE_NONE = 0,
    KRAFT_BOUND_SHAPE_SEAT = 1,
    KRAFT_BOUND_SHAPE_CUT = 2,
} kraftSnapshotBoundShape;

/* THE BOUND'S PUBLISHED RECORD (kraftState.snapshotBoundRecord): the
 * standing bound's (index, term, shape) as one value, the payload of one
 * publication.  The shape is widened to a word so the payload is whole
 * words. */
typedef struct kraftSnapshotBoundRecord {
    uint64_t index;
    uint64_t term;
    uint64_t shape; /* kraftSnapshotBoundShape */
} kraftSnapshotBoundRecord;

/* Two versions: a reader copying the standing publication is overwritten
 * only by the write after the next one, so with writers as rare as the
 * bound's (a seat, a cut, an install) a copy never retries in practice. */
enum { KRAFT_SNAPSHOT_BOUND_RECORD_VERSIONS = 2 };

/* THE SNAPSHOT BOUND as a value: what a state keeps when its log prefix
 * is deleted, so the facts a quorum computation rests on survive it.
 *
 *   index, term   the last entry the bound covers (`lastIncludedIndex` /
 *                 `lastIncludedTerm`): the vote-currency floor and the
 *                 one index an AppendEntries may not conflict at.
 *   epoch         the configuration epoch in effect at `index` — the
 *                 (term, index) of the configuration entry `config` is
 *                 the members of, so a state seated at the bound declares
 *                 the epoch every member that folded that entry declares.
 *   epochDigest   the chain digest at `epoch`'s entry, so the epoch and
 *                 its digest name ONE entry, prefix included, after the
 *                 rows below the bound are gone: what a seated state's
 *                 epoch record states (kraftState.viewConfigEpochDigest).
 *                 Taken WITH the epoch at every capture (the chain at the
 *                 configuration row, or the recorded bound's), carried by
 *                 the install's statement, and 0 — not stated — only for
 *                 a record whose writer stated none.  It travels with
 *                 `epoch` at every site.
 *   config        that configuration's member records, the payload shape
 *                 a whole configuration entry folds (kraftConfigPayloadBuild;
 *                 no trailer), and its length.  ONE configuration is the
 *                 whole membership at `index`: no capture is ever taken
 *                 inside an open joint round, and no install covers one.
 *   shape         SEAT or CUT (above).
 *   digest        the log's chain digest at `index`
 *                 (INV-A-LOG-POSITION-IS-ITS-PREFIX, above): the seed every
 *                 later digest of a CUT's log folds from.  A CUT ALWAYS
 *                 states one (non-zero) — the cut its own chain's value
 *                 (kraftStateCutCapture), the install completion the
 *                 install frame's (recorded at the level's rise, never the
 *                 hook's statement), the boot the record it reads; a SEAT
 *                 states 0, because it holds no log a frame could match
 *                 and is turned into a CUT only by an install, which
 *                 states the producer's.
 *
 * Read by kraftStateBoundCapture (SEAT) and kraftStateCutCapture (CUT)
 * from a state's own committed prefix, or stated by the receiver's
 * install hook; installed by kraftStateSeatAtBound, the restore, the
 * truncation and the install's completion; recorded through
 * internals.persistState.saveSnapshotBound, a truncation's through
 * orderSnapshotBound.  `config` is owned by the holder of the value and
 * released with kraftSnapshotBoundRelease. */
typedef struct kraftSnapshotBound {
    kraftRpcUniqueIndex index;
    kraftTerm term;
    kraftViewConfigEpoch epoch;
    uint64_t epochDigest;
    uint8_t *config;
    size_t configLen;
    kraftSnapshotBoundShape shape;
    uint64_t digest;
    /* THE ACKNOWLEDGED FLOOR the record carries (kraftState.ackFloorIndex):
     * the highest position the state that wrote it acknowledged on its
     * leader's lineage which its log no longer holds — (d - 1, its term)
     * below a REBUILD's divergence d — stamped on every bound the library
     * writes or captures (kraftStateBoundStampAcknowledged).  Every seat
     * of the record raises the seated state's floor to it.  (0, 0) states
     * none, which is what a record written before these fields reads as. */
    kraftRpcUniqueIndex ackIndex;
    kraftTerm ackTerm;
} kraftSnapshotBound;

/* PENDING-CONFIG-TRANSITION UNDO JOURNAL.
 *
 * Ongaro §4.1 has two halves: a server uses the latest configuration in
 * its log regardless of commitment, AND reverts to the previous
 * configuration when that entry is removed from its log.  Kraft adopts
 * both joint-consensus configurations at APPEND time (see
 * kraftRpcJointConsensusFold — the START opens the joint window,
 * the END enters the C_new-only phase), so the second half needs a
 * record of what each applied-but-uncommitted transition overwrote.
 * The record also CARRIES the END's deferred commit transition: the
 * swap drops the OLD pointer list without freeing it, so the copied
 * list is the departing peers the commit transition must address.  It
 * is NOT a restore set: no revert runs after a swap.  A record leaves
 * the journal at the swap (the END's commit, or its completion), and a
 * removal of a completed END's row re-derives the configuration from
 * the surviving log (the prefix re-fold, rpc.c
 * kraftRpcConfigRefoldReadFrom).
 *
 * One record per transition actually performed, pushed in ascending log
 * index by BOTH producers (the follower append path and the leader
 * append path — the same AppendEntries that deposes a leader can
 * truncate that leader's own uncommitted config entries, so authorship
 * is not a filter).  Popped in DESCENDING index order at a log
 * truncation, and discarded once the entry's index commits: a committed
 * config entry can never be truncated (every removed index is strictly
 * above commitIndex), so its record is dead weight.  The journal is
 * therefore bounded by the uncommitted log suffix, which Raft already
 * bounds. */
typedef enum kraftConfigUndoKind {
    KRAFT_CFG_UNDO_START = 0,
    KRAFT_CFG_UNDO_END = 1,
} kraftConfigUndoKind;

typedef struct kraftConfigUndo {
    kraftRpcUniqueIndex idx; /* log index of the config entry */
    kraftConfigUndoKind kind;

    /* START undo: the window index this transition overwrote (0 by
     * construction — the assert contract forbids a second open
     * window). */
    kraftRpcUniqueIndex priorStartIndex;

    /* END undo: the pre-transition picture.  `priorOldNodes` is a
     * COPIED pointer list of the C_old membership (the nodes themselves
     * stay owned by the state, never by this record); it doubles as the
     * commit transition's effect set, since the departing peers are
     * exactly the members of C_old absent from C_new.
     *
     * ─────────────────────────────────────────────────────────────
     * INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD
     *
     * This list is the one structure in kraft that keeps `kraftNode *`
     * across call stacks, and it is admitted as an exception to
     * INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD by a MECHANISM
     * rather than by an argument: while the record is IN THE JOURNAL,
     * kraftRpcConfigUndoForgetNode — reached from the ONE detach funnel,
     * kraftNodeDetach — walks `state->configUndo[]` under the membership
     * section and NULLs every slot naming the departing node, so no slot
     * can name a parked or freed node.
     *
     * IT HAS TO BE AN EXCEPTION.  After the END's swap, a member of
     * C_old absent from C_new is named by NOTHING ELSE in this state —
     * finalize's vecPtrClear drops the vec's reference without freeing
     * the node — so an id re-resolved against the live configuration
     * would answer NOT FOUND for exactly the departing members the
     * commit transition exists to address (their last frame, their
     * GOAWAY, their release).
     *
     * THE EXCEPTION IS ONLY AS GOOD AS THE SCRUB'S REACH, and a list
     * is outside it at BOTH ENDS of its life in the journal.  So the
     * rule is stated over every list, whether or not it is journaled:
     *
     *   EVERY LIST IS BORN INSIDE THE SECTION THAT PUBLISHES IT TO THE
     *   JOURNAL, OR UNDER A READER HOLD ENTERED BEFORE IT WAS CAPTURED,
     *   AND EVERY LIST OUTSIDE THE JOURNAL IS DEREFERENCED ONLY UNDER A
     *   HOLD ENTERED BEFORE IT LEFT (OR NEVER REACHED) THE JOURNAL.
     *
     * THE CAPTURE SIDE.  The END arm (kraftRpcJointConsensusFold,
     * rpc.c) copies C_old, decides the record's disposition and pushes
     * it in ONE section (configUndoRecord), so there is no instant after
     * the copy at which the list is in no journal and under no section:
     * a detach ordered before the section removed its node from
     * NODES_OLD before the copy read it, and one ordered after scrubs
     * the journaled slot.  A copy published from a SECOND section is a
     * list in neither place between the two; every retire is the same
     * owner's act, so none lands there by interleaving today, but a
     * retire the owner itself ran between the two sections would detach
     * its node, scrub a journal that does not yet hold the record, and
     * retire it — the record would then be pushed naming an address the
     * arena frees as soon as the readers leave.  One section is the rule
     * that makes the order irrelevant.
     *
     * THE TWO CONSUMERS OF AN UNJOURNALED LIST, each covered by a
     * reader hold entered before its list left the journal or was born
     * outside it (so any retire of a slot's node lands while the hold is
     * open and is not released until it exits — the conjunction of
     * INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS):
     *
     *   1. the END arm's COMMITTED LOCAL — an END already committed at
     *      append (the boot fold below the seeded frontier) is never
     *      journaled; the arm keeps it as a local and runs its commit
     *      transition after the section closes, under the hold the arm
     *      entered before the copy;
     *   2. the TAKE BY VALUE — configUndoTakeAt_ in a completed open
     *      phase's take-and-swap section (the commit funnel's front take
     *      takes START records, which carry no list), covered by the
     *      hold in configUndoCompleteOpenEndPhase, entered before the
     *      take, and by kraftRpcConfigUndoDiscardCommitted's around it; the
     *      completion enters it for itself, because the boot fold runs
     *      on the boot thread with no scope of its own while the tick
     *      retires and drains.
     *
     * THE TRUNCATION TAKE consumes no list.  An END record that reaches
     * the revert names the OPEN phase (no record stands at or below an
     * END whose swap ran), so the revert restores the phase indices and
     * the epoch and re-publishes nothing: the vecs still hold C_old and
     * C_new.  Its take and its revert are one section
     * (configUndoTakeTailForRollback_, rpc.c), which makes them one
     * publication.
     *
     * A slot found NULL at the commit transition is the scrub's own
     * output, written before the record left the journal: that member
     * already left this state, and the transition skips it.
     * ───────────────────────────────────────────────────────────── */
    struct kraftNode **priorOldNodes;
    size_t priorOldCount;
    /* THE SAME C_old AS VALUES, one id per slot of `priorOldNodes`,
     * captured in the section that captured the pointers.  The scrub
     * NULLs a pointer and never an id, so a slot whose pointer is NULL
     * still NAMES the member the detach funnel removed from this record.
     * That is what a reader of the journal needs to tell "this member
     * was never in C_old" from "this member left the state after the
     * transition" (kraftMembershipCandidateConfigsVisit's
     * `scrubbedIds`).  NULL only when the capture's allocation failed,
     * and that failure makes the journal INCOMPLETE
     * (`configUndoPushFailed`), so no reader trusts a record that cannot
     * name what it lost.  Owned by the record and released with it. */
    uint64_t *priorOldIds;
    kraftRpcUniqueIndex priorJointStart;

    /* THE VIEW STAMP THIS TRANSITION OVERWROTE.
     *
     * Carried because the transition adopted a configuration at APPEND time
     * (Ongaro §4.1's first half), so when the entry that carried it is removed
     * from the log the second half requires reverting to what the
     * PREVIOUS entry left — and the epoch is a derived fact about the
     * configuration, not about the entry, so it cannot be recomputed
     * from the log after the entry is gone.  Restored by
     * configUndoApplyStart / configUndoApplyEnd. */
    kraftViewConfigEpoch priorViewEpoch;
    /* ITS DIGEST, taken in the same read as the pair (the START arm reads
     * both before its own write), and restored with it, so the restored
     * pair and digest are the ones the overwritten writer recorded. */
    uint64_t priorViewEpochDigest;
} kraftConfigUndo;

/* "Servers retry RPCs if they do not receive a response in a timely manner,
 * and they issue RPCs in parallel for best performance." */
/* Per-frame flag bits.  ONE byte on the wire, set ONCE in
 * kraftRpcPopulate from the sending state's own participation level,
 * so every frame a node emits — request and reply alike — carries the
 * level and the receiver never has to infer it. */
#define KRAFT_RPC_FLAG_PARTICIPATION_PAUSED ((uint8_t)0x01)
/* The sender WITHHOLDS APPENDS: its apply window is full (it holds
 * config.applyWindowEntries of committed-but-unapplied entries,
 * kraftStateApplyWindowFull), its committed prefix is HELD by the
 * committed-conflict disposition (KRAFT_COMMITTED_CONFLICT_HOLD), which
 * no entry can release, or an install is APPLYING (its hook's store work
 * runs until the install's one lowering).  Set on every frame from the
 * OR of the three levels, at the one populate site (kraftRpcPopulate);
 * the leader ships such a peer nothing — and never judges its outstanding
 * install lost on a flagged frame — until a frame without the flag
 * arrives. */
#define KRAFT_RPC_FLAG_APPLY_WINDOW_FULL ((uint8_t)0x02)

typedef struct kraftRpc {
    kraftRpcCmd cmd;
    bool disconnectSource; /* allows code to trigger a node disconnect
                              if there were errors processing the RPC. */
    /* The sender's announced levels — see the flag bits above. */
    uint8_t flags;
    kraftNode *src;
    kraftRunId runId;
    kraftTerm term;
    /* ONE CARRIED VALUE PER COMMAND (on a non-AppendEntries command it is
     * a plain carried value, cast at the writer and at every reader):
     *   - AppendEntries and the farewell: the leader's commit index
     *     (kraftRpcPopulate), read by the follower's commit advance;
     *   - IDX_TERM_MISMATCH: the refuser's install floor, read by the
     *     leader's mismatch handling;
     *   - INSTALL_SNAPSHOT_REPLY_REFUSED: the refused install's floor (0:
     *     the receiver re-hosts), read by the leader's install arm;
     *   - TIMEOUT_NOW_DECLINED: the decline's reason enum, read by the
     *     transferring leader;
     *   - both NOT_A_MEMBER replies: the refuser's committed TERM, the
     *     term of its entry at its committed-through, 0 beside a (0, 0)
     *     `excludingEpoch`, read by kraftStateExcludedByRefusal;
     *   - every other reply: populate's leader commit, which nobody
     *     reads. */
    kraftRpcUniqueIndex leaderCommit;
    kraftRpcUniqueIndex previousIndex; /* prevLogIndex || lastLogIndex */
    kraftTerm previousTerm;            /* prevLogTerm || lastLogTerm */
    /* THE SENDER'S STORE-VISIBLE FRONTIER, meaningful on an
     * AppendEntries OK: every entry through this index is visible in
     * the sender's own store (kraftState.visibleIndex, the embedder's
     * declaration through kraftStateNoteVisible).  The leader records
     * it per peer (leaderData.visibleIndex) and the every-voter
     * acknowledgement level reads those records and nothing else.
     * Zero on every other frame. */
    kraftRpcUniqueIndex visibleIndex;
    /* THE EXCLUDING EPOCH, meaningful on a NOT_A_MEMBER refusal (vote or
     * pre-vote): the (term, index) of the refuser's COMMITTED
     * configuration entry that does not name the requester — written by
     * the refusal sink alone (rpc.c), read by the requester's
     * kraftStateExcludedByRefusal.  (0, 0) on every other frame, on a
     * refusal whose configuration entry is not yet committed at the
     * refuser, and on a SEAT's, whose bound attests nothing; either
     * proves nothing.  The refuser's committed term rides beside it in
     * `leaderCommit` (that field's per-command list). */
    kraftViewConfigEpoch excludingEpoch;
    /* THE CHAIN DIGEST AT (previousIndex, previousTerm)
     * (INV-A-LOG-POSITION-IS-ITS-PREFIX, above): with the pair it names
     * ONE log position, prefix included.  Stated by every frame that names
     * a log position —
     *   - an AppendEntries request, the sender's digest at prev (every prev
     *     producer reads it through kraftLogReadEntryBeforeLocked);
     *   - an AppendEntries OK, the sender's digest at the match point it
     *     names (its CUT bound's digest when that is the match point);
     *   - every INSTALL_SNAPSHOT chunk, the producer's digest at the
     *     covered pair, one value for every chunk of one install;
     *   - INSTALL_OK, the receiver's digest at the position it names;
     *   - a named refusal (NOT_A_MEMBER), which names one log position,
     *     its excluding entry, and states the digest there where its
     *     epoch record states one (kraftState.viewConfigEpochDigest);
     *     votes, pre-votes, TIMEOUT_NOW and every other refusal name none.
     * 0 means NOT STATED: legal only at previousIndex 0, on a named
     * refusal whose epoch record states none, and on frames that name no
     * log position (votes, pre-votes, TIMEOUT_NOW, other refusals).  The
     * library compares a digest only where both sides state one, so an
     * unstated digest reads as the pair alone (the library's own fixtures
     * hand-build frames with none).  The embedder's wire refuses an
     * AppendEntries request, an AppendEntries OK and an INSTALL_OK whose
     * previousIndex is above 0 and whose digest is 0, and its install
     * assembly refuses a chunk stating 0, so every position a wired member
     * judges — a previous position or a credited match point — states one;
     * a member whose own vector stops naming digests refuses every frame
     * that would make it judge one and leads nothing (logChain.lost). */
    uint64_t previousDigest;
    /* THE INSTALL IN ASSEMBLY ON THE SENDER, stated by EVERY frame it
     * populates (kraftRpcPopulate): `installId` is the id of the install
     * whose chunks it is assembling or whose verified payload it is
     * applying, 0 when none stands; `installExtent` is how many of that
     * install's bytes it holds, written in order from 0.  An extent is a
     * statement about one process life of one assembly, never durable.
     * Read by the leader that ships that id (rpcLeader.c): the EXTENT
     * reply raises what it holds acknowledged, and an AppendEntries reply
     * stamped after a range of chunks was enqueued names where a lost
     * chunk left the assembly.  A frame naming another id, or none, states
     * extent 0 for the id a leader ships. */
    uint64_t installId;
    uint64_t installExtent;
    /* THE LAST ENTRY INDEX THIS FRAME CARRIES, 0 on an entry-less frame
     * (a heartbeat, a reply, any other command).  Set by the MINT beside
     * `previousIndex` for the broadcast's frame (the tail the mint
     * restated), and by the catch-up builder for its batch (the last
     * index it encoded).  The one field the leader's per-peer record is
     * advanced FROM on a sent frame (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-
     * BY-BATCHES, rpc.c's fan-out): `len` is a BYTE count and names no
     * index, so the record is never derived from it. */
    kraftRpcUniqueIndex lastIndex;
    kraftNodeId nodeId;
    kraftTimestamp timestamp;

    /* Multi-group routing key.  Zero in single-group mode.
     * Non-zero values target a specific kraftGroup in a
     * kraftMultiRaft manager — the embedder's recv path reads it
     * to deliver the frame to that group's state on the state's
     * owner (`ownerId`).  Embedder-controlled; kraft itself doesn't
     * act on it.
     *
     * Typed as `uint64_t` (not `kraftGroupId`) so kraft.h stays
     * free of the multiRaft.h dependency — embedders cast at
     * the boundary. */
    uint64_t groupId;

    /* THE FRAME'S INTAKE INSTANT, on the state's clock in microseconds:
     * when the embedder took this frame in for its state, before any
     * queue it waits in ahead of kraftRpcProcess.  0 = not stated (the
     * frame is handed over as it arrives): the library stamps its own
     * now.  Every contact this frame proves is stamped with it
     * (kraftRpcProcess), so a frame that waited proves contact at its
     * arrival, never at its run.  Process-local: never on the wire; a
     * codec that copies the whole struct zeroes it on decode. */
    uint64_t intakeUs;

    /* THE FRAME CARRIES A CONFIGURATION ENTRY, stated by the leader's own
     * populate (kraftRpcPopulateEntryAppend) for each entry it encodes, so
     * the leader's bracket commits durably without decoding its own frame
     * again.  Process-local: never on the wire; a frame decoded from the
     * wire reads false, and a follower judges each entry it decodes. */
    bool carriesConfiguration;

    /* The RPC data itself */
    flex *entry;
    size_t len;        /* flexBytes(entry); updated after each addition. */
    flexEntry *resume; /* where to resume to get next concat entry */
    size_t remaining;
} kraftRpc;

/* THE PEER CONNECTION RECORD — WRITER CLASSES, DECLARED.
 *
 * LIFETIME is the owning kraftNode's: `node->client` is set exactly once
 * at construction/connect (kraft.c kraftNodeNew / the adapter's peer
 * attach; `client->stream` at connect) and cleared to NULL at detach
 * (kraft.c kraftNodeDetach), both under the membership critical section
 * that publishes and retires the node — it is never reassigned while the
 * node is published, so a reader holding the node pointer inside the
 * arena reader gate holds a stable client pointer too.
 *
 * FIELDS have ONE writer class each: `buf` (the inbound frame buffer) is
 * written only by the transport recv loop that owns this connection's
 * reads; `ip` is fixed at connect.  Every other thread class
 * only READS `ip` (STATS peer rows, the liveness oracles' diagnostics),
 * a value fixed before the node is published, so plain types are
 * correct.  A second writer to `buf` from any other class would be a
 * torn frame — route new producers through the recv loop. */
typedef struct kraftClient {
    void *stream; /* reference to whatever holds the connection. */
    kraftIp ip;
    protoKitBuffer buf;
    /* CLAIMED by the ONE node constructed on this client (kraftNodeNew);
     * a second construction on it is refused ownership — counted, and
     * asserted — so a client can never be freed twice. */
    _Atomic bool owned;
} kraftClient;

typedef uint64_t kraftTimerId;
#if 0
/* Usage:
 *   - Provide your own KRAFT_RECEIVE_DATA function.
 *     - populates a kraftRpc and passes kraftRpc to kraftRpcProcess.
 *   - Provide your own callbacks for functions below.
 *   - Kraft will contact other nodes using sendRpc* functions.
 *   - Kraft will persist to disk using log* functions.
 *   - Kraft will, once a log is replicated, send the log to your state updater.
 */
typedef struct kraftServerAdapter {
    /* callback continuity data */
    void *data;

    /* event loop integration */
    void (*write)(struct kraftState *state, void *client, void *data,
                  size_t len);
    void (*close)(void *data);
    void *(*timerStart)(struct kraftState *state, void *callback,
                        uint64_t timeout, uint64_t repeat);
    void (*timerStop)(void *timerRef);
    void (*timerAgain)(void *data);
} kraftServerAdapter;
#endif

typedef struct kraftNodes {
    /* vec ptr arrays, guaranteed to be unique servers per array.
     *
     * `nodes` IS ATOMIC, and it is the ONLY member here that is.  The
     * reason is the END's commit transition: `kraftRpcJointConsensusFina
     * lize` REPLACES this field — `NODES_OLD_NODES(state) =
     * NODES_NEW_NODES(state); NODES_NEW_NODES(state) = tmp;` — so the
     * CONTAINER, not merely its contents, is published by one thread and
     * consumed by every other.  As a plain pointer that is a C11 data
     * race no per-element argument reaches: a walker holding the old
     * value is not tolerating a stale MEMBER, it is dereferencing a vec
     * the swap has relabelled, and the compiler and the hardware may
     * reorder around it (ThreadSanitizer reported exactly this pair —
     * rpc.c's swap against the tick's, an inter-node read worker's and
     * a stats thread's walks).
     *
     * `_Atomic` here is deliberately SOURCE-TRANSPARENT: every existing
     * read through `NODES_OLD_NODES` / `NODES_NEW_NODES` becomes a
     * sequentially-consistent load and every assignment a
     * sequentially-consistent store, with no site edited and no second
     * spelling to keep in step.  Both endpoints of the swap are already
     * inside the owner's membership section, so the store side pays nothing it
     * did not already pay; the load side pays one acquiring load per access, on
     * paths that are already walking a vec.
     *
     * WHAT IT DOES AND DOES NOT CLOSE.  It closes the CONTAINER: a
     * reader always sees one whole vec, never a torn or reordered field.
     * It does NOT make an element-level walk atomic — a concurrent push
     * or removal can still shift a slot past a walker mid-pass — which
     * is the tolerance vec.h's contract is about and which every
     * remaining walker states for itself.  A reader that needs a
     * CONSISTENT SET rather than a live one reads the published
     * `kraftMembershipView` instead (KRAFT_MEMBERSHIP_HOLD, below);
     * this field serves the readers whose question is about a LIVE node
     * (matchIndex, nextIndex, the client, the consensus snapshot), which
     * no value view can answer. */
    vecPtr *_Atomic nodes;

    /* WHICH RUN THIS CONTAINER IS, set once at construction and stable
     * across the END's swap (the swap exchanges the two `nodes` vecs,
     * never the containers), so a seat into this container knows which
     * `kraftNode::role` slot it writes. */
    kraftMemberRun run;
} kraftNodes;

#define _NODES_OLD(state) (&(state)->nodesOld)
#define _NODES_NEW(state) (&(state)->nodesNew)
#define NODES_OLD_NODES(state) (_NODES_OLD(state)->nodes)
#define NODES_NEW_NODES(state) (_NODES_NEW(state)->nodes)
// #define kraftOperatingUnderJointConsensus(state) (NODES_NEW_NODES(state) !=
//  NULL)
/* THE THREE CONFIGURATION PHASES, both index-based.
 *
 * OldNew — a JOINT_CONSENSUS_START is appended and its END is not: the
 *   configuration is C_old u C_new (OLD and NEW hold them), and quorum
 *   needs a majority of each.
 * New   — the JOINT_CONSENSUS_END is APPENDED and its index has not
 *   committed: the configuration is C_new ALONE (Ongaro §4.1 — the
 *   latest configuration in the log, committed or not), and quorum
 *   reads C_new.  The vecs still hold (OLD = C_old, NEW = C_new): the
 *   OLD<-NEW swap rides the END's COMMIT, because the swap is also what
 *   narrows the AppendEntries fan-out, and a member the round removes
 *   must still receive that entry and learn it committed before it can
 *   retire itself.  The phase lasts one commit round.
 * Neither — OLD is the configuration.
 *
 * Read these through kraftQuorumNodeSets / kraftReplicationNodeSets
 * (rpc.h) rather than branching on them by hand: those two are where
 * "which sets must agree" and "which sets still receive frames" are
 * written down, and they differ only in the New phase. */
#define kraftOperatingUnderJointConsensusOldNew(state)                         \
    (!!(state)->jointConsensusStartIndex)
#define kraftOperatingUnderJointConsensusNew(state)                            \
    (!!(state)->jointConsensusEndIndex)
#define kraftOperatingUnderJointConsensusAny(state)                            \
    (kraftOperatingUnderJointConsensusOldNew(state) ||                         \
     kraftOperatingUnderJointConsensusNew(state))

#define kraftRpcHasJointConsensusStart(state, rpc)                             \
    ((rpc)->previousIndex >= (state)->jointConsensusStartIndex)

typedef enum kraftRunMode {
    KRAFT_RUN_MODE_INVALID = 0,
    KRAFT_RUN_MODE_RAFT = 1,
    KRAFT_RUN_MODE_STANDALONE,
} kraftRunMode;

/* Leadership Transfer (Raft thesis §3.10)
 * Enables zero-downtime leader changes for maintenance operations */
typedef enum kraftTransferState {
    KRAFT_TRANSFER_NONE = 0,
    KRAFT_TRANSFER_CATCHING_UP, /* Target follower is catching up to leader's
                                   log */
    KRAFT_TRANSFER_READY,       /* Target is caught up, ready to take over */
    KRAFT_TRANSFER_TIMEOUT      /* Transfer failed due to timeout */
} kraftTransferState;

/* THE CONTRACT FOR THIS ENTIRE STRUCT: the state's owner (`ownerId`).
 *
 * Every field is read and written by acts of the state's owner: Begin
 * and Poll (the embedder's VERB run and its watch), the driver
 * (kraftRpcSendHeartbeat's kraftTransferLeadershipProcess once per
 * beat), the receive pass (kraftRpcProcess: Declined and the deferred
 * cancel's drain), the joint-END drive, the promotion's backstop
 * (kraftTransferLeadershipCancelLocked) and both submit gates
 * (kraftTransferIsBlocking, which MUTATES — it retires an expired or
 * stint-stale marker in place).  So `state` and `timeout`, which the
 * blocking predicate and the driver read TOGETHER, are never torn: the
 * relation between the fields holds by the owner's program order.
 *
 * kraftTransferLeadershipCancelDeferred raises a request applied at the
 * next drain (the protocol is at cancelPending below).
 * kraftTransferLeadershipCancel is THE TEST HARNESS EPISODE TERMINAL,
 * and its caller set is closed to kraftTestRunner.c's teardowns and the
 * embedder's self-tests; product step-downs use the deferred request.
 * kraftTransferLeadershipAbandon, and kraftTransferLeadershipPoll's
 * inactive-handle arm, touch the caller's kraftTransferHandle only. */
typedef struct kraftLeadershipTransfer {
    /* THE TARGET'S IDENTITY, never its address.
     *
     * A kraftNode's lifetime is the state's arena's, and the arena
     * releases a node when its HOLDS have departed
     * (INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS).  This record
     * outlives every call stack — it stands from Begin to the episode's
     * terminal, up to two election timeouts — so a pointer here is an
     * address with NO HOLD BEHIND IT, and neither conjunct of the
     * release predicate discharges it: the drain samples an idle gate
     * between two transfer readers seconds apart, frees the node, and
     * the next reader dereferences it.  Stored as an id, it is a
     * question every reader can ask of the live configuration
     * (kraftStateNodeByIdLocked, under the reader gate), and a resolve
     * that finds nothing is this episode's terminal rather than a
     * dangling deref: KRAFT_TRANSFER_STATUS_TARGET_DETACHED.
     *
     * WHETHER A TARGET IS NAMED IS `state != KRAFT_TRANSFER_NONE`,
     * never `targetId != 0`.  The terminal clears this field with the
     * rest of the live fields, but 0 is NOT a sentinel: kraft's own
     * simulator numbers nodes from zero, so an id of 0 is a legitimate
     * peer and a reader that spells "no target" as zero reads it as
     * absent.
     *
     * THE SAME DECISION THE HANDLE ALREADY MADE, for the same reason
     * (leadershipTransfer.h, kraftTransferHandle.targetId). */
    kraftNodeId targetId;
    /* Current state of the transfer.  A plain owner field: written and
     * read only by the state's owner, under the struct contract above. */
    kraftTransferState state;
    uint64_t startTime; /* When the transfer was initiated */
    uint64_t timeout;   /* Transfer deadline (typically 2x election timeout) */
    /* THE LEADERSHIP STINT THIS TRANSFER BELONGS TO — self->consensus
     * .leaderTerm as of Begin.  A transfer is meaningful only while the
     * node that armed it still leads under the term it armed it in: the
     * freeze it imposes is a promise about OUR log frontier, and the
     * TimeoutNow it sends is an invitation we are only entitled to
     * extend while we hold the leadership being transferred.
     *
     * Before this field, "a transfer never survives its owner's loss of
     * leadership" was true only because every step-down site remembers
     * to call Cancel — five sites across three files, on three threads,
     * with nothing checking them.  That is an invariant with no owning
     * enforcer: correct today, and silently broken by the first future
     * role transition that forgets.  Stamping the stint moves the
     * invariant from "every exit remembers" to "the driver verifies",
     * so a marker that outlives its stint by ANY path is retired at the
     * next tick or the next submit rather than freezing writes for a
     * leadership the node no longer holds.
     *
     * 0 means "unstamped", matching the leaderTerm convention the submit
     * fences already use for roles forced outside the election path (the
     * test harness): an unstamped transfer is not stint-checked. */
    kraftTerm leaderTerm;
    /* THE TARGET TOLD US IT WOULD NOT CAMPAIGN — set by the declined
     * frame's handler immediately before it cancels, read once by the
     * outcome stamp, cleared with the rest of the episode.
     *
     * WHY A FLAG AND NOT A CLASSIFIER ARM.
     * `kraftTransferClassifyTerminal` INFERS an outcome from the state
     * at the terminal, the stint's staleness and who leads now — that
     * is its whole job, and being a pure function of those is what lets
     * a self-test hold every arm of it without a cluster.  A decline is
     * not an inference: it is a FACT THE OTHER END REPORTED, and no
     * combination of local state distinguishes "the target said no"
     * from "the target has not answered yet".  So it is recorded where
     * it is learned and read where the verdict is written, and the
     * classifier stays pure.
     *
     * Plain (not atomic) like the fields around it: every reader and
     * writer is the state's owner. */
    bool declinedByTarget;
    /* WAS A TIMEOUTNOW SENT FOR THIS EPISODE?  Raised at the one send
     * site (sendTimeoutNow, the owner's act) BEFORE the frame
     * leaves, and cleared with the episode after the outcome record
     * has copied it.  It is the fact the terminal state cannot carry:
     * the expiry funnel overwrites READY with TIMEOUT, and a deliberate
     * cancel at READY reads OK, so neither says whether an invitation is
     * out.  An invitation cannot be revoked — the target campaigns on
     * any TimeoutNow at or above its own term, asynchronously — so a
     * caller that must say "nothing changed" needs exactly this fact.
     *
     * COUNTED, NOT FLAGGED, because an invitation is RE-SENT
     * (timeoutNowResendDue) and each copy is answered — or not — on its
     * own: a decline answers ONE copy, and a later copy still in flight
     * when a decline lands can be accepted once an operator lifts the
     * condition that declined the first.  `invitationDeclines` counts the
     * declines received for THIS episode (both arms, after the identity
     * guard), so "every invitation was declined" is exactly
     * declines >= sends.  Both are cleared with the episode after the
     * outcome record has copied them. */
    uint32_t invitationSends;
    uint32_t invitationDeclines;
    /* The target's matchIndex AS OF THE LAST DEADLINE GRANT — a
     * watermark, not a live position, and the distinction is the whole
     * point.  Written at Begin (initial grant) and at each granted
     * re-drive extension; NEVER written by the driver, which would
     * silently erase the evidence by tracking the target's current
     * position instead.
     *
     * It answers exactly one question: "has the target replicated
     * anything new since the last time we paid it more clock?"  A
     * re-drive extends the deadline only when the answer is yes, which
     * is what keeps a transfer's lifetime a function of replication
     * progress rather than of the caller's retry rate. */
    kraftRpcUniqueIndex targetMatchIndex;
    /* When TimeoutNow was last sent for THIS transfer (0 = never).
     * RATE LIMIT, not bookkeeping.
     *
     * TimeoutNow is idempotent PER RPC — it tells the target to start an
     * election, and a target that already did is unaffected — but it is
     * NOT idempotent PER CADENCE, and that distinction was learned the
     * expensive way.  A READY re-send arm firing every heartbeat
     * produced 442 forced elections in 19 minutes across three nodes
     * (kraft_timeout_now_honored_total 86/183/173) and cut accepted
     * writes 723 -> 92: each honored TimeoutNow starts a target election
     * at term+1, which deposes the current leader, whose step-down
     * cancels the transfer (kraft_transfer_expired_total stayed 0
     * everywhere — nothing ever reached its deadline); the storm's next
     * PROMOTE arms another, and the cycle repeats at heartbeat cadence.
     * A target that honored one TimeoutNow and LOST reverts to follower
     * and honors the next at term+2, so re-sending faster than an
     * election can conclude manufactures depositions rather than
     * retrying a lost message.
     *
     * The meaningful re-send period is one election-timeout interval:
     * the span after which the target's election has provably concluded,
     * so a re-send is a retry and not a fresh deposition. */
    uint64_t lastTimeoutNowMs;
    /* When this transfer entered KRAFT_TRANSFER_READY (0 = never).
     *
     * THE ANCHOR FOR THE WRITE-OUTAGE MEASUREMENT.  READY is the phase
     * in which kraftTransferIsBlocking refuses every submit on the
     * group, and nothing measured how long that lasted: the refusal
     * counter is driven by client retry RATE, so a full-deadline freeze
     * that happens to fall between two retries reads as zero.
     *
     * Stamped once, at the gate transition into READY, and consumed at
     * whichever terminal retires the transfer — which is why it lives
     * on the transfer rather than in a file-static: expiry and
     * cancellation are distinct terminals reached from distinct
     * threads, and every group carries its own transfer.  Cleared with
     * the rest of the struct, so a fresh transfer never inherits a
     * previous freeze. */
    uint64_t readyEnteredMs;
    /* THE EPISODE IDENTITY.  Incremented on every ARM (the total init
     * in Begin) and never anywhere else, so the value standing here is
     * "which transfer is currently armed"; 0 means no transfer has
     * ever been armed on this state.  A re-drive of the SAME target is
     * the same episode and does NOT bump it — a caller awaiting that
     * transfer is awaiting the episode it already named.
     *
     * NOT CLEARED BY A TERMINAL.  Every other field above is zeroed
     * when the transfer retires; this one and the record below survive
     * it, and that is the whole reason they exist.  A caller holding
     * an episode identity can ask "how did MY transfer end?" after the
     * struct has been recycled — the question the pre-record shape
     * could not answer at all, because a poll arriving after the
     * terminal read a zeroed struct and reported "nothing in flight",
     * which reads identically to "it never armed". */
    uint64_t seq;
    /* THE OUTCOME RECORD — the last episode's terminal, stamped at the
     * single freeze-accounting site (transferCancelLocked) BEFORE the
     * live fields are zeroed, so it is written exactly once per
     * episode on every terminal path: the at-READY cancel, the expiry
     * funnel, the stint-stale retirement, the step-down cancels and
     * the deferred-cancel drain.
     *
     * READ BY IDENTITY, NEVER BY RECENCY.  A reader matches its own
     * `seq` against `last.seq`: equal is its own verdict, LOWER means
     * a later episode has been armed since (SUPERSEDED — never the
     * successor's outcome), higher is impossible.
     *
     * `outcome` holds a `kraftTransferStatus`, which is declared in
     * leadershipTransfer.h — the header that INCLUDES this one, so the
     * type is not nameable here.  It is stored in its underlying width
     * and produced by exactly one function, kraftTransferClassifyTerminal
     * (pure and total over the terminal states), which is also the only
     * sanctioned way to read it back. */
    struct {
        uint64_t seq; /* which episode this describes; 0 = none yet */
        kraftNodeId target;
        kraftTerm leaderTerm;
        int32_t outcome; /* a kraftTransferStatus value — see above */
        uint64_t endedMs;
        bool invitationSent;        /* a TimeoutNow was sent */
        bool invitationOutstanding; /* a sent copy was not declined */
    } last;
    /* A CANCEL REQUESTED AS A LEVEL, raised mid-act and applied at the
     * next drain — all acts of the state's owner.
     *
     * WHY A REQUEST RATHER THAN A CANCEL, at each of its raisers: a
     * leader's own append can reach the JOINT_CONSENSUS_END commit
     * transition whose new voter set excludes this node
     * (configUndoRunEndCommitTransition, rpc.c), and the deposition
     * funnel kraftStepDownToFollower (rpc.c) runs mid-frame; applying
     * the cancel in the middle of either act is a schedule change.
     *
     * RAISED by kraftTransferLeadershipCancelDeferred — one store.
     *
     * APPLIED by kraftTransferLeadershipCancelDrain, TOTAL: it
     * exchanges this flag back to false and runs the terminal.  THREE
     * passes drive it, in the order that reaches it:
     *   1. kraftLeaderJointEndDrive's APPENDED arm, immediately past the
     *      act that raised the request;
     *   2. the next receive pass — the first act of kraftRpcProcess, and
     *      the one that matters after a step-down, because
     *      kraftStepDownToFollower STOPS the heartbeat timer that beats
     *      the driver;
     *   3. the driver's backstop — the first act of
     *      kraftTransferLeadershipProcess.
     * kraftTransferLeadershipCancelLocked consumes a standing request
     * too — it clears this flag before retiring the marker — so
     * kraftRpcPromoteToLeader's fresh-stint backstop is a fourth
     * consumer for whatever it finds pending at a promotion.  The
     * applied cancel is idempotent (transferCancelLocked no-ops on an
     * already-retired transfer).
     *
     * SAFE TO DEFER, because no TimeoutNow can follow the step-down that
     * raised it: BECOME(FOLLOWER, ...) runs before the request in
     * kraftStepDownToFollower, and both emitters sit inside
     * kraftTransferLeadershipProcess's decision region, below its
     * transferStintIsStale test, which reads !IS_LEADER and
     * retires the marker.  Semantically free for the same reason: a
     * transfer whose leader has stepped down blocks nothing — the submit
     * gates in kraft.c and rpcLeader.c refuse on role before they ever
     * consult kraftTransferIsBlocking, and kraftTransferIsBlocking
     * itself retires the marker on that same stint test and on the
     * deadline — so a drain that never ran still cannot leave a freeze
     * standing.  A plain owner field. */
    bool cancelPending;
} kraftLeadershipTransfer;

/* ReadIndex Protocol (Raft thesis §6.4)
 * Enables linearizable reads without writing to the log */
typedef struct kraftReadIndexRequest {
    /* THIS ROUND'S IDENTITY — the ONLY key any lookup matches on.
     * Minted from kraftReadIndex.roundSeq by the state's owner, in the
     * same act that publishes the request, so no window exists
     * in which a request is visible without an id.  Never 0: 0 is
     * reserved for "no round", which is what makes a release for a
     * round that was never armed an unambiguous no-op.
     *
     * The index VALUE cannot serve as the key.  Two rounds armed while
     * commitIndex is unmoved carry the SAME index and completely
     * different arm instants, and the §6.4 safety argument quantifies
     * over the ARM INSTANT: a round is admissible only if a majority
     * recognised this leader at some instant AT OR AFTER that round
     * armed.  Keyed by index, the oldest slot bearing a value answered
     * every readiness question for that value — and the oldest slot is
     * the one with the weakest obligation, so the aliasing was
     * systematically biased toward admitting a newer round on an older
     * round's certificate, whose echoes predate the newer round's arm. */
    uint64_t roundId;
    /* The leadership view this round armed under.  A predicate, not a
     * tiebreaker: the role-transition retirement removes every round
     * whose view the state has left, and the embedder's one-sided term
     * admission reads the same quantity.  Kept full-width and separate
     * from roundId rather than packed into it — packing would cap the
     * sequence width and force a decode rule at every consumer. */
    kraftTerm armTerm;
    kraftRpcUniqueIndex readIndex; /* commitIndex when read was initiated */
    uint64_t requestTime;       /* When the request was created (for timeout) */
    uint64_t confirmationRound; /* THIS round's own id, restated at the
                                 * instant its confirmation landed.  It used
                                 * to record the state's current GENERATION,
                                 * which attributes one round's confirm to
                                 * whatever generation happened to be live. */
    bool confirmed;             /* True once majority confirms leadership */
    /* SEND-STAMP freshness (replaces the retired per-peer
     * appendSendTotal baseline array).  armStamp is the leader's
     * per-state monotone AE send-stamp sequence AT THIS READ'S ARM;
     * peer p confirms this read iff its lastEchoedSendStamp exceeds
     * armStamp — i.e. p has PROCESSED an AppendEntries stamped
     * strictly after the arm.  The retired cumulative-counter
     * pigeonhole (appendAckTotal > sendTotal-at-arm) was safe but
     * liveness-broken: any window of un-ackable sends (peer restart,
     * pause, partition — frames dead with the connection or dropped
     * at recv) permanently inflated the baseline-vs-ack offset, so
     * every later confirm needed gap-many EXTRA heartbeats and
     * starved past every read window (measured: send=196 ack=176
     * matchIndex-current, reads refusing forever while replication
     * was healthy).  Stamps carry send IDENTITY, so lost sends
     * simply never echo — the next processed heartbeat confirms
     * within one RTT, no cumulative drift possible. */
    uint64_t armStamp;
    /* THE STAMP IS NOT TAKEN BY THE ARMING THREAD.  A round is pushed
     * with `armPending` raised and NO baseline; the state's owner
     * stamps it in the same act as the broadcast that follows.  Until
     * then the round counts NO peer evidence — an unstamped round has
     * no baseline to be fresher than, so admitting an echo against it
     * would be admitting evidence about an unknown instant.  It is
     * conservative in exactly the direction safety wants, and it costs
     * nothing in the one case where no send is involved: a sole voter
     * confirms on its own membership, which the peer walk never
     * reaches. */
    bool armPending;
} kraftReadIndexRequest;

/* Leader-side tracking for a forwarded ReadIndex (KRAFT_RPC_READ_INDEX).
 * The leader runs its normal readIndex protocol (a kraftReadIndexRequest in
 * pendingReads) and, once that readIndex confirms, replies the confirmed index
 * to the original requester.  This carries the "whom to reply to" association
 * the local-read path does not need. */
typedef struct kraftReadIndexForwarded {
    kraftNodeId requesterNodeId;   /* who to reply to (re-resolved at drain) */
    uint64_t requestId;            /* requester's correlation id */
    uint64_t roundId;              /* THE round this forward is gated on,
                                    * matched exactly — never by index value,
                                    * which two live rounds can share */
    kraftRpcUniqueIndex readIndex; /* the index the requester must reach */
    uint64_t requestTime;          /* for timeout cleanup */
} kraftReadIndexForwarded;

typedef struct kraftReadIndex {
    vecPtr *pendingReads; /* vecPtr of kraftReadIndexRequest* */
    vecPtr
        *forwardedReads;         /* vecPtr of kraftReadIndexForwarded* (leader).
                                  * Pointer write-once at Init; contents under `lock` */
    uint64_t currentRound;       /* Current heartbeat round number */
    uint64_t lastConfirmedRound; /* Last round that achieved quorum */
    /* MONOTONE ROUND-ID MINT.  Advanced only under `lock`, in the same
     * acquisition that publishes the request the id belongs to.  Never
     * reset: uniqueness for the state's whole life is strictly stronger
     * than the per-leader-term uniqueness the safety argument needs,
     * and it removes any reset discipline at election.  0 is never
     * minted, so it stays available as the "no round" value. */
    uint64_t roundSeq;
    /* ReadIndex round outcome counters (observability).  A "round" is a
     * currentRound generation armed by kraftReadIndexBeginRound.
     *   roundsConfirmedFresh     — rounds that reached a majority of
     *     POST-ARM heartbeat acks and confirmed their pending reads
     *     (the honest, live-quorum confirmation the freshness fix
     *     enforces).  Surfaced as readindex rounds_confirmed_fresh.
     *   roundsExpiredUnconfirmed — pending reads dropped by the timeout
     *     sweep in kraftReadIndexProcess without ever confirming (the
     *     partitioned/superseded-leader path that now correctly declines
     *     to serve).  Surfaced as readindex rounds_expired_unconfirmed.
     * Monotonic; leader-local; same idiom as currentRound/lastConfirmedRound.
     */
    uint64_t roundsConfirmedFresh;
    uint64_t roundsExpiredUnconfirmed;
    /* FORWARD-SERVICE outcome counters (this node as forward target).
     * Every KRAFT_RPC_READ_INDEX received lands in exactly one bucket,
     * so a requester-side "leader replied failure" is discriminable
     * without a wire change:
     *   fwdOkReplied        — drain replied success (round confirmed)
     *   fwdFailNotLeader    — immediate: receiver not the leader
     *   fwdFailBegin        — immediate: kraftReadIndexBeginRound refused
     *     (not-leader race / readIndex disabled / alloc)
     *   fwdFailAllocOrPush  — immediate: fwd tracking alloc/push failed
     *   fwdFailTimeout      — drain replied failure: round did not
     *     confirm within the forward window
     *   fwdHeldObserved     — NOT a bucket: an observation count of the
     *     test instrument's confirmation hold biting a forwarded round
     *     (its own docblock below) */
    uint64_t fwdOkReplied;
    uint64_t fwdFailNotLeader;
    uint64_t fwdFailBegin;
    uint64_t fwdFailAllocOrPush;
    uint64_t fwdFailTimeout;
    /* CONFIRMATION-HOLD OBSERVATIONS ON THE FORWARDED ARM (the hold's
     * contract is in readIndex.h).  EDGE: one advance per forward-drain
     * scan that passes a forwarded read whose gating round still has a
     * slot, is unconfirmed, and is being withheld by the hold at that
     * scan's instant — the same predicate the requester evaluates for a
     * LOCAL round, evaluated where a FORWARDED round actually lives.
     * Without it a held forwarded round is observable nowhere: the
     * leader holds no consumer handle for it, and the requester's
     * handle returns at its remote arm without ever testing the hold.
     * The embedder reads this counter's advance across its own call
     * into kraft and fires the level's marker once per unit, because
     * kraft cannot reach the marker registry.  Monotone; written under
     * `lock` by the drain, whose only caller is the AE-OK path — so the
     * write and the embedder's delta read are one thread's. */
    uint64_t fwdHeldObserved;
    /* Monotone AE send-stamp sequence (this state as leader).  Every
     * AppendEntries that asks an answer carries ++sendStampSeq in its
     * timestamp field; the AE-OK reply echoes it, and per-peer
     * lastEchoedSendStamp records the highest echo.  ReadIndex arms
     * capture the current value as their armStamp.  Same
     * SINGLE WRITER, and that is what makes the stamp an IDENTITY.
     * Every increment happens inside a send on the state's owner, and
     * every arm reads it on that same thread immediately
     * before the broadcast it precedes (kraftReadIndexArmPendingStamps).
     * One thread's program order therefore totally orders "the arm read
     * S" against "this send took S+1", so an echo above S can only name
     * a send issued AFTER the arm — clauses (b) and (d) of
     * INV-READINDEX-ROUND, held by construction rather than by luck.
     * A plain increment is correct here for exactly that reason: it is
     * not a shared read-modify-write, and an atomic one would buy
     * nothing the exclusion does not already give.  Every sending entry
     * is a checked one (kraft.h, `ownerId`), so an off-owner send is
     * counted there, on `off_owner_entry_total`. */
    uint64_t sendStampSeq;
    /* Per-request confirmation deadline (ms).  A readIndex that is not
     * confirmed within this window is dropped/marked-not-ready, forcing the
     * embedder to re-issue it.  On a FRESHLY-FORMED cluster the leader's
     * confirming heartbeat round (waiting on still-settling followers) can
     * exceed the historical static 1000ms, so the read retry-storms and a
     * cross-shard operand read sees seconds of latency.  Embedder-tunable
     * (default KRAFT_READINDEX_TIMEOUT_MS when 0) so a forming/slow cluster can
     * widen it instead of thrashing — adaptive, not a fixed guess. */
    /* OWNERSHIP.  WRITE-ONCE: kraftReadIndexInit stores 0 and NO later
     * writer exists in the tree (the widening the sentence above offers
     * has no caller); read from every requesting thread. */
    uint64_t timeoutMs;
    /* THE CONFIRMATION HOLD (test instrument; contract and rationale in
     * readIndex.h).  `confirmHoldUntilMs == 0` means unarmed, which is
     * the production state and the only state a build without the
     * embedder's level hook can ever reach.  Armed, a confirmation pass
     * withholds `confirmed` from every round whose requestTime is at or
     * after `confirmHoldFromMs`, until wall-clock passes
     * `confirmHoldUntilMs` — the MANDATORY expiry — or the embedder
     * releases.  Owner-private, with the pool they govern. */
    uint64_t confirmHoldFromMs;
    uint64_t confirmHoldUntilMs;
    /* THE EXCLUSION for pendingReads + forwardedReads + currentRound +
     * lastConfirmedRound + the confirmation hold above is the state's
     * owner (`ownerId`): every public op (BeginRound, Process,
     * IsReadyRound, CompleteRound, RetireAllRounds, ConfirmHoldSet,
     * RoundConfirmHeld, ForwardReceive, ForwardDrain, ArmPendingStamps)
     * is an act of the owner — a checked entry or called only from one
     * — and every other thread reads a round through the embedder's
     * WATCHED cell, never this table. */
} kraftReadIndex;

/* ── THE LEADER SEND PATH'S OWNER ────────────────────────────────────
 *
 * Every AppendEntries this state puts on the wire — the periodic
 * heartbeat, the read-confirmation heartbeat, the entries a submit
 * appended, a deferred catch-up batch — is emitted by ONE thread.
 *
 * WHY A SINGLE WRITER RATHER THAN A LOCK.  The send path writes four
 * things no per-field qualifier can make consistent: the per-state
 * send-stamp sequence `readIndex.sendStampSeq`, the per-peer stamps in
 * `leaderData`, the heartbeat cadence PAIR
 * (`lastHeartbeatBroadcastMonoMs`, `lastHeartbeatBroadcastTerm`), and
 * `lastLeaderContactMs`.  (That last one ALSO has a second writer, the
 * follower AppendEntries arm; it is an `_Atomic` last-writer-wins instant
 * governed by its own declaration, and needs no single writer — the
 * three before it are what this contract is for.)  The cadence pair
 * gates CHECK-QUORUM, whose false arm DEPOSES this node, so a reader
 * that sees one half of the
 * pair updated gets a schedule the protocol has no rule for; and the
 * stamp sequence is the whole evidence of a read round's identity, so
 * a lost increment makes two different sends indistinguishable.  A
 * mutex around all of it would have to be held across an N-peer
 * encode-and-send fan-out and, through the check-quorum step-down
 * funnel, across every submit.  Restoring the single writer removes the
 * need for the lock instead of paying for it.
 *
 * THE SINGLE WRITER IS THE STATE'S OWNER (`ownerId` below).  Every
 * entry that sends — the heartbeat timer, a mint, a frame, a promotion,
 * a transfer, a read round's Begin — is a checked entry reached on the
 * owner, so each send is made inline, in the program order of the act
 * that owes it.  There is no post and no handoff. */

#define KRAFT_ENTRIES(state) (&(state->log.kvidx))
#define kraftHasLeader(state) (!!state->leader)
/* Raft-paper election-timeout upper bound (ms) — the fallback for
 * config.electionTimeoutMaxMs when the embedder provides no configured
 * bound of its own. */
#define KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS 500u

/* Raft-paper election-timeout LOWER bound (ms).  §9.6 specifies the
 * pre-vote refusal against the MINIMUM election timeout ("a server
 * refuses a pre-vote if it has heard from a current leader within the
 * minimum election timeout") — a different quantity from the upper
 * bound above, and not derivable from it. */
#define KRAFT_ELECTION_TIMEOUT_MIN_FALLBACK_MS 150u

/* Raft's liveness premise `broadcastTime << electionTimeout`, as the
 * integer margin every embedder of this library enforces between its
 * heartbeat interval and its election LOWER bound (election_min >=
 * MARGIN x heartbeat).  Named here, once, because kraft derives the
 * heartbeat-scale apply-pass budget from it when the embedder supplies
 * no heartbeat interval (config.applyPassBudgetMs == 0): lower bound /
 * MARGIN is the heartbeat interval the margin implies.  An embedder's
 * config resolver can clamp with this same constant. */
#define KRAFT_ELECTION_MIN_HEARTBEAT_MARGIN 5u

/* ONE MEMBER OF A PUBLISHED MEMBERSHIP VIEW — BY VALUE.
 *
 * VALUES, NOT `kraftNode *`, and that is a design decision rather than
 * an economy.  A view of pointers hands every walker the same
 * escaping-interior-pointer class the address lookup already had (a
 * `node->client->ip.ip` carried out of the walk to a caller that
 * outlives it), and it makes the view's usefulness depend on node
 * lifetime.  A value row is independent of both: a walker holding one
 * holds no address kraft can free.
 *
 * Where a reader genuinely needs the LIVE `kraftNode` — the recv path's
 * sender resolvers, the election owner's ballot fold — it is already on
 * the mutating thread or already inside the arena's reader scope, and
 * it keeps reading the vecs. */

/* THE LEADER'S REPAIR SLOT PER PEER, as one name table: EMPTY, BATCH (an
 * entries batch on the wire), RESERVED (an install taken, nothing
 * produced), SHIPPING (its payload produced, its chunks going out a range
 * at a time), ARMED (the peer holds the whole payload), read from the four
 * words that define it (kraftLeaderSlotStateOf, rpc.h; the words' contract at
 * kraftConsensus.leaderData).  One table names them, so the stamped
 * catch-up line, the published peer column and the enum cannot drift.
 * KRAFT_LEADER_SLOT__COUNT is no state: it names a slot nobody took, and
 * kraftLeaderSlotStateName renders it "unknown". */
#define KRAFT_LEADER_SLOT_STATES(X)                                            \
    X(EMPTY, "empty")                                                          \
    X(BATCH, "batch")                                                          \
    X(RESERVED, "reserved")                                                    \
    X(SHIPPING, "shipping")                                                    \
    X(ARMED, "armed")
typedef enum kraftLeaderSlotState {
#define KRAFT_LEADER_SLOT_ENUM_(name, str) KRAFT_LEADER_SLOT_##name,
    KRAFT_LEADER_SLOT_STATES(KRAFT_LEADER_SLOT_ENUM_)
#undef KRAFT_LEADER_SLOT_ENUM_
        KRAFT_LEADER_SLOT__COUNT
} kraftLeaderSlotState;

/* A MEMBER'S PEER COLUMNS — this state's replication record of the member
 * and its last send stamps, as the OWNER took them.
 *
 * OWNER-TAKEN: the owner's publication (kraftGroupSnapshotPublish) reads
 * them from the live node inside its own section and records them per
 * node id (`kraftState.groupLastPeers`); a membership-only publication,
 * on whatever thread opened the section, COPIES the owner's last take for
 * the same node id and never reads a node's leader record itself.  So a
 * reader holding `group.owned` holds columns one owner took at one pass;
 * `taken` false (no owner take for that node yet) is "unknown", never a
 * zero reading of a live peer.
 *
 * `slot` is the member's one repair slot as the owner took it, named by
 * the pure kraftLeaderSlotStateOf over the three plain owner words that
 * define it (`catchupInFlightSinceMs`, `installMinCovered`,
 * `installRequest`, kraftConsensus.leaderData).  The take is the only
 * read of those words off the leader's own drive, and it is on the owner
 * inside its section, so an off-owner reader learns the slot only from
 * this column.  A REPORT: every decision keeps reading the live words on
 * the owner.  Meaningful only while this state leads the group.
 *
 * `stint` is the record stint the take was taken from (leaderData.stint):
 * a membership-only publication copies the owner's last take for a member
 * only while that take's stint equals the live object's, so a member that
 * left and returned — a fresh object or a seeded record, inside one
 * section or across several — reads not taken until the owner takes its
 * new stint, never its previous stint's columns.  The owner's take
 * records exactly the members it names.  An identity: no STATS row
 * renders it.
 *
 * `installRequestTotal`, `installLostTotal`, `recordInstallsShipped` and
 * `shipRewindTotal` are the leader record's install counts as the owner took
 * them (leaderData; kraftInstallDriveCause). */
typedef struct kraftMemberPeerColumns {
    bool taken;
    kraftRpcUniqueIndex nextIndex;
    kraftRpcUniqueIndex matchIndex;
    uint64_t appendSendTotal;
    uint64_t appendAckTotal;
    bool catchupPending;
    kraftLeaderSlotState slot;
    uint64_t lastObservedTerm;
    uint64_t realAppendSendUs; /* kraftStateNowUs domain */
    uint64_t heartbeatSendUs;  /* kraftStateNowUs domain */
    kraftParticipation participation;
    uint64_t stint;
    uint64_t installRequestTotal[KRAFT_INSTALL_DRIVE__COUNT];
    uint64_t installLostTotal;
    uint64_t recordInstallsShipped;
    uint64_t shipRewindTotal;
} kraftMemberPeerColumns;

typedef struct kraftMembershipMember {
    kraftNodeId nodeId;
    kraftRunId runId;
    char host[KRAFT_INET6_ADDRSTRLEN];
    int port;
    /* The member's role IN THE RUN THIS ROW BELONGS TO (a node in both
     * runs has two rows, each with its own role). */
    kraftMemberRole role;
    /* The member's transport endpoint as its entry stated it (kraftNode). */
    char endpoint[KRAFT_MEMBER_ENDPOINT_LEN];
    bool isSelf;
    bool inOld;
    bool inNew;
    bool verified;
    /* The member's per-member SILENCE half: the monotonic millisecond of
     * the last frame this state took from it (kraftNodeLastContact), as
     * the record was taken.  0 = never heard.  Authoritative exactly when
     * the record's scalar half is (`group.owned`); a reader computes the
     * silence against its own clock. */
    kraftTimestamp lastHeardMs;
    /* THE PEER COLUMNS (contract at kraftMemberPeerColumns). */
    kraftMemberPeerColumns peer;
} kraftMembershipMember;

/* THE GROUP SNAPSHOT'S SCALAR HALF — what a thread other than the
 * state's owner may know about the group, as ONE tuple.
 *
 * It lives INSIDE the published membership record (`group`, below), so
 * the group has ONE publication: the record a membership section
 * publishes and the record the owner publishes at the end of every owner
 * act (kraftGroupSnapshotPublish) are the same object type in the same cell,
 * displacing one another, read by one acquire.  The membership half (the
 * phase indices, the epoch, the members with roles, endpoints and
 * silence) and this half are therefore never two loads.
 *
 * `owned` IS THE CONTRACT.  True only when the tuple was taken ON THE
 * STATE'S OWNER with an owner registered: one writer took every field in
 * its own program order, so the tuple is one instant of the group.  A
 * membership section that publishes from any other thread does not
 * re-take the tuple — it COPIES the last owned one (or the empty one),
 * so a scalar half is never assembled from fields other threads were
 * writing.  A reader that needs the scalars tests `owned` first
 * (kraftGroupSnapshotAcquire answers false without it); one that needs
 * newer values waits one owner act.
 *
 * `seq` is the owner's publication count (0 = never published by the
 * owner); it never moves on a membership-only publication. */
typedef struct kraftGroupSnapshot {
    bool owned;
    kraftOwnerId owner;
    uint64_t seq;
    uint64_t takenUs; /* kraftStateNowUs at the take */
    bool leaderKnown;
    kraftNodeId leaderId; /* 0 with leaderKnown false */
    kraftTerm term;
    kraftRole role;
    kraftRpcUniqueIndex commitIndex;
    kraftRpcUniqueIndex lastApplied;
    kraftRpcUniqueIndex materializedIndex;
    kraftRpcUniqueIndex visibleIndex;
    kraftTerm termCommitTerm;
    kraftRpcUniqueIndex termCommitIndex;
    /* The standing snapshot bound: (index, term, shape) and the
     * configuration epoch in effect at it.  The bound's configuration
     * BYTES are not carried: no reader off the owner consumes them (the
     * install producer captures its own cut, which is not the standing
     * bound). */
    kraftRpcUniqueIndex boundIndex;
    kraftTerm boundTerm;
    kraftSnapshotBoundShape boundShape;
    kraftViewConfigEpoch boundEpoch;
    /* The durable vote binding and its two counters (kraftVote), and the
     * F(term) level (kraftLeaderLacksCurrentTermEntry) — the scalars a
     * STATS reader renders beside the tuple above. */
    kraftRunId votedFor;
    uint64_t termVoteBootLoads;
    uint64_t votesRefusedByDurableRecord;
    bool leaderLacksCurrentTermEntry;
} kraftGroupSnapshot;

/* THE PUBLISHED MEMBERSHIP VIEW — one immutable object carrying the
 * node SETS AND the phase indices, so a decision taken off the mutating
 * thread is taken against ONE self-consistent configuration.
 *
 * THE PHASE IS INSIDE IT, deliberately.  A reader that takes the phase
 * from one object and the sets from another can straddle a fold and
 * evaluate MAJORITY(C_new) against a NEW set that has not been
 * materialised — and MAJORITY(0) == 1 with the leader counting itself,
 * so that is not a partial constraint but NO constraint.  R16 states
 * the repair and this type is it: fields a reader must see together are
 * read through ONE snapshot accessor.
 *
 * `members[]` is `oldCount` rows then `newCount` rows; a node named by
 * both sets appears once in each run, with `inOld`/`inNew` set on both
 * copies, so a deduping renderer folds them without a second walk.
 * EACH RUN IS ORDERED VOTERS FIRST: the first `oldVoters` rows of the
 * OLD run and the first `newVoters` rows of the NEW run are that run's
 * voters, and the remaining rows are its learners.  That is what lets
 * `kraftQuorumViewSets` hand a quorum fold the voter PREFIX of a run
 * while `kraftReplicationNodeSets` hands the fan-out the whole run,
 * with no walker ever testing a role.
 *
 * LIFETIME: published by release store at the end of a membership
 * critical section, retired into the SAME arena every node row rides
 * and released under that unchanged conjunction.  Every view reader
 * enters the arena's reader scope, which is what makes that
 * conjunction's C2 TOTAL for views rather than one-reader-wide. */
typedef struct kraftMembershipView {
    /* monotone, assigned inside the section; moves only with a
     * MUTATION, so an owner publication that changed no membership
     * carries the generation of the membership it re-states */
    uint64_t generation;
    /* THE GROUP SNAPSHOT'S SCALAR HALF (contract at kraftGroupSnapshot):
     * this record IS the group's one publication. */
    kraftGroupSnapshot group;
    kraftRpcUniqueIndex jointStartIndex;
    kraftRpcUniqueIndex jointEndIndex;
    kraftRpcUniqueIndex jointEndRoundStart;
    kraftTerm viewConfigEpochTerm;
    kraftRpcUniqueIndex viewConfigEpochIndex;
    bool selfVoterEligible;
    uint32_t oldCount;
    uint32_t newCount;
    uint32_t oldVoters; /* <= oldCount: the OLD run's voter prefix */
    uint32_t newVoters; /* <= newCount: the NEW run's voter prefix */
    uint64_t builtUs;
    kraftMembershipMember members[];
} kraftMembershipView;

typedef struct kraftState {
    /* Voting details for ourself */
    kraftVote vote;

    /* Node details */
    kraftNodes nodesOld; /* old / current cluster nodes */
    kraftNodes nodesNew; /* new / joint consensus cluster nodes */

    /* KNOWN PEERS: node objects this state holds for peers that NO
     * configuration names — a sender whose request kraft answers
     * (kraftRpcCmdSenderNeed) and no configuration names, or a member a
     * configuration entry unseated.  A node is in at most one of: a
     * configuration run, this table.
     * An authenticated sender whose request kraft answers has two
     * producers, an embedder adapter's adoption of an unknown sender at
     * its handoff and the unit harness's
     * (kraftTest.c), and the leader an embedder's directory reports is
     * a third (kraftTest.c's directory, kadDriveGroupDirectoryLeader);
     * all end in kraftStateKnownPeerAdopt, one path, and an adoption
     * remembers a peer and never seats one.
     * A PROBE ASKS THE TABLE TOO (kraftRpcSendProbe).  An embedder that
     * knows the group's current leader keeps it here whenever no run
     * names it, so a removed node whose runs name no current member
     * still asks one.
     * The configuration only ever references node objects, and a seat
     * takes the object a run or this table holds before it makes one
     * (configSeatObjectFor_).  An object leaves a configuration two ways:
     *   - a WHOLE fold (a genesis or forced entry, or a bound's recorded
     *     configuration: configWholeFold_) unseats each member it leaves
     *     out into this table, so a later entry naming that id seats the
     *     SAME object, its per-peer counters intact;
     *   - a COMMITTED REMOVAL (the END that drops a member, on every node
     *     that commits it: configUndoRunEndCommitTransition) retires the
     *     departed member's object after its farewell
     *     (kraftStateRetireDepartedNode): scrubbed from every stored
     *     reference, this table included, then released.  A later
     *     re-admission seats a NEW object (kraftNodeNew), so per-peer
     *     counters restart at zero: count per object, never across a
     *     remove and a re-add.
     * Written only inside the membership section; released with the
     * state.
     * kraftStateKnownPeer{Find,Adopt,Take}, kraftStateResolvePeer. */
    vecPtr *knownPeers;

    /* Pluggable Functions.  WRITE-ONCE at attach (the embedder
     * adapter's attach, or the unit runner's install), before the
     * state's loop and tick exist; every slot is read-only thereafter. */
    kraftInternals internals;

    /* Reference back to the networking adapter.  WRITE-ONCE at attach
     * (before this state's threads start) and cleared at detach after
     * they are joined; read from every thread class between. */
    void *adapterState;

    /* Initial nodes to contact for bootstrap at startup.  kraft's OWN
     * COPIES of the caller's array, made by kraftStateInitRaft (the caller
     * keeps and frees its own) and released by the destructor; never
     * written between. */
    kraftIp **initialIps;
    uint32_t initialIpsCount;

    /* Node for ourself to track our own consensus data.  WRITE-ONCE at
     * construction; the pointer is read from every thread class. */
    kraftNode *self;

    /* CURRENT-TERM LEADER, NULL = honest unknown.  SINGLE-WRITER: every
     * store happens on the kraft processing context (AppendEntries /
     * vote-reply handlers, term adoption, promote, node detach).
     * MULTI-READER OFF-THREAD: leadership oracles read it from foreign
     * threads — kraftMultiRaftGetLeader via STATS repliers, shard
     * dispatch workers, and inter-node receive callbacks (the
     * transfer-request convergence check runs on a read worker).
     * _Atomic so those cross-thread loads are defined, and every writer
     * NULLs it on term adoption/step-down, so ANY reader that both
     * TESTS and USES the pointer MUST take exactly ONE
     * kraftLeaderSnapshot() — a check-then-rederef double load was a
     * live SIGSEGV (NULL->nodeId, fault_addr 0x80) when a term adoption
     * cleared the field between the two loads of
     * `leader && leader->nodeId`. */
    _Atomic(kraftNode *) leader;

    /* "Volatile state on all servers" */
    /* "index of highest log entry known to be committed
     * (initialized to 0, increases monotonically)"
     *
     * OWNERSHIP.  Writer: the state's owner (`ownerId`), which runs
     * kraftApplyCommitted — before any other thread exists, the embedder's boot
     * seed.  (With no owner registered, the embedder's own apply domain
     * stands in: e.g. a transport loop in raft mode, the submitting
     * thread's inline advance in standalone mode — ONE thread class at a
     * time, the kraftApplyCommitted single-writer contract stated below.)
     * Readers off the owner take the group snapshot (kraftGroupSnapshotAcquire)
     * once the owner publishes one; until then: the
     * read frontier (kraftReadIndexAwaitBeginEx), the AppendEntries
     * populate path, commit-await probes, the reshard pruner and every
     * STATS row — embedder worker threads, the kraft processing thread,
     * inter-node read workers and the adapter tick.  Order: RELEASE on
     * the store; ACQUIRE wherever the value is a read frontier or a
     * commit verdict;
     * RELAXED for observability and for the owner's own re-reads. */
    _Atomic kraftRpcUniqueIndex commitIndex;

    /* "index of highest log entry applied to state machine
     * (initialized to 0, increases monotonically)"
     *
     * OWNERSHIP.  Same single writer as `commitIndex` (they advance in
     * the same pass and roll back together), same reader classes.
     * Order: RELEASE on the store — a reader that sees index i applied
     * must see the apply that produced it — ACQUIRE on a decision read,
     * RELAXED for observability and for the owner's own re-reads inside
     * the apply loop, which are reads of its own writes.
     *
     * A cross-thread consumer that needs "the effect is irrevocably in
     * flight" wants `materializedIndex`, not this: lastApplied is
     * bumped PRE-apply. */
    _Atomic kraftRpcUniqueIndex lastApplied;

    /* Materialization frontier: highest index whose FULL effect has
     * COMPLETED — for a data (APPEND_ENTRIES) index, data.apply() returned true
     * (so the embedder's WAL write AND apply-mailbox enqueue ran); for a
     * NOOP_ON_ELECTION / JOINT_CONSENSUS control index, trivially (nil effect).
     * Unlike lastApplied (bumped PRE-apply at the top of the
     * kraftApplyCommitted loop), this is bumped POST-completion at the loop
     * tail, and ONLY on non-rolled-back iterations, so M>=i proves index i's
     * effect is irrevocably in flight to the MAP — never observed-absent by a
     * reader that respects this frontier.  It advances through control/no-op
     * indices (lastApplied's only read-path virtue) WITHOUT lastApplied's
     * pre-apply staleness.  _Atomic with release/acquire: the release publishes
     * the preceding enqueue/append so a cross-thread acquire of M>=i implies
     * enqueued>=i.  Monotone; initialized 0. */
    _Atomic kraftRpcUniqueIndex materializedIndex;

    /* THE APPLIED ENTRY'S OWN TERM, for the embedder (kraftStateApplyingTerm).
     * Written by the apply loop from the term out-parameter of the one
     * kvidxRead that reads the entry (so it is the term the entry was minted
     * under, never the node's current term), by the install with the
     * covered term, and by a standalone writer's range with the term its
     * rows carry, each BEFORE the callbacks it serves: `apply` and
     * `notify_applied` for that index.  0 until the first applied index.
     * Owner-only: written and read on the state's owner, inside those
     * callbacks, so a plain field. */
    kraftTerm appliedEntryTerm;

    /* THE STORE-VISIBLE FRONTIER, the embedder's declaration: every
     * entry through this index has been applied all the way into this
     * node's store (not merely enqueued — that is materializedIndex —
     * and not merely begun — that is lastApplied).  Written only by
     * kraftStateNoteVisible, which is monotone; carried on every
     * AppendEntries OK this node sends (kraftRpc.visibleIndex) so the
     * leader can decide the every-voter acknowledgement level from its
     * own replication replies.  Release on the store; acquire on the
     * reply populate and on the leader's self reading. */
    _Atomic kraftRpcUniqueIndex visibleIndex;

    /* THE FOLLOWER'S REPORT RECORD — what its visible report
     * (kraftStateReportVisibleAdvance) may claim: the HIGHEST match
     * point it confirmed in an AppendEntries OK to `leaderId` at
     * `term`, with that entry's term.  Written at the OK reply site
     * (rpcFollower.c) as a maximum within one (term, leader) — a later
     * OK naming a lower index (the reply to an anchored, entry-less
     * frame) never lowers it — and replaced whole by the first OK of a
     * new term or to a new leader.  Lowered only when the log tail is
     * restated below it.  A record at another term than
     * the node's own, or naming a leader other than the one installed,
     * licenses no report.  `matchIndex == 0` = no record.  Owner-only:
     * written and read on the state's owner, so plain fields. */
    struct {
        kraftTerm term;
        kraftNodeId leaderId;
        kraftRpcUniqueIndex matchIndex;
        kraftTerm matchTerm;
        /* The chain digest the OK stated at the match point, so the
         * report names the same position (kraftRpc.previousDigest). */
        uint64_t matchDigest;
    } followerReport;

    /* THE COMMITTED-CONFLICT RAIL'S LATCH (rpcFollower.c, the one
     * committed-conflict disposition), a kraftCommittedConflictLatch:
     * raised by the first leader frame that contradicts this state's
     * committed prefix, so the MUST-STAY-ZERO rail counts once at the
     * rise — a re-sent batch, a held member's retransmits and the same
     * contradiction met again after a reboot that restored the latch are
     * one event.  A re-host builds a new state, whose activation ends the
     * record, so a later conflict on the rebuilt member counts again.  Its
     * value is the disposition's answer: REBUILD (an install floor was
     * named) or HOLD (no release in the protocol), and HOLD dominates.
     * HOLD is also ANNOUNCED: the populate site ORs it into every frame's
     * withhold-appends flag (kraftRpcPopulate), never into the apply
     * window's own level, so the window's clearing never resumes a held
     * member.  Every change of its value is offered to the durable record
     * (persistState.saveCommittedConflict), with the least divergence and
     * weakest class beside it (committedConflictRecord*).
     *
     * LOWERED by one edge only: a SUCCESSFUL install
     * (kraftStateInstallComplete's installed path, after its frontiers
     * rise), which also ends the record.  An install that lands IN PLACE
     * — the embedder found an empty store and needed no re-host — ends the
     * divergence on this same state, so a later, distinct conflict on it
     * is a new event.  NEVER lowered when the member wins leadership: a
     * held member that leads keeps its latch until its next boot, whose
     * judge ends the record once a later leader of the recorded lineage
     * appended (a log tail term above R).  Zero at construction
     * (kraftStateNew's zcalloc; a by-value state lives in zero-filled
     * storage); SEEDED from the record by the activation, before the state
     * is published, when the record's divergence still stands
     * (kraftStateRestorePersistentCommittedConflict).
     *
     * _Atomic FOR THE READERS OFF THE OWNER: every read class refuses
     * while it stands — the session fence, the embedder's stale read
     * class and the certified remote read
     * (kraftStateCommittedConflictNotedAcquire) —
     * and so does the placement act of a node whose CONTROL state holds
     * it.  Written on the owner with release. */
    _Atomic uint8_t committedConflictLatch;
    /* THE INDEX THIS TERM'S LEADER VERIFIED (kraftStateLeaderVerifiedRead):
     * the highest index at which the leader of `leaderVerifiedTerm` proved
     * this log's prefix equal to its own by pair and chain digest.  Written
     * only by the frame thread, after the bracket that appended through
     * the index committed; read off the owner as one pair. */
    _Atomic kraftTerm leaderVerifiedTerm;
    _Atomic kraftRpcUniqueIndex leaderVerifiedIndex;
    /* HOW THIS STATE'S LATCH BEGAN: the activation judge's verdict plus one
     * (kraftCommittedConflictRestore), stored by the judge
     * (kraftStateRestorePersistentCommittedConflict) before the state is
     * reachable; 0, the constructor's value, is "unjudged" — never the
     * verdict UNREADABLE that 0 names.  A judge re-run on one state (a
     * self-test) stores its last verdict.  Stored with release, read with
     * acquire (kraftStateCommittedConflictActivationAcquire). */
    _Atomic uint8_t committedConflictActivation;
    /* THE DIVERGENCE INDEX d the latest REBUILD verdict found (the
     * disposition writes it each time; the boot's activation seeds it), 0
     * while none stands; reset with the latch by the install that lands.
     * The verdict's reply names install floor 1, any position the leader
     * can state (the disposition's REBUILD text, rpcFollower.c, its rule
     * and its proof); this field keeps d for the embedder, whose replay
     * floor caps below it (kraftStateCommittedConflictFloor).  A plain
     * owner field. */
    kraftRpcUniqueIndex committedConflictFloor;
    /* THE RECORD THIS STATE LAST OFFERED (persistState
     * .saveCommittedConflict): the least divergence any contradicting
     * frame named, the stored term there, and the weakest class any of
     * them proved — the disposition compares each frame against it and
     * offers again only when the record would change (the slot's WHEN).
     * Divergence 0 while the latch reads NONE.  Written by the
     * disposition at each offer, whatever the slot returned; SEEDED by the
     * activation's judge when it restores the latch; zeroed with the latch
     * by the install that lands.  Plain owner fields. */
    kraftRpcUniqueIndex committedConflictRecordDivergence;
    kraftTerm committedConflictRecordStoredTerm;
    kraftCommittedConflictClass committedConflictRecordClass;
    /* THE TERM OF THE RE-HOST THIS STATE ANSWERED, 0 when none: the frame
     * term of the refused install the completion answered with the
     * embedder's re-host statement (floor 0, kraftStateInstallComplete's
     * SEAT arm), zeroed with the latch by the install that lands.  While a
     * frame of THAT term arrives, the committed-conflict disposition sends
     * NO reply (followerCommittedConflict_): that term's one leader awaits
     * the re-host's seat, which announces its own floor, and a floor named
     * by this state between the floor-0 answer and the swap would release
     * that wait on a seat that does not exist yet.  SCOPED TO THE TERM
     * because a re-host can end with this state put back live (a refused
     * bound capture, a failed swap) and a put-back store is never landed
     * in place: a LATER leader, whose bound may lie below the divergence
     * index, must again draw that floor, or it never learns the install
     * it owes and the member stays mute.  Zero on every construction
     * path; a plain owner field. */
    kraftTerm rehostAnsweredTerm;
    /* A RE-HOST THIS INCARNATION OWES: raised once by the embedder
     * (kraftStateRehostOwedRaise) when it refused an install whose store
     * it must replace — a non-empty store it can rebuild only by
     * restarting, or a store a refused install left payload rows in,
     * which the embedder re-hosts by swapping this state for a fresh
     * seat — and never lowered: the restart, or the swap, starts a state
     * without it.  While it stands the member WITHHOLDS APPENDS (the fourth
     * disjunct of kraftRpcPopulate's withhold level), so every leader
     * ships it nothing — no batch and no install — and no in-flight
     * budget re-produces for it.  False on every construction path. */
    _Atomic bool rehostOwed;

    /* LEADERSHIP-ACQUISITION FRONTIER F(term) — Raft §6.4's missing
     * clause, term-tagged so it self-invalidates on every term change
     * with no reset sites.  SATISFIED ⇔ termCommitTerm == the current
     * term; then commitIndex ≥ every entry committed under ANY prior
     * term (the §5.4.2 commit rule), so readIndex = commitIndex is a
     * sound read frontier and termCommitIndex is the exec frontier.
     * Two writers only: kraftUpdateCommitIndex latches BOTH fields
     * (one-shot per term) when the newly-committed tail entry carries
     * the current term; kraftRpcPromoteToLeader stamps termCommitTerm
     * ALONE when the winner's log is empty (the election vote rule
     * proves nothing is committed cluster-wide, so F = 0 is vacuously
     * satisfied and M ≥ 0 holds trivially).  A confirmation round can
     * only prove no NEWER leader exists — it can never prove this
     * leader's commitIndex covers the old leader's commits; this
     * frontier is the proof, and every readIndex/exec certificate
     * consults it through kraftReadIndexBeginRound's gate. */
    _Atomic kraftTerm termCommitTerm;
    _Atomic kraftRpcUniqueIndex termCommitIndex;

    /* LEADER-CONTACT FRESHNESS — the §9.6 pre-vote refusal's clock.
     *
     * Stamped by kraftRpcProcess whenever an AppendEntries arrives at
     * OUR term from a non-self leader: that RPC is proof a legitimate
     * current-term leader is alive, which is exactly the fact §9.6's
     * refusal is specified against.
     *
     * It exists because the obvious source is NOT usable: the gate used
     * to read `state->leader->lastContact`, guarded by
     * `kraftHasLeader(state)`, and kraftRpcProcess NULLs `state->leader`
     * on EVERY term adoption (it belongs to the term just left).  So in
     * exactly the situation §9.6 exists to damp — a term storm — the
     * guard was false, the whole refusal was SKIPPED, and every peer
     * granted pre-votes to anyone with an up-to-date log.  A disruptive
     * server could then inflate the term without bound while a healthy
     * leader was heartbeating (measured: a voter at term 134 while the
     * live leader led at 113).
     *
     * A timestamp survives the leader pointer being nulled, so the
     * refusal keeps working across the adoption that clears it.  Zero
     * means "never heard a leader", which correctly refuses nothing.
     *
     * OWNERSHIP.  TWO writer classes, and no single writer is claimed:
     * the follower's frame arms (rpc.c: an AppendEntries at our own
     * term and the install receiver), which RAISE it to the frame's
     * intake instant (kraftRpc.intakeUs; now when unstated), and the
     * leader's heartbeat send (rpcLeader.c, the heartbeat broadcast —
     * added so the clock is total across the leader role), which stores
     * now.  Every value is an instant of the one monotonic clock at or
     * before now, and the §9.6 gate compares against a window of
     * election scale.  `_Atomic`, RELAXED on both sides: the word
     * carries no other datum's publication.  Reader: the §9.6 pre-vote
     * refusal gate (leaderContactFresh_, on the intake clock). */
    _Atomic kraftTimestamp lastLeaderContactMs;

    /* HEARTBEAT CADENCE WITNESS.  Monotonic ms of this state's last
     * entry-less heartbeat broadcast and the term it led at when it sent
     * it.  kraftRpcSendHeartbeat compares the gap between two consecutive
     * broadcasts of the SAME term against the election-timeout upper
     * bound and counts a breach (kraftHeartbeatStarvedTotal): a gap that
     * long while leading means a peer not at the tail — which the entry
     * broadcast never reaches — could have timed out.  The term guard
     * keeps a re-election after a deposed stint from reading the old
     * stint's last stamp as a gap.  Zero means "never sent one".
     *
     * WRITER CLASS — DECLARED: the state's owner, and ONLY it.
     * Both words are written at one site (rpcLeader.c
     * kraftRpcSendHeartbeat, the owner-side broadcast) and read only by
     * that same function's term-guard on the same thread; nothing else
     * in the tree — no STATS render, no transport-loop arm, no election
     * owner — touches either.  They are a PAIR that must be read
     * together (a stamp is meaningful only under its term), and their
     * plain types are correct BY THE OWNER'S EXCLUSION: one thread's
     * program order orders every write before every read, exactly the
     * argument sendStampSeq makes one struct away.  This is a per-field
     * statement of the owner contract (`ownerId`) for the send path as
     * a whole; before it was written the pair had two
     * writer classes (measured: a worker thread and the tick, 74 write-vs-
     * write reports) and the false arm of the gap check DEPOSES this
     * node, so a second writer here is a leadership fault, not a
     * counter drift.  A future off-owner writer must POST to the owner. */
    kraftTimestamp lastHeartbeatBroadcastMonoMs;
    kraftTerm lastHeartbeatBroadcastTerm;

    /* THE HEARTBEAT TIMER'S OWN BEAT COUNT — the cadence, counted.
     *
     * Incremented at exactly ONE site, `kraftRpcHeartbeatTimerFired`
     * (rpcLeader.c), which is the only entry point an embedder's
     * heartbeat-timer EXPIRY may call.  Every other route into
     * `kraftRpcSendHeartbeat` — a leadership transfer's authority beat,
     * the promotion's first heartbeat — puts AppendEntries on the wire
     * without a deadline having been met, so none of them is a beat; a
     * readIndex round's confirming broadcast (kraftReadIndexConfirmArmed)
     * is no heartbeat at all.
     *
     * IT IS THE ONE CADENCE CLOCK THE LIBRARY CAN READ IN EVERY
     * EMBEDDING.  A simulated-time harness that drives the cadence from
     * its own clock without installing that clock in `internals.clock`
     * leaves the state's clock (kraftStateNowUs) alone, so a millisecond
     * budget is unreachable there, while the number of times the cadence
     * actually beat is the same quantity in both embeddings.
     *
     * WHAT IT IS NOT is a count of FRAMES.  Per-peer
     * `appendSendTotal` advances on every entry-less broadcast
     * whatever produced it, so it follows the busiest producer's rate
     * and not the cadence.
     *
     * WRITER: the thread the embedder's heartbeat timer expires on
     * (the state's owner).  READERS, on the owner: the PEER install
     * await's beat measure and the catch-up LOST hold's beat unit
     * (`catchupLostBeat`).  A plain owner field. */
    uint64_t cadenceBeats;

    /* THE INSTALL REQUEST'S IDENTITY SOURCE: every install the catch-up
     * drive RESERVES for a peer takes the next value (never 0), and the
     * embedder's answer names it (kraftLeaderInstallAnswered), so an
     * answer to a request the record no longer holds — retired by the
     * peer's own reply, re-reserved after a refusal, reset with the
     * record — is told from the answer to the one it does.  State-wide
     * and monotone, so no two requests of this state ever share a value
     * whichever peer record they were reserved on.  A plain owner field:
     * written and read only by the state's owner (the drive). */
    uint64_t installRequestSeq;

    /* THE LEAST INDEX ANY PEER'S INDEX AWAIT NAMES (kraftInstallAwait),
     * 0 when none may stand: the apply pass's one compare
     * (kraftLeaderInstallAwaitApplyEdge), so a pass with no declined
     * install waiting on it costs one load.  At or below every standing
     * INDEX await — lowered when one is set, recomputed by the edge that
     * walks the peers — and never above one, so no release is skipped; a
     * value whose await a record reset removed costs one walk.  A plain
     * owner field. */
    uint64_t installAwaitIndexMin;

    /* APPLY RE-DRIVE ARM.  A HOLD in kraftApplyCommitted (kvidx
     * miss, entry-copy alloc failure, or the embedder's transient
     * apply-false) rolls lastApplied back and depends on a LATER
     * commit-advance call to retry — but an idle 1-voter group (a
     * genesis single node, or a FORCE QUORUM survivor) has no AE
     * traffic and no submit-time walks, so nothing ever re-drives and
     * the held entry (plus any fence tomb it carries) wedges until a
     * client happens to write.  The TRANSIENT hold sites arm this
     * due-clock (kraftStateNowUs + the apply pass budget); an EDGE hold
     * (KRAFT_APPLY_HELD_EDGE) arms nothing, because the embedder re-drives
     * it on its own release edge.  The state's owner reads it on its
     * own pass and, when due, re-drives — kraftUpdateCommitIndex(state,
     * state->commitIndex), whose same-index call re-enters kraftApplyCommitted.
     * 0 = unarmed.  kraftApplyCommitted clears it on a fully-caught-up pass.
     * A PLAIN OWNER FIELD: the apply walker that arms and clears it and
     * the pass that reads it are the owner's acts; the deinit epitaph
     * reads it only after every owner is joined. */
    uint64_t applyRedriveDueUs;

    /* Custom Kraft field:
     *   - record index of JOINT_CONSENSUS_START.
     *   - when start is committed (i.e. replicated to majority),
     *     we send JOINT_CONSENSUS_STOP.
     *
     * A LEVEL WITH ONE WRITER AND AN OFF-THREAD READER: written only
     * on the consensus thread (the joint begin/end/rollback arms in
     * rpc.c), read by the embedder's maintenance tick as the
     * "is a joint round open" edge detector behind its admission
     * reconciler.  Atomic so that reader can never tear it; a stale
     * level there costs one tick, because the reconciler re-arms on
     * the closing edge it eventually observes.  Every on-thread use
     * (the index comparisons, the log lines) is unchanged. */
    _Atomic kraftRpcUniqueIndex jointConsensusStartIndex;
    _Atomic kraftRpcUniqueIndex jointConsensusEndIndex;

    /* THE ROUND KEY OF THE OPEN END PHASE — the START index the entry
     * at jointConsensusEndIndex closes (INV-JOINT-ONE-END).
     *
     * A round is identified by its START's log index: a round has
     * exactly one START (the JOINT_OPEN gate refuses a second while a
     * window is open), the START is committed before any END is
     * authored, and a committed entry is never truncated — so the
     * index is stable for the life of the log and unique per round.
     * Every JOINT_CONSENSUS_END carries that index in its payload, and
     * this field is what an arriving END is compared against to answer
     * "which round does this END close" without a log scan.
     *
     * Written where jointConsensusEndIndex is written and ONLY there:
     * set to the closing START's index when the END's append enters
     * the phase, restored to 0 by the END undo (the START it reopens is
     * the record's priorJointStart, so this field reads 0 once the
     * phase is gone), and zeroed by finalize.  A plain owner field:
     * written and read only by the state's owner.
     *
     * NOT a journal field: configUndoCompleteOpenEndPhase completes a
     * phase whose record was never pushed, and a discriminator reading
     * the journal would then have nothing to read.  kraftConfigUndo's
     * priorJointStart stays what it is — the undo's restore value. */
    kraftRpcUniqueIndex jointConsensusEndRoundStart;

    /* THE CONFIGURATION EPOCH OF THIS STATE'S MEMBERSHIP VIEW — the
     * (term, index) of the last configuration entry that TOOK EFFECT
     * here.  (0, 0) until one ever does.  See the kraftViewConfigEpoch
     * contract above for what the pair names and why an entry, rather
     * than a clock, is the only admissible name.
     *
     * WRITTEN AT EXACTLY THE SITES THAT MUTATE MEMBERSHIP FROM A LOG
     * ENTRY, and nowhere else:
     *   - the START arm of kraftRpcJointConsensusFold, from the
     *     entry's own (term, index);
     *   - the END arm of the same function, likewise;
     *   - the two undos (configUndoApplyStart / configUndoApplyEnd),
     *     which RESTORE the record's priorViewEpoch;
     *   - configWholeFold_ (genesis, forced, the prefix re-fold's base,
     *     the bound's seat and the install), from the entry or the bound
     *     it folds.
     * kraftRpcJointConsensusFinalize deliberately does NOT move it: the
     * swap is the COMMIT of the entry this pair already names, not the
     * effect of a new one, and moving it there would make two nodes
     * that hold the same entry — one having committed it, one not —
     * declare different epochs for one configuration.
     *
     * SINGLE-WRITER, exactly as jointConsensusStartIndex is: written
     * only on the state's owner (`ownerId`), read relaxed by the
     * embedder's per-frame encode and per-frame compare.  A read that
     * lags one transition names an older entry, which is a REFUSAL to
     * compare rather than a wrong comparison — the failure mode this
     * discipline is chosen for. */
    _Atomic kraftTerm viewConfigEpochTerm;
    _Atomic kraftRpcUniqueIndex viewConfigEpochIndex;
    /* WITH ITS DIGEST: the entry's chain digest, from the chain at the
     * entry, the undo record or the bound, so the pair and the digest
     * always name one entry, prefix included
     * (INV-A-LOG-POSITION-IS-ITS-PREFIX).  0 means NOT STATED: no entry,
     * an unfolded chain at the writer, or a durable record whose writer
     * stated none.  A function of the prefix alone, so it outlives every
     * cut that drops the rows beneath it.
     *
     * Written at exactly the writers of the pair: the START and END arms
     * and configWholeFold_ (genesis, forced, the baseline refold, the
     * bound's seat and the install), the two undos, and the two
     * constructors' zeroing.  A plain owner field: its readers — the
     * named refusal (rpc.c), the requester's reading
     * (kraftStateExcludedByRefusal) and the cut's proof that the pair names
     * a row of this log (configWalkFrom_) — run on the owner, and it is not
     * published in the view.  Read through
     * kraftStateViewConfigEpochDigest. */
    uint64_t viewConfigEpochDigest;

    /* THE ROUND WHOSE JOINT-END DECLINE HAS ALREADY BEEN REPORTED.
     *
     * A decline is a LEVEL, not an edge: a window left open with its
     * END already physically in the log (the END apply's structural
     * NODES_NEW-empty refusal is one producer of that shape) re-declines
     * on every maintenance pass, forever.  The COUNTER carries the rate;
     * the log line is printed once per round, and this is what "once"
     * is keyed on.  Read and written only by the one joint-END
     * producer, the state's owner. */
    kraftRpcUniqueIndex jointEndDeclineReportedRound;

    /* Applied-but-uncommitted config transitions, oldest first (see the
     * kraftConfigUndo contract).  Grows on demand; NEVER a fixed cap.
     *
     * OWNERSHIP.  LOCK-OWNED, by the SAME lock as the vecs beside it:
     * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION names the config-undo
     * journal in its own list, so this array, this count and a record's
     * fields are read and written only inside the membership section.
     *
     * THE `THREAD-OWNED` CLAIM THIS DOCBLOCK USED TO CARRY WAS FALSE,
     * and its second clause — "has NO off-thread reader in the tree" —
     * is what made it so.  kraftRpcConfigUndoForgetNode WALKS this array
     * and NULLs the record slots naming a departing node, and its one
     * caller is kraftNodeDetach, which an embedder's retire reaches
     * from its per-state tick (kraftStateDeferNodeFree ->
     * kraftNodeDetach).  The journal has therefore always had a second
     * mutator class, and ThreadSanitizer named the pair while the tick
     * and the transport loop were still different threads: the tick's
     * read of this count against the commit funnel's write of it.  Both
     * are now acts of the state's owner.  The scrub was already
     * correct — it takes the section — so the repair was the other
     * side's, and every journal site now takes the section for its
     * MUTATION and consumes the record BY VALUE outside it (rpc.c,
     * `TAKING A RECORD OUT OF THE JOURNAL`).
     *
     * THE COUNT IS ALSO READ OUTSIDE THE SECTION, as a plain owner
     * field (written and read only by the state's owner).  The commit
     * funnel calls kraftRpcConfigUndoDiscardCommitted on EVERY
     * invocation — heartbeats that advance nothing included — and an
     * outermost section End builds and publishes a membership view, so
     * the front taker's and the tail taker's first act is a plain read
     * of this word and an empty journal declines without taking
     * anything.  A HINT IN THE DECLINING
     * DIRECTION ONLY: every act re-tests under the section, and a
     * zero cannot strand a record — a record is pushed only with its
     * index ABOVE commitIndex, read in the pushing section
     * (configUndoRecord hands a due END back to its arm, which runs the
     * transition after that section), commitIndex is monotone, every
     * heartbeat re-enters the funnel, and an END's transition does not
     * depend on this word at all: kraftRpcConfigUndoDiscardCommitted's
     * END arm reads the phase index and completes it, record or none. */
    kraftConfigUndo *configUndo;
    size_t configUndoCount;
    size_t configUndoCap;

    /* THE JOURNAL'S COMPLETENESS, as a MONOTONE COUNT of transitions this
     * journal failed to describe.  Raised inside the membership section,
     * by the one function every configuration transition passes
     * (configUndoRecord, rpc.c) and by the END arm's C_old capture, on
     * exactly three arms: the push could not grow the array, the C_old
     * pointer list could not be copied, or its id list could not be.
     * Each of those leaves a transition above commit whose prior
     * configuration the journal cannot reproduce, and before this count
     * existed the first of them released its record in silence.
     *
     * NEVER LOWERED.  A lost record is not recoverable by a later take:
     * the journal's own takes discard records, they never re-create one.
     * So a reader asking "does this journal enumerate every
     * configuration my log could still revert to?" reads `count == 0` as
     * NECESSARY, never sufficient: kraftMembershipCandidateConfigsVisit's
     * `out_complete` adds the committed-frontier test for the transitions
     * that keep no record by design.  A plain owner field: written (always in
     * the section) and read only by the state's owner. */
    uint64_t configUndoPushFailed;

    /* THE CONFIGURATION LATCH: the in-memory configuration is OWED a
     * re-derivation from index `f = configRefoldOwedFrom`, 0 = none.  The
     * one value is both the cause (a re-derivation of this log's
     * configuration could not read the store) and the refold's first
     * index; while it stands, every index at or above f lies above
     * commit, and commit cannot pass f (the follower's commit drivers,
     * AppendEntries and install, refuse while latched).
     *
     * WRITERS, all on the owner, stored release:
     *   - kraftStateConstruct: 0;
     *   - the follower's commit-failure abort (rpcFollower.c), when its
     *     refold or forward re-fold read fails: the lowest index the
     *     bracket appended at or removed from;
     *   - the follower's conflict arm, when the refold after its trim
     *     fails: the conflicting entry's index;
     *   - the drivers (a refused AppendEntries, both campaign entries):
     *     0, and only after a re-run from f — rollback, refold, forward
     *     re-fold — read every row it needed.
     * READERS: kraftStateLogDerivationLost (any thread, acquire) and the
     * drivers (the owner).  ITS ONE RELEASE is a driver's whole re-run
     * from f, or a fresh state; the boot fold releases only the chain's
     * `logChain.lost`, never this word, and a driver never releases that
     * one (INV-EACH-LATCH-RELEASED-BY-ITS-OWN-DERIVATION). */
    _Atomic kraftRpcUniqueIndex configRefoldOwedFrom;

    /* THE SNAPSHOT BOUND IN MEMORY — the one durable record's live copy
     * (kraftSnapshotBound, kraft.h; its two shapes at
     * kraftSnapshotBoundShape).
     *
     * WRITERS, each under `logReadLock` so every reader that takes it
     * (the vote-currency check, the follower's log-match gate, the
     * leader's previous-entry derivations, the catch-up's install
     * decision) reads one consistent (index, term, shape):
     *   - kraftStateSeatAtBound and the boot restore, once, before any
     *     timer arms, on the thread the bootstrap runs on;
     *   - kraftStateTruncateBefore, on the state's owner (`ownerId`),
     *     AFTER the record is durable and BEFORE the prefix is deleted;
     *   - the install's completion (kraftStateInstallComplete), on the
     *     state's owner, after the record is durable.
     * The index NEVER REGRESSES, across both shapes: a truncation at or
     * below it is a no-op, an install below it is refused, and a forget's
     * capture answers at or above it.
     *
     * ON THE CUT SHAPE `lastIncludedIndex <= materializedIndex <=
     * lastApplied` holds, so the apply loop never meets a covered index it
     * has not applied: a truncation cuts at or below lastApplied
     * (kraftStateCutCapture), and an install raises lastApplied to the
     * index it writes here.  THE SEAT SHAPE is the one named exception: a
     * removed member's forgotten group keeps the bound of the
     * configuration that removed it over an empty body and an empty
     * store, with lastApplied, materializedIndex and commitIndex at 0 —
     * below the bound, deliberately, because nothing is applied there;
     * the seat refuses every AppendEntries until an install at or above
     * its bound turns it into a CUT.
     *
     * `boundEpoch` / `boundEpochDigest` / `boundConfig` / `boundConfigLen`
     * are the record's configuration, KEPT FOR BOTH SHAPES: the forget's
     * capture answers a standing bound from it (the bound never
     * regresses), and a capture whose configuration row lies at or below
     * the bound reads it.  The epoch and its digest are written together,
     * in one hold, by every writer of the record.  Freed with the state.
     *
     * `install` is the receiver's install in progress: the frame's
     * leader and term and the covered pair it named, written when the
     * level rises (kraftRpcProcess's install arm) and cleared at the
     * completion or the refusal, both on the state's owner (`ownerId`).
     * The LEVEL itself is the snapshot manager's
     * KRAFT_SNAPSHOT_APPLYING state (snapshot.h). */
    struct {
        kraftRpcUniqueIndex lastIncludedIndex; /* last log index in snapshot */
        kraftTerm lastIncludedTerm;            /* term of last included index */
        /* The chain digest at the bound (kraftSnapshotBound.digest): a
         * CUT's seed, 0 on a SEAT and with no bound.  Written in the same
         * hold as the pair, by every writer of the record. */
        uint64_t lastIncludedDigest;
        kraftSnapshotBoundShape boundShape;
        kraftViewConfigEpoch boundEpoch;
        uint64_t boundEpochDigest; /* kraftSnapshotBound.epochDigest */
        uint8_t *boundConfig;
        size_t boundConfigLen;
        struct {
            bool pending;
            /* THE INSTALL'S IDENTITY: raised by one at every level rise
             * and never lowered, so a completion that names it
             * (kraftStateInstallDone) completes THIS install and no later
             * one.  Owner-private. */
            uint64_t generation;
            kraftNodeId leaderId;
            kraftTerm frameTerm;
            kraftRpcUniqueIndex covered;
            kraftTerm coveredTerm;
            /* THE COVERED POSITION'S DIGEST, from the FRAME (its
             * previousDigest, which every chunk of the install restated):
             * the CUT bound the completion records states this, never the
             * hook's statement, so the chain above the installed bound
             * folds from the producer's value at `covered` — on the
             * PENDING path as on the inline one. */
            uint64_t coveredDigest;
        } install;
    } snapshot;

    /* THE BOUND, PUBLISHED: `snapshot`'s (index, term, shape) as one
     * record (kraftSnapshotBoundRecord) in a sequence of
     * KRAFT_SNAPSHOT_BOUND_RECORD_VERSIONS versions (ownedSeq,
     * ownedState.h), so any thread reads the bound without
     * `logReadLock`, which this state holds across its log reads.  EVERY
     * writer of the three fields publishes the record inside the same
     * hold, after the fields move and before the unlock, so the record
     * a reader copies is one hold's whole bound
     * (kraftStateSnapshotBoundPublish, rpc.h); writers are serialized by
     * that lock.  Wired by kraftStateConstruct over the storage beside
     * it; cursor 0 reads (0, 0, NONE), the bound of a state that has
     * none. */
    ownedSeq snapshotBoundRecord;
    _Atomic uint64_t snapshotBoundRecordWords[OWNED_SEQ_STORAGE_WORDS(
        KRAFT_SNAPSHOT_BOUND_RECORD_VERSIONS,
        sizeof(kraftSnapshotBoundRecord))];

    /* THE LOG'S CHAIN VECTOR (INV-A-LOG-POSITION-IS-ITS-PREFIX, at
     * kraftLogChainDigest): the (term, digest) of every index in
     * (base, base + count], where `base` is the CUT bound's index (0 with
     * no bound) and `baseDigest` the digest at it — the CUT bound's
     * stated digest, KRAFT_LOG_CHAIN_SEED at 0, 0 (nothing stated) on a
     * SEAT.  `at[k]` names index base + 1 + k.
     *
     * PD-1, THE VECTOR IS THE CHAIN OVER THE DURABLE ROWS, by induction
     * over the writers (every writer of the log, each through the one
     * helper the row change goes through):
     *   - an append (kraftLogAppendRow: the leader's mint, the follower's
     *     appends, the door's insert) folds index i from the view's digest
     *     at i - 1 and the entry's own (term, cmd, payload hash) — the
     *     inputs the store binds for the row;
     *   - a removal from i (kraftLogTrimFrom: the follower's two
     *     truncations, the leader's orphan hook, the door's REMOVE_FROM)
     *     drops exactly the indices it removes, [i, tail];
     *   - a removal through n (the door's REMOVE_THROUGH: the cut's
     *     batches, the boot's completion of an interrupted cut) rebases
     *     the vector at the CUT bound, the record every reader prefers at
     *     or below it;
     *   - a bound placed (the cut, the install's completion, a seat, the
     *     restore) rebases or resets the vector at it in the SAME hold of
     *     `logReadLock` that places the pair;
     *   - the boot fold (kraftStateLogChainRestore) rebuilds the whole
     *     vector from the rows above the bound, from the bound's stated
     *     digest, and refuses a hole by name;
     *   - the standalone writer's rows are folded after it returns
     *     (kraftRpcLeaderPersistCustomV2Ex) through the same fold source.
     *   - a follower's bracket whose commit answered false is restated
     *     from the rows the store holds from its first index
     *     (kraftLogChainRestateFrom): a commit may land its rows and fail
     *     what the embedder owes beside them.
     *
     * TRANSACTION-SCOPED.  A row change made inside a log
     * transaction kraft opened (the follower's bracket, the leader's, the
     * door's) is STAGED (`staged*`, owner-private), read back by the
     * bracket's own later steps through the staged view, PUBLISHED into
     * the vector at the bracket's commit and DROPPED at its abort — so the
     * vector never names a row an abort took back.  A change with no kraft
     * bracket open is the row's own transaction and is published at once.
     *
     * WRITERS: the state's owner (the log's one writer, kraft.h `log`),
     * publishing under `logReadLock`; READERS take `logReadLock` for the
     * published vector, the owner reads its own staged view unlocked.
     *
     * `unfolded` is the one escape: a change the vector cannot follow (an
     * append that is not the view's tail + 1, an allocation refused) or a
     * state that states no position at all (a STANDALONE state, which has
     * no peer) leaves the vector unusable, every lookup answers from the
     * store with no digest stated (the pair rule), and the next boot fold
     * rebuilds it.  Announced once on the integrity channel when it rises
     * on a RAFT state.
     *
     * `lost` makes the ANNOUNCED unfold fail CLOSED.  It rises with an
     * announced unfold on a RAFT state — a change the vector could not
     * follow on a state that had folded, which is a product fault — and
     * while it stands this member refuses every AppendEntries
     * (rpcFollower.c, after the SEAT arm) and every install (rpc.c,
     * before the position predicate) with NO REPLY, counted on
     * kraftNoteFollowerAppendRefusedSilent: a member whose own positions
     * name no digest can neither judge a frame's previous position nor
     * state the match point a leader would credit, and answering by the
     * pair alone would let two lineages of one term through unseen.
     * While it stands this member leads nothing
     * (INV-A-LOST-CHAIN-NEVER-LEADS): a leader stands down where it rises
     * or at its bracket's close, and promotion refuses it.  The boot fold
     * (kraftStateLogChainRestore) clears it with the vector it rebuilds.
     * The UNANNOUNCED unfolds keep the pair rule and raise
     * nothing: a STANDALONE state has no peer to judge, and a log opened
     * with no fold is a bare state the library's own fixtures build by
     * hand (an embedder's activation folds before any position is read,
     * and a refused fold refuses the boot), so neither is a fault a
     * member could be serving through.
     *
     * `vouched` says the vector is KNOWN to cover the body: set by the boot
     * fold, by a bound placed over an empty body above it, and by the
     * owner's first chain step on a constructed state whose store holds
     * nothing above the base.  A state that opened a log holding rows the
     * vector never folded is unfolded at that first step instead, so no
     * reader trusts an empty vector over a non-empty log; until the step,
     * readers answer from the store.
     *
     * `answered` (INV-ANSWERED-LOG) says the last log transaction that
     * ended on this state committed with nothing owed, and no follower's
     * Begin was refused since: a commit that answers true leaves no row
     * without what the embedder owes beside it.  While it stands a
     * follower answers a frame that brings no entry from memory.  While it
     * does not, that frame opens a transaction as an entry does, so what
     * is owed is settled before any OK, and a member whose log refuses is
     * silent.  False from construction, after a refused Begin, a failed
     * commit or an abort, a row inserted with no bracket open and a tail
     * that could not be read, and wherever the vector is rebuilt, reset or
     * unfolded: the log under it may be another one.  Owner-only. */
    struct {
        kraftRpcUniqueIndex base;
        uint64_t baseDigest;
        kraftLogChainPosition *at;
        size_t count;
        size_t cap;
        bool unfolded;
        bool vouched;
        bool answered;
        /* an announced unfold on a RAFT state (above); _Atomic because
         * kraftStateLogDerivationLost reads it off the owner */
        _Atomic bool lost;
        /* The kraft brackets standing on this state's log (0 or 1: one
         * open transaction per connection). */
        uint32_t brackets;
        bool staged;
        kraftRpcUniqueIndex stagedFrom; /* the first index the stage names */
        kraftLogChainPosition *stagedAt;
        size_t stagedCount;
        size_t stagedCap;
    } logChain;

    /* Logging and Persistence */
    struct {
        /* WRITE RULE (the read rule is `logReadLock` below).  The
         * state's owner writes the log — the leader mint and the
         * follower AppendEntries arm (append, truncate) are its acts,
         * separated by ROLE.  What serialises writers of DIFFERENT
         * states that share a store connection is the connection's ONE
         * open transaction bracket: a submit that meets a foreign
         * bracket (the store's Begin answered TRANSACTION_ACTIVE)
         * refuses BEGIN_FOREIGN at once, minting nothing; its caller
         * re-submits after the terminal every closer publishes
         * (kraftLogTxnWake.h), and no thread waits for it.  So two
         * writers never interleave rows inside one transaction.  A Begin
         * the store refused for any other reason is named by its own
         * class (STORE_BUSY, STORE_FAILED, STORE_CLOSED;
         * kraftSubmitRefusalOfBegin), never BEGIN_FOREIGN. */
        kvidxInstance kvidx; /* entry log persisted to disk */
    } log;

    /* Runtime mode; circumvents some direct Raft logic so we
     * can still use Kraft as a local persist framework without
     * any replicas/followers needed. */
    struct {
        /* WRITE-ONCE at construction (kraftStateInitRaft /
         * kraftStateInitStandalone), before any peer thread exists;
         * read from every thread class thereafter. */
        kraftRunMode runningAs;
    } mode;

    /* THE MINT'S EXCLUSION is the owner's program order (`ownerId`):
     * the custom-submit append path assigns log indices via a plain
     * read-modify-write of `self->consensus.currentIndex`, and every
     * mint is an act of its state's registered owner (a group owner for
     * a RAFT state, the embedder's stage for a standalone one), so two
     * mints are two acts of one thread and can never assign the same
     * index. */

    /* THE CONSTRUCTED STAMP.  Set to KRAFT_STATE_CONSTRUCTED by the
     * only two constructors — kraftStateNew for a heap state,
     * kraftStateConstruct for one EMBEDDED in an embedder's own struct
     * — and cleared at kraftStateFree once the mutexes are destroyed.
     *
     * It exists because a zero-filled kraftState is not a usable one:
     * its mutexes carry no valid signature after a calloc/zcalloc, and
     * on a platform whose pthread_mutex_t has no "all zeroes is the
     * static initialiser" property every lock, trylock and unlock on
     * them returns EINVAL at once.  The init functions refuse a state
     * that does not carry this stamp, so a hand-zeroed state can never
     * be put into service. */
    uint32_t constructed;

    /* Log read-buffer serialization (LEAF lock).  The kvidx sqlite
     * adapter returns row data as pointers into shared prepared-
     * statement buffers that stay valid only until the NEXT call on
     * the same instance (the adapter intentionally defers the
     * statement reset so the pointer survives the current call).
     * Multiple threads legitimately read the same log instance at
     * once: the state's owner (catchup-on-write inside the broadcast,
     * kraftApplyCommitted, vote up-to-date checks) and the committed-entry
     * readers off the owner (the commit-await's identity reads).  An
     * unlocked read from one thread
     * re-steps the statement UNDER another thread's in-flight use of
     * the previous row: the apply-side entry decode then reads a
     * different row's tail bytes — proven to misread the entry's
     * executor stamp, which falsely truncates a committed speculative
     * RMW fold and double-commits the client's retried write.
     *
     * Contract: every kvidx read on KRAFT_ENTRIES(state) holds this
     * lock for the kvidx call(s) plus an immediate copy-out of any
     * borrowed bytes; the copy is consumed after release.  Critical
     * sections contain ONLY kvidx calls + memcpy — never an embedder
     * callback, entry codec, or another lock acquisition — so this
     * lock is a leaf and can never participate in a lock cycle; it is
     * the one kraft state mutex.  ONE MORE CALL MAY STAND IN A HOLD:
     * the embedder's checkpoint of this log's store, on the state's
     * owner (the log's one writer) or, once every owner act has stopped,
     * on the one thread then acting on the state, which flushes the
     * store's write log into its file.  It waits on no reader, no writer
     * and no other checkpoint (a busy one ends it incomplete), only on
     * the device; it takes no kraft lock and calls back into nothing, so
     * the lock stays a leaf; readers off the owner wait for it, one
     * flush at a time. */
    pthread_mutex_t logReadLock;

    /* ── THE VOTE BINDING ────────────────────────────────────────────
     *
     * Raft Figure 2's vote binding is ONE ACT over a PAIR — test the
     * (term, votedFor) pair, store the term, store the vote, make the
     * pair durable.  Three binding acts and the one SEAT act ordered
     * against them, no more:
     *
     *   GRANT     (frame)      test allowVote, compare log currency,
     *                          votedFor = candidate, voteGrantedAtMs =
     *                          now, persist
     *   CAMPAIGN  (owner)      term + 1, electionTerm, votedFor = self,
     *                          persist
     *   ADOPTION  (frame)      term = rpc->term, votedFor = 0, step
     *                          down, persist
     *   SEAT      (owner)      re-test the candidacy (role CANDIDATE,
     *                          term == electionTerm, votedFor == self),
     *                          write the promotion's timer words, flip
     *                          to LEADER, stamp leaderTerm and the
     *                          leader pointer — no durable write; it
     *                          binds nothing, it is ORDERED against the
     *                          adoption so a step-down can neither be
     *                          promoted over nor have its election arm
     *                          overwritten
     *
     * THE EXCLUSION IS THE OWNER'S PROGRAM ORDER.  Every one of the four
     * is an act of the state's ONE owner (the GRANT and the ADOPTION run
     * inside the frames it is posted, the CAMPAIGN and the SEAT in its
     * timers and its election pass), so no binding can interleave
     * another: each test-then-store-then-persist completes before the
     * next begins.  Persist-then-reply is unchanged — the reply follows
     * the durable write inside the same act.  The re-tests at the SEAT
     * and at the probe's conversion stay: they guard a STALE verdict the
     * owner read earlier in its pass, not a second thread. */

    /* Configuration: feature flags and tuning parameters.  OWNERSHIP:
     * WRITE-ONCE at construction (kraftStateInitRaft from the profile)
     * or at attach (applyPassBudgetMs, the embedder's adapter), before any
     * peer thread exists; read from every thread class thereafter.  The
     * one exception carries its own declaration and qualifier below
     * (testFreezeFollowerCommitAdvance). */
    struct {
        /* Pre-Vote Protocol (Raft thesis §9.6)
         * Prevents election disruption when partitioned nodes reconnect.
         * Enabled by default for production stability. */
        bool enablePreVote;
        /* HOW FAR BEHIND THE COMMIT INDEX A LEARNER MAY BE AND STILL
         * READ "CAUGHT UP" (entries).  The embedder's promotion gate
         * judges a learner by `matchIndex` against this; kraft itself
         * takes no decision on it.  Default set by kraftStateInitRaft. */
        uint64_t learnerCatchupThreshold;

        /* Leadership Transfer (Raft thesis §3.10)
         * Enables zero-downtime leadership handoff for maintenance.
         * TEMPORARILY DISABLED for debugging 7-node invariant violation. */
        bool enableLeadershipTransfer;

        /* ReadIndex Protocol (Raft thesis §6.4)
         * Enables linearizable reads without log writes for 100x read
         * throughput. Enabled by default for performance. */
        bool enableReadIndex;

        /* TEST HOOK: freeze this node's FOLLOWER-side commit-frontier
         * advance (the leaderCommit consumer).  Entries still append
         * and matchIndex still advances via AE-OK, so leadership
         * transfer catch-up and TimeoutNow proceed — only the LOCAL
         * commit knowledge freezes, which is exactly the
         * leadership-transition window Raft §6.4's readIndex clause
         * closes: transfer to the frozen node and its first
         * current-term no-op (leader-side commit rule, untouched by
         * this flag) commits within one RTT, so the window provably
         * CLOSES under observation.  Test-only; production default
         * false. */
        /* OWNERSHIP.  The one config word with a RUNTIME writer: the
         * embedder's test-hook level table (armed by its ARM verb on a
         * worker thread or by its boot arm list, both through the one
         * setter), read by the follower AppendEntries arm on the
         * transport loop.
         * `_Atomic`, relaxed on both sides — a level, ordering nothing. */
        _Atomic bool testFreezeFollowerCommitAdvance;

        /* TEST HOOK: WITHHOLD this node's FOLLOWER-side matchIndex
         * advance for entry-carrying AppendEntries, while STILL sending
         * the AE-OK reply.  This decouples CONTACT from COMMIT: the OK
         * reply keeps arriving at the leader, so `rpc->src->lastContact`
         * stays fresh and check-quorum (which reads lastContact) does
         * NOT depose the leader — yet the reported matchIndex never
         * covers the new entries, so the leader can APPEND but never
         * reach a commit quorum.  That is a SUSTAINED leader-side
         * "append but cannot commit", the exact state the commit
         * continuation park exists for.  A consensus PAUSE cannot
         * produce it: pausing a majority SILENCES it, and check-quorum
         * then deposes the leader within one election timeout, so the
         * park is never reached (audit
         * STAGE-CONT-PARK-UNDER-CONSENSUS-PAUSE-2026-09-05.md).
         *
         * Arm state IS `testWithholdMatchIndexUntilMs != 0`: a monotone
         * (kraftStateNowMs) deadline past which the withhold self-releases
         * even absent a DISARM.  The expiry is MANDATORY — a majority
         * withholding wedges the group's commit, so a fixture that died
         * mid-test would otherwise hand the next one a group that never
         * commits.  Set via kraftFollowerWithholdMatchIndexSet.
         *
         * SEMANTICALLY INERT in production, not byte-identical: the
         * field and the folded branch that reads it exist in every
         * build, but with the calloc'd default of 0 the active-check
         * short-circuits before any clock call and the loop condition
         * folds to the plain decode loop; the ONLY writer is the
         * embedder's level handler, compiled and registered under
         * the embedder's test-hooks build flag alone.
         *
         * _Atomic because the level handler stamps it from the verb's
         * worker thread while the transport thread reads it on every
         * AppendEntries; a deadline stamp needs no ordering beyond its
         * own value (relaxed on both sides — a stale read costs one
         * heartbeat, never a torn value). */
        _Atomic uint64_t testWithholdMatchIndexUntilMs;

        /* THIS NODE'S OWN ANNOUNCED PARTICIPATION for this state.
         *
         * Not a test hook: it is the product's level, and it sits here
         * beside the withhold deadline because they are the same
         * mechanism seen from two sides — the hook withholds a
         * matchIndex advance for a fixture, this level withholds it
         * because the operator asked the node to stand down.
         *
         * _Atomic because the verb's worker thread sets it while the
         * transport thread reads it on every outbound frame; the value
         * needs no ordering beyond its own (a stale read costs one
         * frame's announcement, never a torn value). */
        _Atomic kraftParticipation participation;

        /* Optional marker-fire callback (embedder-installed): invoked on
         * the transport thread each time an entry-carrying AE is
         * WITHHELD by the level above, so a fixture gates on the
         * withhold being HELD (via test_hooks.markers) rather than on
         * timing.  NULL = no embedder interest; the fast path skips it.
         * _Atomic for the same cross-thread reason as the deadline:
         * loaded once per AE, then called through the local. */
        _Atomic(void (*)(struct kraftState *state)) testWithholdMatchIndexFired;

        /* TEST HOOK: CAP what this LEADER ships at an INDEX.  While
         * armed (and unexpired) NO ENTRY ABOVE `testCatchupCapIndex`
         * LEAVES THIS LEADER ON ANY FRAME.  The two places an
         * entry-carrying AppendEntries leaves a leader both read it
         * (kraftLeaderCatchupCapActive, rpcLeader.h):
         *   - the catch-up builder `kraftRpcLeaderCatchupShip` (the
         *     heartbeat-driven drive, the MISMATCH resend, the departing
         *     member's last catch-up): a batch that would start above
         *     the cap is refused (nothing sent), and a batch that starts
         *     at or below it stops at the cap;
         *   - the broadcast's per-peer gate (rpc.c eventLoopSendOneNode),
         *     which every mint's entry-carrying broadcast passes: a
         *     frame whose entries reach above the cap is skipped for
         *     every peer exactly as for a behind peer (`catchupPending`
         *     raised), so its entries are delivered only by the capped
         *     builder.
         * The farewell and the heartbeat carry no entry.  So no
         * follower holds, acknowledges or commits an entry above the
         * cap from this leader, and no quorum that needs a follower
         * forms above it (a sole voter commits at its own mint and is
         * not held).  When the cap lifts, the next heartbeat's OK — its
         * match below the frontier — re-raises every held peer's
         * catch-up and the drive ships the rest.
         *
         * WHY IT EXISTS.  A follower's matchIndex on a leader advances
         * only on an OK reply that also advances nextIndex, and a
         * catch-up batch is the ONE producer of an OK whose last entry
         * is an OLDER-term entry below the leader's current-term tail
         * (every other entry-carrying AE ends at the leader's newest
         * entry; a withheld reply is discarded as stale).  In
         * production that boundary is KRAFT_CATCHUP_MAX_BYTES_PER_BATCH,
         * so it lands at a byte count no schedule can name.  This cap
         * places it at a chosen index instead, which is what a Raft
         * Figure-8 schedule needs: a survivor whose matchIndex sits on
         * a previous-term entry while the leader's current-term entry
         * is on no majority — the state in which an unguarded
         * replica-count commit is a safety violation.
         *
         * Arm state IS `testCatchupCapUntilMs != 0`, a monotone
         * (kraftStateNowMs) deadline; the expiry is MANDATORY because a
         * capped leader never repairs a behind follower, so a fixture
         * that died mid-test would otherwise hand the next one a group
         * whose catch-up is wedged.  Set via kraftLeaderCatchupCapSet.
         * Semantically inert in production (default 0, no writer
         * outside hooks builds); _Atomic for the same worker-thread
         * write / transport-thread read reason as the withhold. */
        _Atomic uint64_t testCatchupCapUntilMs;
        _Atomic uint64_t testCatchupCapIndex;

        /* Marker-fire callback for the cap: invoked each time a catch-up
         * batch is truncated or refused, or a broadcast frame is held
         * from a peer, by the level above, so a fixture gates on the cap
         * being HELD rather than on timing.  NULL = no embedder
         * interest. */
        _Atomic(void (*)(struct kraftState *state)) testCatchupCapFired;

        /* TEST HOOK: WITHHOLD this node's FOLLOWER-side AE-OK reply for
         * an AppendEntries that CARRIED ENTRIES — the catch-up batch's
         * reply, and nothing else.
         *
         * WHY IT EXISTS.  INV-CATCHUP-BOUNDED-REPAIR says at most one
         * catch-up batch per (state, peer) is outstanding, and the
         * outstanding batch is retired by the peer's reply.  Holding
         * a batch IN FLIGHT is therefore the one schedule that
         * exercises the suppression, and nothing a cluster does
         * produces it on demand: an honest follower answers the batch
         * in the same transport turn it appends it, and dropping the
         * frame instead (a partition) stops the batch as well as its
         * reply, which is a different schedule with nothing outstanding
         * in it.  So the level holds the REPLY and lets the APPEND
         * stand — the follower really does hold the entries, exactly as
         * it would have.
         *
         * ENTRY-BEARING FRAMES ONLY.  A heartbeat's OK still goes out,
         * so this leader's per-peer contact stays fresh, check-quorum
         * keeps it seated and readIndex keeps confirming: the only
         * thing missing from the wire is the acknowledgement of the
         * batch, which is precisely the fact under test.
         *
         * A LEVEL OVER A SEND, holding no thread and no lock: the reply
         * arm returns on the turn it entered, so an armed node keeps
         * answering STATS and its own DISARM.  Arm state IS
         * `testCatchupWithholdReplyUntilMs != 0`, a monotone
         * (kraftStateNowMs) deadline; the expiry is MANDATORY because while
         * the level stands this node acknowledges NO replicated batch
         * at all, so its leader's record for it freezes and the group's
         * commit quorum loses a voter — a fixture that died mid-test
         * would hand the next one a node that replicates nothing.  Set
         * via kraftFollowerCatchupWithholdReplySet, which REFUSES a
         * zero budget rather than arming a deadline in the past.
         * Semantically inert in production (default 0, no writer
         * outside hooks builds); `_Atomic` for the same worker-thread
         * write / transport-thread read reason as the withhold. */
        _Atomic uint64_t testCatchupWithholdReplyUntilMs;
        /* THE ARM-TIME MATCH POINT of the withhold above: this node's log
         * end when the level was armed.  While the level stands, an
         * entry-bearing OK is withheld as before (the batch stays
         * OUTSTANDING, which is the fact under test), and every HEARTBEAT
         * is answered — contact, check-quorum and readIndex keep their
         * readings — reporting min(the heartbeat's confirmed position,
         * this point), so the leader's record for this node cannot rise
         * through a tail-anchored heartbeat while the batch is withheld
         * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES anchors
         * heartbeats at the tail).  Written by the arm, read by the reply
         * arm; _Atomic for the same two-thread reason. */
        _Atomic uint64_t testCatchupWithholdReplyArmMatch;

        /* Marker-fire callback for the withheld reply: invoked on the
         * transport thread once per AE-OK actually withheld, so a
         * fixture gates on a reply having been HELD (test_hooks.markers)
         * rather than on timing.  NULL = no embedder interest. */
        _Atomic(void (*)(
            struct kraftState *state)) testCatchupWithholdReplyFired;

        /* TEST HOOK: WITHHOLD this node's CHECK-QUORUM STEP-DOWN — the
         * verdict is reached, recorded as withheld, and not acted on.
         *
         * WHY IT EXISTS.  A stale leader — a node that keeps naming
         * itself leader of a group while that group's other voters hear
         * silence and elect around it — needs TWO facts to hold at
         * once: the silence, and the NON-step-down.  An embedder's
         * symmetric frame cut produces the silence and is a recorded
         * level rather than a race, but it also starts check-quorum's
         * own clock: the window is one election-timeout MAXIMUM and the
         * survivors' first campaign is drawn from [min, max] after the
         * SAME instant, so the whole schedule lives inside
         * `max - min` and any campaign needing a second round consumes
         * it.  The state is therefore reachable only by chance, and a
         * leader deposed before its peers elect is a DIFFERENT schedule
         * with no stale certificate in it.  This level deletes one of
         * the two clocks instead of racing them.
         *
         * SITED INSIDE THE MAJORITY-LOST ARM, never above the survey:
         * read before it, a held node would be indistinguishable from
         * one whose majority is intact and the marker would fire on
         * every beat, proving nothing.  Read inside the arm, a marker
         * hit is proof that majority contact was GENUINELY LOST and the
         * step-down GENUINELY WITHHELD.  The contact-age gauge and the
         * evaluation census are deliberately left to run: the silence
         * the survey measured is a true measurement, and "who ran the
         * gate" is a fact about the call rather than about its verdict.
         *
         * A LEVEL OVER A DECISION, holding NO thread and NO lock: the
         * held arm performs one relaxed load, one marker fire, one log
         * line and returns on the turn it entered, so an armed node
         * keeps answering its embedder's status reads and its own
         * DISARM.  A park here would be wrong on its own terms — this
         * is the tick that beats every group's heartbeat and every
         * election timer, so parking it would stop the very beat whose
         * gate is under test.
         *
         * Arm state IS `testCheckQuorumHoldUntilMs != 0`, a wall-clock
         * (kraftStateNowMs) deadline; the expiry is MANDATORY
         * because while the level stands this node will not surrender a
         * seat it can no longer defend — it keeps claiming leadership of every
         * group it leads while committing nothing, so every write
         * routed to such a group parks to its commit budget and its
         * readIndex rounds are never retired.  A fixture that died
         * mid-test would hand the next one exactly that node.  Set via
         * kraftLeaderCheckQuorumHoldSet, which REFUSES a zero budget
         * rather than arming a deadline in the past.
         *
         * A HELD BEAT BROADCASTS NOTHING AND KEEPS ITS CADENCE — the
         * arm returns above the authority broadcast after re-arming the
         * heartbeat slot its beat consumed, so a held leader's outbound
         * heartbeats stop for as long as the level stands while each
         * interval is one more verdict.  The first beat after a DISARM
         * or the expiry steps the node down while its majority is still
         * lost: held, then released, with no second stimulus.  Under
         * the symmetric cut this level is built for, the silence is
         * unobservable: nothing crosses either way.
         * It has ONE ordering consequence, and it is why a fixture
         * RELEASES BEFORE IT HEALS.  If majority contact returns while
         * the level is still armed, the very next beat finds the
         * majority intact, falls past this arm and broadcasts — at the
         * SAME term, more than one election timeout after the last
         * broadcast, which is exactly the gap the cadence witness
         * counts (kraftNoteHeartbeatStarved, a must-stay-zero rail).
         * Released first, the beat deposes instead and the term guard
         * covers everything after it.
         *
         * THE BUDGET RULE INVERTS HERE, and an embedder choosing one
         * must know it: every other hold's budget stays BELOW the
         * followers' election lower bound, because peers re-electing
         * around the held node is a different schedule.  For this level
         * that re-election IS the schedule, so a fixture's budget must
         * EXCEED the election MAXIMUM (below it the hold expires before
         * it has held anything) and stay below the stall budget of the
         * wait it protects (above that, a run whose survivors never
         * elect stalls instead of failing by name).
         *
         * Semantically inert in production (default 0, no writer
         * outside hooks builds); `_Atomic` for the same worker-thread
         * write / tick-thread read reason as the withhold. */
        _Atomic uint64_t testCheckQuorumHoldUntilMs;

        /* Marker-fire callback for the withheld step-down: invoked on
         * the tick thread once per verdict actually withheld, so a
         * fixture gates on the withholding having HAPPENED
         * (test_hooks.markers) rather than on timing.  NULL = no
         * embedder interest. */
        _Atomic(void (*)(struct kraftState *state)) testCheckQuorumHoldFired;

        /* TEST HOOK: the COMMIT_ADVANCE driver of the joint-END
         * producer DECLINES while this level stands.
         *
         * WHY IT EXISTS.  INV-JOINT-ONE-END rests on both drivers of
         * kraftLeaderJointEndDrive deciding INSIDE the drive, in the
         * act that appends; the pre-fix defect was the commit-advance
         * producer reading its gate outside the drive and appending a
         * SECOND END for a round the tick driver had already closed.
         * With the level armed the single-threaded unit runner
         * SEQUENCES the two drivers in one thread — the commit-advance
         * driver declines and appends nothing, the tick driver appends
         * the round's END, the level is released, and the
         * commit-advance driver then reads ALREADY_ENDED — so the
         * refusal is an oracle rather than a race.
         *
         * A DECLINE, NEVER A PARK.  Under one owner per group both
         * drivers are acts of the state's owner, so no hold inside one
         * of them can let the other run meanwhile: a park here would
         * only stop the owner and, on expiry, let the parked driver
         * append the END itself — the schedule the park once claimed
         * to make is unreachable.  Arm state IS `!= 0`, a monotone
         * (kraftStateNowMs) deadline with the catch-up cap's mandatory
         * expiry; set via kraftLeaderJointEndDeclineSet.  Semantically
         * inert in production (default 0, no writer outside hooks
         * builds); _Atomic for the same worker-thread write /
         * owner-thread read reason as the cap. */
        _Atomic uint64_t testJointEndDeclineUntilMs;

        /* TEST HOOK: destroy a JOINT_CONSENSUS_START this leader just
         * appended, in one of the two shapes a membership round can be
         * lost in.
         *
         * WHY IT EXISTS.  A configuration change takes effect at APPEND
         * (Ongaro section 4.1's first half), so a submit reporting OK
         * means the START was appended and replication has begun — never
         * that it committed.  Two states follow, and nothing else in the
         * tree can aim at either: the first needs a consensus-log
         * storage failure timed to one specific append, the second needs
         * a leader to append a START, lose leadership before it commits,
         * and be truncated by a successor whose log lacks it — an
         * election plus a partition aimed at a window one append wide.
         *
         * TWO FORMS, discriminated by `testMembershipStartOrphanForm`,
         * because the two must never be confusable and the only way to
         * prove that is to produce each one alone:
         *   - 0, REFUSE — the local log transaction is treated as
         *     having failed to commit, so the submit takes the one
         *     append-then-refuse arm a START has (the log rolled back,
         *     the configuration transition reverted with it, the
         *     refusal class noted) and reports NOT submitted.
         *   - 1, ORPHAN — the round's own undo runs and the entry is
         *     removed from this node's log inside the same open
         *     transaction, exactly as the follower's conflict arm does
         *     it, and NOTHING is broadcast.  The submit reports OK, so
         *     the caller's success path runs against a round that no
         *     longer exists — which is the terminal state a truncated
         *     uncommitted START leaves.
         *
         * It holds STATE, not a thread and not a lock: both forms
         * return on the thread they entered, so an armed node keeps
         * answering and no election-lower-bound rule applies.  The ARM
         * COUNT IS THE FORM, so the expiry comes from the embedder's own
         * budget: arm state IS `testMembershipStartOrphanUntilMs != 0`,
         * a monotone (kraftStateNowMs) deadline.  The expiry is MANDATORY —
         * while the level stands NO membership change this node authors
         * can land.  `testMembershipStartOrphanFired` is the embedder's
         * marker callback, invoked once per AFFECTED START.
         * Semantically inert in production (default 0, no writer outside
         * hooks builds). */
        _Atomic uint64_t testMembershipStartOrphanUntilMs;
        _Atomic uint64_t testMembershipStartOrphanForm;
        _Atomic(void (*)(
            struct kraftState *state)) testMembershipStartOrphanFired;

        /* TEST HOOK: hold the ELECTION OWNER in the gap between a
         * round's stamp-and-reset and its fold — the TICK-side mirror
         * of the joint park above, same shape, same rules, the other
         * thread.
         *
         * WHY IT EXISTS.  INV-KRAFT-VOTE-TALLY-SINGLE-OWNER rests on
         * ballots arriving across a round's OPEN window being folded
         * once, by the owner, in the round their own slot's term names.
         * That window — between the reset that defines the round and
         * the self-stamp that closes the owner's own contribution — is
         * a handful of instructions wide, and it is exactly where the
         * pre-fix code let the transport loop mutate the tally
         * underneath the entry.  No volume of client load, no
         * partition and no fault injection reaches it; armed, it is a
         * schedule a fixture holds.
         *
         * TWO SEMANTICS, decided by whether a callback is installed,
         * exactly as the joint park's:
         *   - `testElectionEntryParkFired` non-NULL — the embedder's
         *     callback IS the park (it fires its marker and returns on
         *     DISARM or expiry).  The entry calls it and proceeds.
         *   - NULL — the entry DECLINES to park and simply continues,
         *     so the single-threaded unit runner can arm the level
         *     without blocking itself.
         *
         * The park runs on the embedder's TICK, which drives every
         * group's heartbeat send and every election timer — so the
         * expiry is MANDATORY, and a fixture's budget must stay below
         * HALF the followers' election lower bound: the seat is in BOTH
         * campaign functions, so a campaign that converts a won
         * pre-vote into a real election crosses it TWICE back to back.
         * Arm state IS `testElectionEntryParkUntilMs != 0`, a monotone
         * (kraftStateNowMs) deadline; set via kraftElectionEntryParkSet.
         * Semantically inert in production (default 0, no writer
         * outside hooks builds); _Atomic for the same worker-thread
         * write / owner-thread read reason as the joint park. */
        _Atomic uint64_t testElectionEntryParkUntilMs;
        _Atomic(void (*)(struct kraftState *state)) testElectionEntryParkFired;

        /* TEST SEAM: the config-undo journal's push-failure arm.
         *
         * configUndoPush's growth is its one failure producer, and it
         * fails only when the allocator returns NULL — which an
         * embedder whose allocator crashes on exhaustion never does.
         * The arm still has to be pinned: it is the one path that loses
         * a journal record, and the completeness count
         * (`configUndoPushFailed`) exists to make that loss readable.
         * While this count is non-zero, the next push is taken down the
         * growth-failure arm as though the reallocation had returned
         * NULL, and the count is consumed by one.  Default 0, and no
         * writer outside kraft's own runner
         * (kraftConfigUndoPushRefuseNextSet), so it is semantically
         * inert in production: an unarmed push pays one relaxed load. */
        _Atomic uint32_t testConfigUndoPushRefuseNext;

        /* Upper bound of the embedder's election timeout, in ms.  The
         * embedder drives election timers through callbacks, so kraft
         * cannot observe the configured bound directly — it must be
         * told.  Consumers derive election-scale deadlines from it
         * (the leadership-transfer deadline is 2x this bound: long
         * enough for the target to win one election, short enough
         * that a stalled transfer cannot freeze writes past a second
         * election cycle).  Defaults to the Raft-paper upper bound;
         * embedders with configured election timing overwrite it
         * right after state init. */
        uint32_t electionTimeoutMaxMs;
        /* LOWER bound of the embedder's election timeout, in ms — the
         * minimum its own election timer arms with.  0 (the default)
         * means "not told": kraftElectionTimeoutMinMs then derives it
         * from the upper bound.  An embedder that arms its timer from a
         * configured minimum sets it beside the upper bound, from the
         * same resolved window, so the library's election-scale readers
         * (the §9.6 pre-vote window, the term-runaway threshold, the
         * in-flight backstop) and the timer read ONE number. */
        uint32_t electionTimeoutMinMs;

        /* APPLY-PASS BUDGET (ms): how long one kraftApplyCommitted pass may
         * hold the thread driving it before it YIELDS (arms the re-drive clock
         * due-now and returns with lastApplied on a completed index).  The
         * quantity protected is the driver thread's ability to observe each
         * heartbeat: an unbounded pass on the transport loop holds the only
         * thread that can stamp leader contact, so a large catch-up or one slow
         * embedder apply made a healthy follower miss a whole election window
         * (RECV STALL, then the leader's retries and truncations).  Set by the
         * embedder to its RESOLVED heartbeat interval — the same
         * number its election margin is enforced against.  0 derives
         * from the election lower bound / KRAFT_ELECTION_MIN_HEARTBEAT_
         * MARGIN, so a budget always exists.  A pass always completes
         * at least one index before the budget is consulted — progress
         * is guaranteed under any value. */
        uint32_t applyPassBudgetMs;

        /* THE APPLY WINDOW, in log entries: the most COMMITTED but not
         * yet applied entries this member holds before it WITHHOLDS
         * acceptance of further appends (the withhold level,
         * rpcFollower.c) and announces it on every frame
         * (KRAFT_RPC_FLAG_APPLY_WINDOW_FULL).  Committed entries only:
         * an uncommitted entry may wait on this member's own acceptance,
         * so counting it would close a cycle, while every committed
         * entry is appliable without the leader.  Set by the embedder
         * from its own derivation; 0 means no window (a member that
         * never holds its apply). */
        uint64_t applyWindowEntries;

        /* THE EMBEDDER'S IDENTITY DERIVATION: the id of the member a
         * configuration record names, from its address.  kraft names
         * its members by `nodeId` and a configuration payload names
         * them by endpoint, so this is how every fold seats a record
         * (THE ENTRY IS THE ELECTORATE, rpc.c) and how the submit judge
         * compares a proposed configuration with the published one
         * (INV-KRAFT-ONE-MEMBER-PER-ROUND, at
         * kraftSubmitMembershipChange's declaration).
         *
         * REQUIRED on every raft state that folds a configuration:
         * bound once, before the first fold and before any submitter
         * exists.  It must be PURE and the SAME function on every
         * member of a group, so every node that holds an entry seats
         * the same set from it.  Unbound (NULL), every configuration
         * fold is refused by name and seats nothing
         * (kraftConfigPayloadRefusedTotal), and the submit judge is not
         * evaluated.  A record it derives 0 for is unnameable: the fold
         * refuses the whole entry. */
        kraftNodeId (*nodeIdForEndpoint)(const char *host, size_t hostLen,
                                         int port);
    } config;

    /* Leadership Transfer (Raft thesis §3.10)
     * Enables zero-downtime leadership changes for maintenance operations.
     * When active, the leader helps a specific follower catch up, then
     * sends it a TimeoutNow RPC to immediately start an election. */
    kraftLeadershipTransfer transfer;

    /* ReadIndex Protocol (Raft thesis §6.4)
     * Enables linearizable reads without writing to the log.
     * Leader confirms it's still leader via heartbeat, then executes read. */
    kraftReadIndex readIndex;

    /* Metrics & Observability
     * Tracks counters, gauges, and histograms for monitoring and debugging.
     * Zero-allocation after init, minimal overhead in hot path. */
    kraftMetrics metrics;

    /* Embedder-owned cookie attached to this kraftState.  kraft
     * never reads or writes this field — it exists so embedders
     * with multiple kraftStates (e.g. multi-group consensus
     * managers) can stamp a routing key here and recover it
     * inside `internals.*` callbacks that receive only a
     * `kraftState *`.  Typical use: cast a `kraftGroupId` or
     * shard index through `(void *)(uintptr_t)`.
     *
     * Initialised to NULL by kraftStateInitRaft/InitStandalone
     * (they `memset(state, 0, ...)` implicitly via caller's
     * zcalloc); embedders set it after init. */
    void *userData;

    /* Intelligent Snapshots
     * Log compaction through automatic snapshot triggering, incremental
     * snapshots, and parallel transfer to followers. */
    kraftSnapshotManager snapshots;

    /* TERM-RUNAWAY TRIPWIRE STATE (see kraftStateEvaluateTermRunaway).
     *
     * `termRunawayAheadSinceUs` is the monotonic stamp at which this
     * node was first observed strictly ahead of every peer's highest
     * declared term while holding no leadership; 0 means not currently
     * ahead.  A gap alone proves nothing — a contested election puts
     * one node a term or two ahead for a moment, which is Raft working
     * — so the tripwire requires the gap to PERSIST, and this is what
     * makes persistence measurable.
     *
     * `termRunawayLastLogUs` throttles the diagnostic to one line per
     * evaluation window.  The condition it reports is by construction
     * unrecoverable from inside, so it lasts until an operator or an
     * outer layer intervenes; without a cooldown the tick would print
     * it several times a second for as long as it holds. */
    /* OWNERSHIP.  Both words are TICK-PRIVATE: written and read only by
     * kraftStateEvaluateTermRunaway, whose one caller is the embedder
     * tick's per-state pass.  No lock, no qualifier, no other
     * reference in the tree. */
    uint64_t termRunawayAheadSinceUs;
    uint64_t termRunawayLastLogUs;

    /* THE HIGHEST TERM ANY PEER HAS EVER DECLARED TO THIS STATE,
     * published where it is learned instead of re-derived by a walk.
     *
     * The tripwire's input is a MAXIMUM OVER DECLARATIONS, and a
     * declaration is a per-frame event the receive path already sees one
     * at a time — so the maximum is maintained at the stamp
     * (`kraftRpcPopulate`'s peer-term arm, rpc.c) by a raise-only
     * compare-and-store, and the evaluator reads ONE word.
     *
     * WHY IT IS NOT A WALK.  Deriving it needed `NODES_OLD_NODES(state)`
     * — the membership CONTAINER POINTER, which
     * `kraftRpcJointConsensusFinalize` replaces non-atomically inside
     * the membership section — read from a thread that was not the one
     * swapping it.  That is a C11 data race on the pointer
     * itself (ThreadSanitizer reported it as rpc.c's swap versus
     * kraft.c's walk), and no per-element tolerance argument reaches it:
     * the reader is not tolerating a stale ELEMENT, it is dereferencing
     * a vec another thread is in the middle of relabelling.  The
     * membership view cannot serve the walk either — `lastObservedTerm`
     * changes at FRAME rate while a view is republished only at
     * MEMBERSHIP-CHANGE rate, so a copy in a view row would be a
     * measurement of when the last GROW happened.  A published maximum
     * is the only form that is both race-free and current.
     *
     * ZERO = nothing has ever been heard, which is the `heard` gate the
     * evaluator applies: a node that is genuinely alone is not a
     * runaway.
     *
     * A DEPARTED PEER'S DECLARATION IS NOT RETRACTED, deliberately.  The
     * walk this replaces dropped a removed peer's term from the maximum;
     * this latches it.  The direction is safe and it is the only
     * direction that can be: the report fires when self is ahead BY MORE
     * than normal campaigning explains, so a latched maximum can only
     * make the gap SMALLER and the tripwire QUIETER — it can suppress a
     * report, never invent one.  It is also what the maximum already
     * meant: "the highest term any peer has DECLARED", which a peer
     * leaving does not un-declare.
     *
     * A plain owner field: raised by the owner's receive path and read
     * by the evaluator on the owner's tick pass. */
    uint64_t maxObservedPeerTerm;

    /* THE TRIPWIRE'S COPY OF `self->consensus.term`.
     *
     * `consensus.term` is written on term adoption, on a vote grant's
     * adoption and on every campaign, always on the state's owner
     * (`ownerId`), and every consensus DECISION reads it there.  The
     * term-runaway tripwire reads this copy instead.
     *
     * Stamped by the owning thread in `kraftStatePersistTermVote`, the
     * single funnel EVERY runtime term mutation passes through
     * immediately after its in-memory stamp, and at the boot restore
     * that seeds the term before any other thread exists.  A plain owner
     * field: written and read only by the state's owner.  It is strictly
     * an OBSERVATION, nothing in the consensus path reads it, and the
     * tripwire's threshold is many terms wide over a multi-election
     * window — so a copy that lags by one mutation (a candidacy whose
     * term the persist refusal rolls back) can only shift a diagnostic,
     * never a decision. */
    uint64_t selfTermPublished;

    /* Self voter-eligibility (learner-by-default substrate).
     *
     * When true (the default for every genesis voter, restarted voter,
     * and standalone node), this state behaves as an ordinary Raft
     * voter: its election timer arms, it may become a candidate, and it
     * self-votes in pre-vote and real-vote rounds.
     *
     * When false this state is a LEARNER (Raft §4.2.1 catching-up
     * server / non-voting replica) with respect to ITSELF: it still
     * RECEIVES and applies AppendEntries, still ACKs them (so a joint
     * round it belongs to can commit on its acks), and still grants
     * votes to legitimate candidates — but it never starts its own
     * candidacy.  kraftRpcRequestVote / kraftRpcRequestPreVote refuse to
     * transition this node to CANDIDATE/PRE_CANDIDATE while the flag is
     * false, so an empty-log state a fresh MEET-joiner stands up for a
     * shard it has not yet been admitted to can never self-elect a
     * phantom leader of that group.
     *
     * The flag is a SELF property, orthogonal to a member's role
     * (which marks OTHER nodes non-voting in a configuration).
     *
     * ONE WRITER ON EVERY RAFT STATE: the learner rule below.  The flag
     * is never an input; every outermost exit of the membership section
     * re-derives it from the membership object, so between sections it
     * is a pure function of the two runs, the view epoch, the window,
     * the retire latch, the bound's shape and the held position.  Every
     * transition that
     * changes one of the first four (a fold, finalize, an undo, the self
     * seed, an unseat, the latch) is a section whose exit derives the new
     * value.  The shape's SEAT writer (kraftStateSeatAtBound) and its end
     * (the install's completion) each publish the shape and then fold a
     * configuration in the same act, so that fold's exit derives the
     * flag; a refused seat fold restores the prior shape after its exit,
     * over a baseline it emptied, which reads ineligible either way.
     * There are exactly two writers outside it:
     *   - kraftStateInitStandalone.  A standalone state allocates no
     *     membership vecs, applies no configuration entry and never
     *     campaigns, and it opens a section only at teardown (the detach
     *     funnel), so the flag is no membership fact there; the store
     *     is one atomic store.
     *   - kraftStateSelfVoterEligibleRawStoreForTest, the test-only
     *     bypass that stands in for the defect the learner rule's breach
     *     rail exists to catch. */
    _Atomic bool selfVoterEligible;

    /* ── THE LEARNER RULE (INV-KRAFT-LEARNER-RULE) ──────────────────────
     *
     * At every OUTERMOST exit of the membership section
     * (kraftMembershipMutateEnd, before the view it publishes is built)
     * kraft writes, on every raft state,
     *
     *     selfVoterEligible := L ∧ ¬retired ∧ ¬stopped ∧ ¬seated ∧ ¬held
     *     L       := self is a voter of NODES_OLD or of NODES_NEW
     *     retired := retireLatchSet ∧ retireLatchEpoch = view epoch
     *     stopped := jointConsensusStartIndex ≠ 0 ∧ |NODES_NEW| = 0
     *     seated  := the published snapshot bound's shape is SEAT
     *     held    := heldIndex ≠ 0 ∨ ackFloorIndex ≠ 0 (the held positions)
     *
     * so no boot-time write is one of its inputs, and an embedder reaches
     * it only through a fact it states inside a section (the retire latch,
     * the held position).  A node a START names only as a learner reads
     * false at that START's own exit; a voter a round removes reads false
     * at its END's commit; a joiner whose self seed was withdrawn
     * (kraftStateSelfUnseat) reads false until an entry names it; a
     * state seated at a SEAT bound reads false from the seat's fold to
     * the fold of the install that turns the bound into a CUT, whatever
     * its configuration names: it holds none of the body its vote floor
     * states, so it grants by that floor and stands for nothing.  A state
     * holding a position reads false until the hold ends, for the same
     * reason: it stands for an image, or acknowledgements, its log does not
     * hold yet, so it grants by that position and campaigns not.  The
     * library ends a hold where its log reaches it
     * (kraftStateHoldsEndWhereReached); the embedder ends one no log can
     * reach.
     *
     * STOPPED is the one state a configuration entry this node could
     * not name leaves behind: a START whose records the fold could not
     * seat whole opens its window over an empty NEW (the fold's refusal
     * arm), so the node decides nothing in it and must not campaign
     * either, since a leader's transfer may still pick it (the target
     * gates read only the leader's view).  It ends only through the
     * log — a truncation that takes the START back, an override fold,
     * or a bound that folds past the round — each a section whose exit
     * derives the flag again.  A COMMITTED START is never truncated, and
     * a member that acks every append never falls behind the leader's
     * bound, so for a committed START on a live member the one exit is
     * the override: a replicated FORCE entry, whose whole fold unwinds
     * the round (configWholeFold_ with overridesOpenRound).
     *
     * While stopped the node cuts to START - 1 and no higher (a cut at
     * or above an open round's start is refused, closed rounds included),
     * so its log grows above the START until a FORCE.  That growth is the
     * stop's contract, not a defect, and it is visible: the embedder's
     * refused-configuration-payload count, the `[KRAFT-INTEGRITY] ...
     * STOPPED` lines and the no-cut line's `binding=open_round`.  After
     * the FORCE commits, the floor walk passes the START and the log
     * cuts again.
     *
     * THE RETIRE LATCH is the embedder's self-retire, stated as a fact
     * about a configuration: kraftStateSelfRetireLatch records the view
     * epoch at which a voter said NOT_A_MEMBER with a newer committed
     * excluding epoch, or an older one its log lacks, or an older one
     * under a committed term above its epoch's term, or with this
     * state's own END attested committed (kraftStateExcludedByRefusal).
     * Keyed by the epoch, so any configuration entry that takes effect
     * after it clears it, and an undo that restores exactly that epoch
     * re-raises it.  An explicit `retireLatchSet` rather than a zero
     * epoch, because (0, 0) is the honest epoch of a seeded view no entry
     * has touched, and a latch taken there must still hold.  The latch
     * fields are section-owned. */
    bool retireLatchSet;
    kraftViewConfigEpoch retireLatchEpoch;

    /* THE HELD POSITIONS, two sources, one reading.  While either stands
     * the vote and the pre-vote deny a candidate whose last entry is below
     * it by §5.4.1 (the later last term first, then the longer log), and
     * the learner rule lowers the flag.  Owner fields; the four positions
     * are written only inside a membership section, `heldDenialTerm` (the
     * candidate term the denial line last named) by that line.
     *
     * THE EMBEDDER'S (kraftStateHoldPosition): `heldIndex`, `heldTerm`,
     * `heldDigest`, a position its state machine stands for which this
     * log does not hold yet — an image installed above the log, or a
     * statement it will be re-seated at.  A `heldTerm` of 0 denies every
     * candidate.  Ended by the embedder, and by the library where this log
     * holds it by pair and stated digest or a CUT bound covers it
     * (kraftStateHoldsEndWhereReached).
     *
     * THE ACKNOWLEDGED FLOOR, the library's: `ackFloorIndex`,
     * `ackFloorTerm`, the highest position this state acknowledged on a
     * leader's lineage which its log no longer holds, raised from the
     * bound record it was seated from (kraftSnapshotBound.ackIndex).  Its
     * term is always stated.  Ended by the library alone, where this log
     * names any entry at its index or a CUT bound covers it: a log that
     * reaches the index from a leader holds every committed entry at or
     * below it. */
    kraftRpcUniqueIndex heldIndex;
    kraftTerm heldTerm;
    uint64_t heldDigest;
    kraftTerm heldDenialTerm;
    kraftRpcUniqueIndex ackFloorIndex;
    kraftTerm ackFloorTerm;

    /* THIS STATE'S OWNED-STATE ARENA — the reader gate, the idle stamp,
     * the row array and its lock, the release conjunction and the HOLD
     * terminal, all of it the substrate's
     * (INV-OWNED-STATE-SINGLE-WRITER-GATED-READERS, ownedState.h).  Two
     * cargoes ride it, and they differ only in a release function and a
     * describe function per row:
     *
     *   NODES retired by a runtime membership change.  A
     *   worker thread can hold an interior pointer into a kraftNode's
     *   client (e.g. a MEET/STATS/membership-build walk of NODES_OLD
     *   reading node->client->ip.ip) concurrently with another thread
     *   releasing that node.  The nodes are detached from the membership
     *   vecs IMMEDIATELY (so no new walk can observe them) but their
     *   memory is parked here (kraftStateDeferNodeFree).  TEARDOWN frees
     *   are NOT deferred (kraftNodeFree stays immediate).
     *
     *   SUPERSEDED MEMBERSHIP VIEWS, displaced by the publication at the
     *   end of a membership critical section, whose readers hold them by
     *   pointer with no bound short of this gate.
     *
     * THE READER GATE is entered by every reader that carries a
     * kraftNode pointer of THIS state out of the structure that owns it
     * — today the one such reader is the embedder's inbound
     * consensus-frame handler, which resolves a sender node (a member
     * of either run, voter or learner) and then dereferences it for the
     * whole dispatch, past any membership walk — and by every reader of
     * the published view.  The 2 s grace
     * is a bound on a WALK; that reader is not a walk, and the
     * embedder's own RECV STALL tripwire exists because it was measured
     * past a whole election timeout, which is what the arena's idle
     * stamp discharges.
     *
     * THE ARENA'S WRITERS, as they are under one owner per group: the
     * retire side runs on the state's OWNER (every node release and
     * every membership section — the joint END, the whole-configuration
     * folds — is an owner act) and, before the hand-over, on the BOOT
     * thread's reconstruction or the seat's builder; the release side
     * (kraftStateDrainNodeGraveyard) runs in the owner's per-state pass.
     * After the hand-over that is one thread, and the hand-over orders
     * every earlier retire before the owner's first drain.  The lock
     * keeps the arena correct without leaning on that order for any
     * caller that does not keep it.  It is a LEAF:
     * never held across a membership vec mutation (kraftNodeDetach runs
     * before it is taken), and its only calls under the lock are
     * realloc, the row's release function (a free) and the HOLD
     * reporter.  It is taken inside a membership section (the view's
     * retirement) and under no other kraft lock.
     *
     * kraftStateDestruct's final release is deliberately unlocked:
     * teardown runs after every thread that could retire has been
     * joined, and the mutex it would take is destroyed in the same
     * call. */
    ownedArena arena;

    /* ── THE MEMBERSHIP OBJECT'S ONE SECTION ──────────────────────────
     *
     * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION (the full contract
     * is at kraftMembershipMutateBegin, below).  The two membership
     * vecs (`nodes` of each run), the two `kraftNodes` FIELDS, the three
     * joint-phase indices and the round key, the view epoch,
     * `selfVoterEligible` and the config-undo journal are mutated ONLY inside
     * this section, by the state's owner (or BOOT / the builder before the
     * hand-over).  NO WALKER OPENS IT, and it takes no lock: the owner's
     * program order is the exclusion.
     *
     * It is never held across a park, an apply, a broadcast, a fan-out
     * or an embedder callback.  The publication below takes the arena's
     * own (substrate) lock through `ownedCellPublish`, whose whole body
     * is a bounded array push and whose only call is realloc.
     *
     * `membershipDepth` and `membershipOwner` are the nesting record,
     * and they exist because the mutation sites CALL each other:
     * a whole-configuration fold reaches a deferred node free, a config
     * undo reaches kraftNodeDetach, a commit transition reaches finalize.
     * The depth record makes ONE publication per LOGICAL mutation a
     * property of the mechanism.  `membershipOwner` is the OPENER'S
     * TOKEN, written at the outermost Begin and read relaxed: "held by
     * self" is a compare against it, exact on every shape a section is
     * opened on (a builder's seat before its hand-over included, where
     * the owner test passes every thread), and it is the honest producer
     * behind `mutation_off_section_total`: a mutation helper entered
     * without the section is DETECTED rather than found by a sanitizer a
     * build later.
     *
     * `membershipCell` is the published, immutable, value-carrying
     * snapshot every off-thread reader takes — an OWNED CELL, INDIRECT,
     * whose declared writer discipline is SERIALIZED and whose injected
     * predicate is the depth record above: publication is one release
     * exchange, reading is one acquire load inside the arena's reader
     * scope, and the displaced view retires into that same arena.
     * `membershipGeneration` is the monotone count of COMPLETED critical
     * sections, published AFTER the view so a walker whose view lags it
     * has genuinely read an older configuration (the only producers are
     * a failed view allocation and a state that has never mutated). */
    uint32_t membershipDepth; /* owner-private */
    /* Owner-private: did any MUTATE entry open or join the section now
     * held?  Only then does the outermost exit publish a view and
     * re-derive the learner rule; a section opened to READ
     * (kraftMembershipReadBegin) with no mutation inside it clears the
     * opener's token and nothing else. */
    bool membershipDirty;
    uint64_t membershipGenCounter;     /* owner-private */
    _Atomic uintptr_t membershipOwner; /* 0 = unheld */
    /* THE GROUP'S ONE PUBLICATION.  The cell carries the whole group
     * record — the membership half every walker reads AND the scalar
     * half (kraftGroupSnapshot) the owner takes — so the owner's pass
     * publication and a membership section's publication are the same
     * act on the same cell under the same section.  `groupLast` is the
     * scalar half the next publication carries (the owner's last take,
     * copied by a membership-only publication), and `groupSeq` the
     * owner's publication count; both are written only inside the
     * section. */
    ownedCell membershipCell;
    kraftGroupSnapshot groupLast;
    uint64_t groupSeq;
    /* THE OWNER'S LAST PEER TAKE, one row per member its last take named
     * (the take resets the table first), written by the owner's
     * publication and read by every publication — both inside the section
     * (kraftMemberPeerColumns).  Grown, never capped; freed with the
     * state. */
    kraftNodeId *groupLastPeerIds;
    kraftMemberPeerColumns *groupLastPeers;
    /* ...and the silence column the owner's publication carried for the
     * same row, so "did any carried column move" is an exact compare. */
    kraftTimestamp *groupLastHeardMs;
    uint32_t groupLastPeerCount;
    uint32_t groupLastPeerCap;
    _Atomic uint64_t membershipGeneration;
    /* HOW MANY LEARNER ROWS THE PUBLISHED VIEW HOLDS (both runs),
     * stored at every publication so a hot path that must not take
     * the section — the embedder's progress sink on the apply thread —
     * can ask "does this group have a learner at all?" with one relaxed
     * load.  A reading, never a decision: the view itself is the
     * authority. */
    _Atomic uint32_t viewLearnerCount;
    /* The node arena's declaration, per state: its HOLD
     * report horizon is derived from this state's election maximum. */
    ownedArenaDecl arenaDecl;

    /* ── THE STATE'S OWNER ───────────────────────────────────────────
     *
     * THE ONE SENTENCE, which every docblock in this library that names
     * a thread for a state's act points to rather than restates: the
     * state's owner is the thread that serves its frames, appends,
     * commits, applies, truncates and completes its installs.  "On the
     * state's owner" anywhere in kraft means exactly that thread, and
     * `kraftStateOnOwner` is the test.
     *
     * HOW THE OWNER IS NAMED.  The embedder hands a state to its owner
     * (`kraftStateOwnerSet`, before the owner's first act on it) and the
     * owner thread binds its own name about itself
     * (`kraftOwnerThreadBind`, a thread-local, so there is no window in
     * which the owner cannot recognise itself).  `ownerId` 0 is NO OWNER
     * REGISTERED, and then every caller is the owner — kraft's own
     * single-threaded runners, and an embedder that has not yet moved a
     * state's acts onto one thread.
     *
     * AN EMBEDDER THAT HAS NOT REGISTERED AN OWNER MUST STILL RUN EVERY
     * ACT ON ONE THREAD.  The state declares no lock that orders two
     * actors (only `logReadLock` stands, for the off-owner log-identity
     * readers): the mint, the vote binding, the read rounds and the
     * membership section are all program-ordered acts of the owner.
     * An embedder may register an owner for every state — e.g. a group
     * owner per RAFT state and one dedicated thread for the standalone
     * state.  A unit host registers none, and its one thread is every
     * state's owner.
     *
     * THE ENTRY CHECK.  Every library entry that mutates a state —
     * kraftRpcProcess, the leader submit, the timer entries, the
     * election owner pass, the truncation, the install
     * completion and the snapshot publication — calls
     * `kraftStateOwnerNoteEntry`, which on a state with a registered owner
     * and a caller that is not it COUNTS the entry
     * (`kraftOffOwnerEntryTotal`, MUST STAY ZERO), names the first one per
     * state on a `[KRAFT-OWNER]` line, and in a build with assertions
     * ASSERTS.  It never refuses the entry: an act stopped halfway is worse
     * than one run from the wrong thread, and the count is the reading
     * that makes the wrong thread visible (the ownedCell rule, ownedState.h).
     *
     * `ownerId` is written by `kraftStateOwnerSet` (release) and read by
     * every entry check (acquire); `offOwnerNamed` is the one-line latch. */
    _Atomic kraftOwnerId ownerId;
    _Atomic bool offOwnerNamed;
} kraftState;

/* IS AN IN-MEMORY DERIVATION OF THIS LOG LOST?  True while either latch
 * stands: the chain's (`logChain.lost`, the vector no longer follows the
 * store; released only by the boot fold or a fresh state) or the
 * configuration's (`configRefoldOwedFrom` != 0, the configuration is owed
 * a re-derivation; released only by a driver's whole re-run or a fresh
 * state).  Each latch is released only by what re-derives its own object
 * (INV-EACH-LATCH-RELEASED-BY-ITS-OWN-DERIVATION); this accessor is the
 * one reading of both, and every reader reads it, never the words: the
 * follower's AppendEntries, the install, both ballot receivers (through
 * their one refusal exit), both campaign entries, the promotion, the
 * chain's step-down at a raise and a bracket's close, the embedder's
 * read-index admissions and kraftStateExcludedByRefusal.  While it
 * answers true the state answers no frame, ballot, campaign or read
 * admission, and leads nothing.  Both words load acquire, pairing with
 * the owner's release stores, so it is callable from any thread. */
static inline bool kraftStateLogDerivationLost(const kraftState *state) {
    return atomic_load_explicit(&state->logChain.lost, memory_order_acquire) ||
           atomic_load_explicit(&state->configRefoldOwedFrom,
                                memory_order_acquire) != 0;
}

/* ONE coherent load of state->leader for readers off the kraft
 * processing thread.  The field flips valid<->NULL on every term
 * adoption / step-down / election start, so an off-thread reader that
 * loads it more than once (the `if (s->leader) use(s->leader->...)`
 * shape) can pass its NULL check and then dereference NULL on the
 * reload.  Snapshot once, then test and use the LOCAL.
 *
 * THE SNAPSHOT IS DEREFERENCEABLE ONLY INSIDE A READER HOLD.  No clock
 * discharges a reader any more (the node arena is declared
 * OWNED_RELEASE_READERS_ONLY — kraftStateDrainNodeGraveyard): a retired
 * leader node is released the moment the gate is observed idle after
 * its retire, so a caller that is not the tick MUST have entered
 * `KRAFT_NODE_READERS_HOLD(state)` BEFORE this load and must finish
 * with the pointer inside that hold.  A caller that wants the leader's
 * IDENTITY — every off-thread consumer in the tree today — calls
 * kraftLeaderIdSnapshot below instead, which takes the hold itself and
 * hands back a VALUE (INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD).
 *
 * Acquire pairs with the processing thread's store so the pointed-to
 * node's identity fields are visible. */
void kraftStateNodeLookupNoteGate(kraftState *state, const char *site);
/* THE DOOR, BY SIGNATURE.  `site` names the caller for the lookup rail:
 * every call passes kraftStateNodeLookupNoteGate, which counts (and, in a
 * serving process with assertions, ASSERTS) a call made with this state's
 * gate empty.  The second parameter is also what made the census a
 * COMPILER'S census: the one-argument form no longer exists, so every
 * caller in the tree had to be rewritten to either this (inside a hold)
 * or kraftLeaderIdSnapshot. */
static inline kraftNode *kraftLeaderSnapshot(kraftState *state,
                                             const char *site) {
    kraftStateNodeLookupNoteGate(state, site);
    return atomic_load_explicit(&state->leader, memory_order_acquire);
}

/* THE LEADER INSTALL: every `state->leader = <peer>` goes through here.
 * One release store.  Its argument is a frame's sender, resolved from
 * OLD, NEW or the known-peers table, or built fresh; both retire paths
 * take a node out of all three in the section that latches it, and no
 * retire runs between a frame's resolve and its install, so the argument
 * is never a parked node (asserted).  The retire clears the field iff it
 * names the node, so a departed node never stands in `leader` after its
 * release is decided. */
void kraftStateLeaderInstall(kraftState *state, kraftNode *node);

/* THE LEADER'S IDENTITY AS A VALUE.  Enters the reader hold, takes ONE
 * snapshot, copies `nodeId` out, leaves.  Returns false (and writes 0)
 * when no leader is known.  The bool carries "known" because a node id
 * of 0 is a LEGAL identity in kraft and never a sentinel. */
bool kraftLeaderIdSnapshot(kraftState *state, kraftNodeId *outId);

/* ONE coherent load of (term, role) for readers off the kraft
 * processing thread — the same discipline kraftLeaderSnapshot
 * establishes for `state->leader`, applied to the pair that changes
 * as one act.
 *
 * A role transition and its term move together: every adoption stores
 * the term and THEN the role, and the role store is the transition's
 * last act (see the ownership contracts at both declarations).  So a
 * reader that loads them independently can land between the two and
 * come away with a pair that never existed — FOLLOWER at the term it
 * held while still leading, or LEADER at a term it has already been
 * deposed out of.  Every consumer of such a pair is a gate, so the
 * mixed reading is a wrong DECISION, not a stale gauge.
 *
 * THE ORDER IS THE POINT: `role` is loaded FIRST and with ACQUIRE.  It
 * is the discriminator the writer publishes last, so acquiring it
 * synchronises-with that release and makes the term stored before it
 * visible; the term itself is then loaded relaxed, because the edge
 * that orders it is already established and a second acquire would buy
 * nothing.  Loading term first would reintroduce exactly the straddle
 * this exists to remove.
 *
 * NULL-safe: an absent node reads as role 0 (kraftRoles[0] is
 * "_UNDEFINED_") at term 0, which no arm mistakes for a live role. */
typedef struct kraftConsensusView {
    kraftTerm term;
    kraftRole role;
} kraftConsensusView;

static inline kraftConsensusView kraftConsensusSnapshot(const kraftNode *node) {
    kraftConsensusView view = {.term = 0, .role = (kraftRole)0};
    if (!node) {
        return view;
    }

    kraftNode *n = (kraftNode *)node;
    view.role = atomic_load_explicit(&n->consensus.role, memory_order_acquire);
    view.term = atomic_load_explicit(&n->consensus.term, memory_order_relaxed);
    return view;
}

/* ACCESSORS FOR THE SINGLE-WRITER LEVELS.
 *
 * Each of the fields below has exactly one writer thread class and
 * readers on every other, and each carries its ownership contract at
 * its declaration.  These inlines are how the contract is spelled at a
 * call site, so the ORDER is chosen by NAME rather than re-derived by
 * whoever is editing:
 *
 *   ...Store    RELEASE — the writer publishing a new level.
 *   ...Acquire  ACQUIRE — a reader whose next act is a DECISION gated
 *               on the value (a commit verdict, a read frontier, a
 *               Leader Completeness cap, a routing choice).
 *   ...Relaxed  RELAXED — an observability render, and the owner
 *               thread re-reading a value it wrote itself, where the
 *               happens-before edge exists by program order and an
 *               acquire would buy nothing.
 *
 * A raw `->consensus.term` (or the like) at a new call site is a site
 * that escaped the contract; there is no fourth spelling. */
/* kraftNode levels. */
static inline kraftTerm kraftNodeTermRelaxed(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.term,
                                memory_order_relaxed);
}

static inline kraftTerm kraftNodeTermAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.term,
                                memory_order_acquire);
}

static inline void kraftNodeTermStore(kraftNode *node, kraftTerm term) {
    atomic_store_explicit(&node->consensus.term, term, memory_order_release);
}

/* THE BALLOT SLOTS' accessors — the ONE spelling of each side of
 * INV-KRAFT-VOTE-TALLY-SINGLE-OWNER: plain owner fields, written and
 * folded by the state's owner.  The RESET is a store of 0. */
static inline uint64_t kraftNodeBallotAcquire(const kraftNode *node,
                                              bool preVote) {
    return preVote ? node->preVoteBallot : node->voteBallot;
}

static inline void kraftNodeBallotStore(kraftNode *node, bool preVote,
                                        uint64_t ballot) {
    if (preVote) {
        node->preVoteBallot = ballot;
    } else {
        node->voteBallot = ballot;
    }
}

static inline kraftRpcUniqueIndex
kraftNodeCurrentIndexRelaxed(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.currentIndex,
                                memory_order_relaxed);
}

static inline kraftRpcUniqueIndex
kraftNodeCurrentIndexAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.currentIndex,
                                memory_order_acquire);
}

static inline void kraftNodeCurrentIndexStore(kraftNode *node,
                                              kraftRpcUniqueIndex index) {
    atomic_store_explicit(&node->consensus.currentIndex, index,
                          memory_order_release);
}

static inline kraftTerm kraftNodeCurrentTermRelaxed(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.currentTerm,
                                memory_order_relaxed);
}

static inline kraftTerm kraftNodeCurrentTermAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->consensus.currentTerm,
                                memory_order_acquire);
}

static inline void kraftNodeCurrentTermStore(kraftNode *node, kraftTerm term) {
    atomic_store_explicit(&node->consensus.currentTerm, term,
                          memory_order_release);
}

/* THE LOG-TAIL PAIR, read as ONE observation.  `currentTerm` is stored
 * FIRST and `currentIndex` LAST, both release (kraftStateSetLogTail and
 * kraftStateRefreshLogTail, the pair's only writers), so a reader that
 * loads the INDEX first with acquire and the term second holds a pair
 * whose term is never OLDER than the restatement its index came from.
 * That is the reading the follower's heartbeat cap needs — the term is
 * the DISCRIMINATOR (is the tail at the leader's term) and the index the
 * value it licenses — stated here once rather than at every site.  It
 * is NOT a snapshot of one restatement: across the one schedule that
 * puts both writer classes in flight (the OWED ordering defect at
 * `currentIndex`'s declaration) the pair may straddle two restatements,
 * which no order of two loads can close and which that defect's closure
 * owns.  On the follower's own thread the writer and this reader are
 * the same thread, so there the pair is exact. */
static inline void kraftNodeLogTailLoad(const kraftNode *node,
                                        kraftRpcUniqueIndex *outIndex,
                                        kraftTerm *outTerm) {
    *outIndex = kraftNodeCurrentIndexAcquire(node);
    *outTerm = (kraftTerm)kraftNodeCurrentTermAcquire(node);
}

static inline kraftTimestamp
kraftNodeLastContactRelaxed(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->lastContact,
                                memory_order_relaxed);
}

static inline kraftTimestamp
kraftNodeLastContactAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->lastContact,
                                memory_order_acquire);
}

static inline void kraftNodeLastContactStore(kraftNode *node,
                                             kraftTimestamp stamp) {
    atomic_store_explicit(&node->lastContact, stamp, memory_order_release);
}

static inline void kraftNodeParticipationStore(kraftNode *node,
                                               kraftParticipation p) {
    atomic_store_explicit(&node->participation, p, memory_order_release);
}

static inline kraftParticipation
kraftNodeParticipationRelaxed(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->participation,
                                memory_order_relaxed);
}

static inline kraftParticipation
kraftNodeParticipationAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->participation,
                                memory_order_acquire);
}

static inline void kraftNodeApplyWindowFullStore(kraftNode *node,
                                                 const bool full) {
    atomic_store_explicit(&node->applyWindowFull, full, memory_order_release);
}

static inline bool kraftNodeApplyWindowFullAcquire(const kraftNode *node) {
    return atomic_load_explicit(&((kraftNode *)node)->applyWindowFull,
                                memory_order_acquire);
}

/* Per-peer send records (the (time, stamp) pairs in leaderData; the
 * contract is stated on the fields).  The time readers are relaxed —
 * STATS ages.  The stamp-matched readers are the histogram samplers. */
static inline uint64_t kraftNodeRealAppendSendUsRelaxed(const kraftNode *node) {
    return atomic_load_explicit(
        &((kraftNode *)node)->consensus.leaderData.lastRealAppendSendUs,
        memory_order_relaxed);
}

static inline uint64_t kraftNodeHeartbeatSendUsRelaxed(const kraftNode *node) {
    return atomic_load_explicit(
        &((kraftNode *)node)->consensus.leaderData.lastHeartbeatSendUs,
        memory_order_relaxed);
}

/* One send of a class: the time (relaxed — STATS reads it alone), then
 * the stamp, a plain owner field. */
static inline void kraftNodeSendRecordStore(_Atomic uint64_t *us_field,
                                            uint64_t *stamp_field, uint64_t us,
                                            uint64_t stamp) {
    atomic_store_explicit(us_field, us, memory_order_relaxed);
    *stamp_field = stamp;
}

static inline void kraftNodeRealAppendSendRecord(kraftNode *node, uint64_t us,
                                                 uint64_t stamp) {
    kraftNodeSendRecordStore(
        &node->consensus.leaderData.lastRealAppendSendUs,
        &node->consensus.leaderData.lastRealAppendSendStamp, us, stamp);
}

static inline void kraftNodeHeartbeatSendRecord(kraftNode *node, uint64_t us,
                                                uint64_t stamp) {
    kraftNodeSendRecordStore(&node->consensus.leaderData.lastHeartbeatSendUs,
                             &node->consensus.leaderData.lastHeartbeatSendStamp,
                             us, stamp);
}

/* The send time of the frame whose stamp a reply echoed, if this record
 * still names it.  Writer and reader are both the state's owner, so the
 * record is one program-order pair: a stamp equal to the echoed one
 * means the time beside it was stored for that very frame, and a record
 * overwritten by a newer send answers false — no sample, never one of
 * another frame.  A zero stamp names no frame (a non-member's frame
 * takes none) and never matches. */
static inline bool
kraftNodeSendRecordUsOfStamp(const _Atomic uint64_t *us_field,
                             const uint64_t *stamp_field, uint64_t echoed,
                             uint64_t *us_out) {
    if (echoed == 0 || *stamp_field != echoed) {
        return false;
    }
    *us_out = atomic_load_explicit((_Atomic uint64_t *)us_field,
                                   memory_order_relaxed);
    return true;
}

static inline bool kraftNodeRealAppendSendUsOfStamp(const kraftNode *node,
                                                    uint64_t echoed,
                                                    uint64_t *us_out) {
    return kraftNodeSendRecordUsOfStamp(
        &node->consensus.leaderData.lastRealAppendSendUs,
        &node->consensus.leaderData.lastRealAppendSendStamp, echoed, us_out);
}

static inline bool kraftNodeHeartbeatSendUsOfStamp(const kraftNode *node,
                                                   uint64_t echoed,
                                                   uint64_t *us_out) {
    return kraftNodeSendRecordUsOfStamp(
        &node->consensus.leaderData.lastHeartbeatSendUs,
        &node->consensus.leaderData.lastHeartbeatSendStamp, echoed, us_out);
}

/* kraftState levels. */
static inline kraftRpcUniqueIndex
kraftStateCommitIndexRelaxed(const kraftState *state) {
    return atomic_load_explicit(&((kraftState *)state)->commitIndex,
                                memory_order_relaxed);
}

static inline kraftRpcUniqueIndex
kraftStateCommitIndexAcquire(const kraftState *state) {
    return atomic_load_explicit(&((kraftState *)state)->commitIndex,
                                memory_order_acquire);
}

static inline void kraftStateCommitIndexStore(kraftState *state,
                                              kraftRpcUniqueIndex index) {
    atomic_store_explicit(&state->commitIndex, index, memory_order_release);
}

static inline kraftRpcUniqueIndex
kraftStateLastAppliedRelaxed(const kraftState *state) {
    return atomic_load_explicit(&((kraftState *)state)->lastApplied,
                                memory_order_relaxed);
}

static inline kraftRpcUniqueIndex
kraftStateLastAppliedAcquire(const kraftState *state) {
    return atomic_load_explicit(&((kraftState *)state)->lastApplied,
                                memory_order_acquire);
}

static inline void kraftStateLastAppliedStore(kraftState *state,
                                              kraftRpcUniqueIndex index) {
    atomic_store_explicit(&state->lastApplied, index, memory_order_release);
}

/* THE TERM OF THE INDEX BEING APPLIED OR NOTIFIED (`appliedEntryTerm`):
 * valid inside `internals.data.apply` and `internals.data.notify_applied`,
 * on the owner that runs them — the entry's own term for a log index, the
 * covered term for the install's covered edge.  Outside those callbacks it
 * names the last index they served.  No callback signature carries it, so
 * every embedder that does not ask pays nothing. */
static inline kraftTerm kraftStateApplyingTerm(const kraftState *state) {
    return state ? state->appliedEntryTerm : 0;
}

static inline kraftRpcUniqueIndex
kraftStateVisibleIndexAcquire(const kraftState *state) {
    return atomic_load_explicit(&((kraftState *)state)->visibleIndex,
                                memory_order_acquire);
}

/* The committed-conflict latch's value (kraftCommittedConflictLatch).
 * Any thread. */
static inline kraftCommittedConflictLatch
kraftStateCommittedConflictLatchAcquire(const kraftState *state) {
    return (kraftCommittedConflictLatch)atomic_load_explicit(
        &((kraftState *)state)->committedConflictLatch, memory_order_acquire);
}

/* The activation judge's last verdict plus one, 0 when no judge ran
 * (field contract at kraftState.committedConflictActivation).  Any
 * thread. */
static inline uint8_t
kraftStateCommittedConflictActivationAcquire(const kraftState *state) {
    return atomic_load_explicit(
        &((kraftState *)state)->committedConflictActivation,
        memory_order_acquire);
}

/* The divergence index the latest REBUILD verdict named (field contract
 * at kraftState.committedConflictFloor), 0 when none.  The state's owner. */
static inline kraftRpcUniqueIndex
kraftStateCommittedConflictFloor(const kraftState *state) {
    return state ? state->committedConflictFloor : 0;
}

/* WHETHER A PROVABLE COMMITTED CONFLICT REBUILDS THIS STATE: install
 * authority bound AND the embedder not declaring that a conflict holds
 * (internals.snapshot.conflictHolds).  The ONE predicate the live
 * disposition (followerCommittedConflict_) and the activation's restore
 * (kraftStateRestorePersistentCommittedConflict) read, so a state that
 * may be installed only while empty still HOLDS a contradicted prefix
 * and never draws an install over a non-empty store from one.  Any
 * thread after publication (both fields are write-once before it). */
static inline bool kraftStateConflictRebuilds(const kraftState *state) {
    return state && state->internals.snapshot.install_apply != NULL &&
           !state->internals.snapshot.conflictHolds;
}

/* THE RE-HOST-OWED LEVEL (kraftState.rehostOwed): raise once, on the
 * state's owner, in the act that answers the refused install (so the
 * refusal and every later frame announce the withhold); never lowered in
 * the incarnation.  Idempotent.  NULL-safe. */
static inline void kraftStateRehostOwedRaise(kraftState *state) {
    if (state) {
        atomic_store_explicit(&state->rehostOwed, true, memory_order_release);
    }
}

/* Whether this incarnation owes a re-host at its next boot.  Any thread. */
static inline bool kraftStateRehostOwed(const kraftState *state) {
    return state && atomic_load_explicit(&((kraftState *)state)->rehostOwed,
                                         memory_order_acquire);
}

/* True while this member's committed prefix is KNOWN contradicted by a
 * leader frame (the committed-conflict latch, either value): every read
 * class refuses it.  Any thread. */
static inline bool
kraftStateCommittedConflictNotedAcquire(const kraftState *state) {
    return kraftStateCommittedConflictLatchAcquire(state) !=
           KRAFT_COMMITTED_CONFLICT_NONE;
}

/* THE INDEX THIS TERM'S LEADER VERIFIED, read as one pair (any thread).
 * `*term` is this node's current term and `*index` the highest index at
 * which that term's leader proved this log's prefix equal to its own by
 * pair and chain digest, 0 when it has proved none: a pair published in
 * an earlier term states nothing for this one, which is the reset at
 * every term change, a candidate's own included.  Equal digests at an
 * index are identical prefixes through it, and one term has one leader,
 * so a read certificate of `*term` at any index at or below `*index`
 * names the entry this log holds there.  The published term is read on
 * both sides of the index, so an index is never paired with another
 * write's term. */
static inline void kraftStateLeaderVerifiedRead(const kraftState *state,
                                                kraftTerm *term,
                                                kraftRpcUniqueIndex *index) {
    kraftTerm published = 0;
    kraftRpcUniqueIndex at = 0;
    for (;;) {
        published = atomic_load_explicit(&state->leaderVerifiedTerm,
                                         memory_order_acquire);
        at = atomic_load_explicit(&state->leaderVerifiedIndex,
                                  memory_order_acquire);
        if (atomic_load_explicit(&state->leaderVerifiedTerm,
                                 memory_order_acquire) == published) {
            break;
        }
    }
    const kraftTerm now = kraftNodeTermAcquire(state->self);
    *term = now;
    *index = published == now ? at : 0;
}

/* THE ONE WRITER of the verified pair: the frame thread, after the
 * bracket that holds the entries through `index` committed.  A new term
 * zeroes the index before it publishes the term, so no reader pairs the
 * new term with the old term's index; within a term the index only
 * rises. */
static inline void
kraftStateLeaderVerifiedRaise(kraftState *state, const kraftTerm term,
                              const kraftRpcUniqueIndex index) {
    if (atomic_load_explicit(&state->leaderVerifiedTerm,
                             memory_order_relaxed) != term) {
        atomic_store_explicit(&state->leaderVerifiedIndex, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&state->leaderVerifiedTerm, term,
                              memory_order_release);
    }
    if (index > atomic_load_explicit(&state->leaderVerifiedIndex,
                                     memory_order_relaxed)) {
        atomic_store_explicit(&state->leaderVerifiedIndex, index,
                              memory_order_release);
    }
}

/* THE EMBEDDER'S DECLARATION that every entry through `index` is
 * visible in this node's store.  Monotone: a lower or equal index is a
 * no-op, so a late drain pass can never move the frontier back.  Called
 * from the embedder's apply-drain thread; the value is read by the
 * transport loop when it populates an AppendEntries OK and by the leader
 * counting itself.  NULL-safe.  Returns true iff THIS call raised the
 * frontier (its CAS-max won), which is the edge
 * kraftStateReportVisibleAdvance carries. */
bool kraftStateNoteVisible(kraftState *state, kraftRpcUniqueIndex index);

/* THE VISIBLE ADVANCE'S EDGE, called on the state's owner right after a
 * kraftStateNoteVisible that returned true, by an embedder whose
 * acknowledgement level reads the report (the every-voter level); it
 * acts whenever it is called:
 *   - a FOLLOWER sends its leader one AppendEntries OK built from its
 *     report record (state->followerReport): the recorded match point
 *     and term, the new store-visible frontier, and an echoed send
 *     stamp of 0.  The stamp is 0 because this frame answers no
 *     AppendEntries, so it must never raise the leader's echo record
 *     (readIndex confirms on that record).  Sent only when the record
 *     is at the node's current term and names the installed leader,
 *     which is not this node;
 *   - a LEADER fires notify_visible_advanced with its own node id: its
 *     own frontier is a term of kraftEveryVoterVisible, and nothing
 *     else wakes a waiter on it.
 * The leader credits the report exactly as any OK (the stale-term
 * guard, the Leader-Completeness cap, the same-chain proof, then
 * `min(visibleIndex, match point)` only upward), so it carries nothing
 * the next heartbeat's OK would not have carried — earlier.  Returns
 * true iff a frame was sent or the notify fired. */
bool kraftStateReportVisibleAdvance(kraftState *state);

/* THE EVERY-VOTER PREDICATE: has every voter of the held view reported
 * a store-visible frontier at or above N — self by its own
 * visibleIndex, every other voter by the record its AppendEntries OKs
 * built (leaderData.visibleIndex)?  The voters are those of every
 * configuration the latest COMMITTED entry may still be: both voter
 * prefixes from a START's append until its END COMMITS (not the commit
 * rule's phases: a voter an appended END removes is still a voter of the
 * committed joint configuration), the one configuration otherwise;
 * learners never counted.  A row whose node has left the
 * live sets counts as "not visible", the conservative side.  Meaningful
 * on the leader, whose records are live; on any other state the records
 * are whatever its last leadership left, so a caller that is not the
 * leader owes the step-down answer instead.  A state with no published
 * view approves nothing. */
bool kraftEveryVoterVisible(kraftState *state, kraftRpcUniqueIndex N);

/* Query the self voter-eligibility flag: the learner rule's last
 * derivation (INV-KRAFT-LEARNER-RULE, at the `selfVoterEligible`
 * field).  There is no setter: the flag is derived at every section
 * exit from the membership object, so no embedder judgement taken at
 * one instant can cap or raise a later configuration's answer.
 * NULL-safe (false). */
bool kraftStateSelfVoterEligible(const kraftState *state);

/* Withdraw the seat kraftStateInitRaft gave this node: self leaves both
 * voter sets (one section).  For a node that JOINS a
 * cluster — it is a member of nothing until a configuration entry
 * names it, and that entry's fold seats it again.  Returns true when a
 * seat was withdrawn.  The section's exit derives the flag from the
 * emptied membership, so the node reads ineligible from here.
 *
 * REFUSED (false, nothing withdrawn) while a membership round is open
 * and self is the last voter of the configuration it installs — the
 * refusal kraftStateDeferNodeFree makes, by the same test, for the same
 * reason.  Every caller withdraws the seat before the state's first
 * configuration fold, where no round is open. */
bool kraftStateSelfUnseat(kraftState *state);

/* THE SELF-RETIRE LATCH — the embedder's self-retire, stated as a fact
 * about a configuration rather than as a write of the flag.
 *
 * One section.  Records the state's CURRENT view epoch as the retire
 * latch and writes nothing else: the exit's re-derivation reads the
 * latch and lowers the flag, and the next configuration entry that
 * takes effect (a new epoch) clears it.  NULL-safe. */
void kraftStateSelfRetireLatch(kraftState *state);

/* THE HELD POSITION — the embedder states that this state stands for the
 * position (index, term, digest), which its log does not hold yet: an
 * image the embedder installed above the log, or a statement it will be
 * re-seated at.  One section.  While a position is held:
 *   - the vote and the pre-vote deny a candidate whose last entry is below
 *     (index, term) by §5.4.1, as a SEAT's floor denies below it; a
 *     `term` of 0 (a position whose term the embedder cannot state)
 *     denies every candidate; each denial is named once per candidate
 *     term on the log;
 *   - the learner rule lowers the flag, so no candidacy starts: the
 *     election timeout's pre-vote and vote, a TimeoutNow's campaign and a
 *     forced configuration are each refused at their one gate.
 * A later call replaces the position.  THE HOLD ENDS, the section's exit
 * raising the flag where the other conjuncts allow, at the first of:
 *   - the library's one end (kraftStateHoldsEndWhereReached: after each
 *     follower bracket commits, after an install completes, at the end of
 *     kraftStateBoot), for a hold that states a term and a digest: this
 *     log holds that position by pair and digest, or a CUT bound above it
 *     covers it.  A hold that states no digest or no term is never ended
 *     there: the embedder chose to end it itself;
 *   - the embedder's call with an `index` of 0, idempotent.
 * THE EMBEDDER'S DUTY: a hold no log can reach — a term or a digest it
 * could not state, a position whose source is gone for good — is its to
 * end, on an operator's act or a forced configuration; until then a
 * majority of voters holding such positions elects nobody, since no
 * candidate is shown to hold them.  The state's owner, or the boot before
 * the state is reachable.  NULL-safe. */
void kraftStateHoldPosition(kraftState *state, kraftRpcUniqueIndex index,
                            kraftTerm term, uint64_t digest);

/* Is a position held, and which?  `index` and `term` may be NULL; both
 * read 0 when none is held.  The state's owner, or a thread the owner's
 * stop joined.  NULL-safe (false). */
bool kraftStateHeldPosition(const kraftState *state, kraftRpcUniqueIndex *index,
                            kraftTerm *term);

/* RAISE the acknowledged floor to (index, term), each half to the greater
 * of the two: the seat of a bound value that carries one
 * (boundSeatAndFold_, rpc.c) and the install's completion call it.  An
 * index or a term of 0 raises nothing.  One section; the state's owner,
 * or the boot before the state is reachable.  Declared for the library's
 * seats and its component tests; an embedder never raises it. */
void kraftStateAcknowledgedFloorRaise(kraftState *state,
                                      kraftRpcUniqueIndex index,
                                      kraftTerm term);

/* STAMP `b` WITH THE ACKNOWLEDGED FLOOR it must carry: the floor standing
 * on `state` and, while `state` is latched to REBUILD, (d - 1, u) below
 * the least divergence d its record names — u the term this log names at
 * d - 1, else the contradicted entry's own term — each half raised to
 * what `b` already carries; nothing where `b`'s own (index, term) is at
 * or above it by §5.4.1, since the bound itself then holds it as the
 * log's last entry.  Every bound the library writes
 * (kraftStatePersistSnapshotBound) or captures as a SEAT
 * (kraftStateBoundCapture, kraftStateBoundCaptureAtTail) is stamped; an
 * embedder that composes a seat itself stamps it before it writes it.
 * Reads `state`'s log under logReadLock; NULL-safe. */
void kraftStateBoundStampAcknowledged(kraftState *state, kraftSnapshotBound *b);

/* THE HELD POSITIONS' ONE END in the library: after each follower
 * bracket commits (processAppendEntries), after an install completes and
 * at the end of kraftStateBoot.  The embedder's hold ends where it states
 * a term and a digest and this log holds that position by pair and
 * digest, or a CUT bound above it covers it; the acknowledged floor ends
 * where this log names any entry at its index, at any term, or a CUT
 * bound covers it.  One section when anything ends, and one line naming
 * what ended.  The state's owner; NULL-safe. */
void kraftStateHoldsEndWhereReached(kraftState *state);

/* THE LATCH AS THE LEARNER RULE READS IT: `retireLatchSet` and
 * `retireLatchEpoch` equal to the state's CURRENT view epoch, read in one
 * membership section — so a latch a later configuration entry superseded
 * reads false, exactly as the rule's re-derivation would.  The question
 * an embedder asks before it replaces this state with a new one: was
 * this node retired from the configuration it holds now?  NULL-safe
 * (false). */
bool kraftStateSelfRetired(kraftState *state);

/* Is THIS node named, in any role, by either run of the state's published
 * view?  A learner counts: it is a member the configuration is seating.
 * From ONE published view, so a fold between two reads can never report
 * self in neither run.  NULL-safe (false). */
bool kraftStateSelfIsNamed(const kraftState *state);

/* THE CANDIDACY GATE's learner-rule check.  Called by
 * kraftRpcRequestVote and kraftRpcRequestPreVote after their
 * eligibility test.  It re-evaluates L (self a voter of either run)
 * inside the membership section and, if the flag reads TRUE while L is
 * FALSE, REFUSES the candidacy and counts one breach on
 * kraftLearnerBreachTotal.
 *
 * MUST STAY ZERO: between sections the flag EQUALS the rule by
 * construction (the exit re-derives it), so a breach can only
 * be observed when something wrote the flag, or an input of the rule,
 * outside the section.  The counter is process-wide, as the membership
 * rails are, and the refusal is fail-closed. */
bool kraftLearnerRuleRefusesCandidacy(kraftState *state, bool preVote);
uint64_t kraftLearnerBreachTotal(void);

/* TEST-ONLY: store the flag with NO section and NO rule, which is the
 * exact defect kraftLearnerBreachTotal exists to name.  One of the two
 * writers of `selfVoterEligible` outside the section (the field names
 * both); the kraft runner uses it to drive the breach rail's data path.
 * Never called by product code. */
void kraftStateSelfVoterEligibleRawStoreForTest(kraftState *state,
                                                bool eligible);

/* Predicate: does some row of the published membership view name self
 * with the VOTER role — in the baseline, or in the incoming run of an
 * open joint round?  A learner answers false (it is in a run's SET but
 * holds no vote); a node named by no run answers false.  Read by the
 * embedder for boot eligibility, the self-is-voter wire flag, the
 * serving role and the read classes.  NULL-safe (false on NULL). */
bool kraftStateSelfIsVoterInConfig(const kraftState *state);

/* Predicate: is self a member of the INCOMING (NEW) joint configuration
 * — i.e. an OPEN committed joint round names self?  Distinct from the
 * OLD-or-NEW predicate above: NODES_NEW is empty outside a joint round,
 * so this is true ONLY when a joint round admitting self is currently
 * open, never for a static env/snapshot seed.  NULL-safe (false). */
bool kraftStateSelfIsInJointNew(const kraftState *state);

/* THE MEMBERSHIP-VIEW STAMP — the read an embedder needs to turn
 * "our voter sets differ" into a well-posed question.
 *
 * kraftStateViewConfigEpoch returns the (term, index) of the last
 * configuration entry that took effect on this state, (0, 0) when none
 * ever has.  Two states are COMPARABLE only at an equal, non-zero
 * epoch: that pair names one log entry, and by log matching both sides
 * derived their configuration from the same prefix.  An unequal epoch
 * is a LAG, never a disagreement, and a zero epoch on either side is a
 * node whose view names no entry at all (a seeded genesis voter, a
 * joiner in its learner phase) — both are readings to report, never
 * alarms to raise.
 *
 * NULL-safe and reads plain scalars: it costs nothing, so an embedder
 * reads it AT THE READ (per encoded frame, per compare) rather than caching a
 * stamp that a membership change would have to remember to invalidate.
 *
 * THREADING: single-writer (this state's log-append / commit-advance
 * thread), relaxed off-thread read.  A reader that lags one transition
 * sees an older epoch, which refuses a comparison; it can never
 * manufacture one. */
kraftViewConfigEpoch kraftStateViewConfigEpoch(const kraftState *state);

/* THE EPOCH'S DIGEST (kraftState.viewConfigEpochDigest): the chain digest
 * at the entry kraftStateViewConfigEpoch names, 0 when not stated.  An
 * OWNER read — the field is not published in the view, and its two
 * readers (the named refusal, the requester's reading) run on the
 * state's owner.  NULL-safe (0). */
uint64_t kraftStateViewConfigEpochDigest(const kraftState *state);

/* Init (state) */

/* The value kraftStateNew / kraftStateConstruct stamp into
 * kraftState.constructed: the ASCII bytes 'K','R','F','T', a non-zero
 * 32-bit magic that no zero fill produces. */
#define KRAFT_STATE_CONSTRUCTED UINT32_C(0x4B524654)

kraftState *kraftStateNew(void);

/* IN-PLACE CONSTRUCTOR for a kraftState whose STORAGE THE EMBEDDER
 * OWNS — one embedded in the embedder's own struct, where there is no
 * allocation for kraftStateNew to make.  Initialises both mutexes and
 * stamps `constructed`.  REFUSES (returns false, touching nothing) a
 * state that already carries the stamp: a second construct would
 * overwrite live locks, so a refusal names a wiring fault at the
 * caller rather than a condition to absorb.  kraftStateNew is
 * calloc + this. */
bool kraftStateConstruct(kraftState *state);

/* THE MIRROR OF kraftStateConstruct: release everything the state
 * OWNS and destroy its locks, WITHOUT releasing the state's own
 * storage.  This is the half an embedder needs for a by-value
 * singleton, which reaches kraftStateFree by construction never — so
 * before this existed, that state's mutexes and every node it still
 * held went unreleased for the life of the process.
 *
 * THE NODE RECORDS IT FREES, each exactly once, each with its owned
 * client and that client's receive buffer: self; every record of either
 * run, a record seated in both runs (a joint round) freed once; every
 * known-peers record; every parked record.  The caller frees none of
 * them after this call: a record it frees itself it takes out of every
 * set first (kraftNodeFree), or leaves to this.
 *
 * PRECONDITION, the same one kraftStateFree has always carried: every
 * thread that could reach this state has been JOINED.  The walks below
 * take no guard, and one of the things destroyed is the guard they
 * would take.
 *
 * kraftStateFree is this plus free(state); an embedder that owns the
 * storage calls this and nothing else. */
void kraftStateDestruct(kraftState *state);

void kraftStateFree(kraftState *state);

/* Init (functionality).  `ip` is the caller's array of `ipCount` peer
 * addresses: kraft COPIES it (the array and every entry) and keeps the
 * copies as `initialIps` until the destructor.  The caller keeps
 * ownership of its own array and frees it however it allocated it, before
 * or after this call returns, whatever the result.  Returns false, with
 * nothing kept, when the state is not constructed or the copy cannot be
 * allocated.  The array is read-only to kraft (`kraftIp *const *`): a
 * caller's `kraftIp **` converts implicitly, and a caller holding a
 * read-only array needs no mutable copy to pass it. */
bool kraftStateInitRaft(kraftState *state, size_t ipCount, kraftIp *const *ip,
                        const kraftClusterId clusterId,
                        const kraftNodeId selfNodeId);
bool kraftStateInitStandalone(kraftState *state);

/* High-level submit API for state-machine command bytes.
 *
 * Caller-friendly thin wrapper around kraftRpcLeaderSendRpcCustomV2
 * for the common single-entry case.  Caller passes the
 * serialized command bytes; kraft handles:
 *   - assigning a log index
 *   - appending to the local kvidx log under
 *     KRAFT_STORAGE_CMD_APPEND_ENTRIES
 *   - in multi-node mode: broadcasting AppendEntries RPCs to
 *     followers
 *   - in standalone mode: auto-advancing commitIndex (the
 *     single-node IS its own quorum) so the apply callback at
 *     `state->internals.data.apply` fires
 *
 * Returns true on a successful append.  Returns false when:
 *   - state is NULL or not initialized
 *   - kraftLogAppendRow fails (out of disk space, duplicate index
 *     after a corrupt restart, etc.)
 *   - this node is not currently the leader (in multi-node mode)
 *
 * Thread safety: must be called from the kraft event-loop thread
 * (the same thread that owns kraftState's internal locking).
 * An in-process embedder can satisfy this by construction —
 * e.g. its proposer hook fires inside its own WAL append on a
 * worker thread that holds the shard lock, and kraft's
 * standalone-mode lock is the same lock. */
bool kraftSubmit(kraftState *state, const uint8_t *bytes, size_t len);

/* SUBMIT REFUSAL CLASS.  Every refusal arm on the submit path is
 * RETRYABLE, but they are retryable in DIFFERENT ways, and a bare
 * `false` collapsed them into an unrecoverable class: three arms'
 * diagnostics promise "submit refuses retryably, caller re-mints"
 * while no caller could even see WHICH refusal it got — a
 * consensus-ordered embedder metadata row (whose only write path is
 * this log) was simply lost when its two bounded attempts both
 * collided with a sub-millisecond burst of other submits (observed:
 * an owed membership-forget row that never landed).
 *
 *   NOT_LEADER / TERM_ADVANCED / TRANSFER_BLOCKED — routing/park
 *     class: do NOT tight-retry; re-route or park (owed-row queue).
 *   STALE_MINT / INDEX_OCCUPIED / BEGIN_FOREIGN — mint-collision
 *     class: refused at once, nothing minted; the caller re-submits
 *     after the log-transaction terminal (kraftLogTxnWake.h).
 *     BEGIN_FOREIGN means ONLY that another owner's bracket stands on
 *     the log's connection (the store's Begin answered
 *     KVIDX_ERROR_TRANSACTION_ACTIVE), whose terminal publishes the
 *     edge; INDEX_OCCUPIED means ONLY that the index's row is held (the
 *     insert answered KVIDX_ERROR_DUPLICATE_KEY).
 *   STORE_BUSY / STORE_FAILED / STORE_CLOSED — the store's own refusal
 *     of the log's Begin, insert or tail read, named by its class
 *     (kraftSubmitRefusalOfBegin): nothing minted, nothing appended.
 *     STORE_BUSY is retryable at the caller's own next act (a foreign
 *     holder publishes no kraft terminal); STORE_FAILED and STORE_CLOSED
 *     end the call, refused by name.
 *   CODEC_UNWIRED — RAFT-mode submit while the embedder's entry
 *     codec is not installed (runtime tier transition unwired it, or
 *     a per-group state was published before its codec install).
 *     Park/re-route class: retry only after the codec is rewired.
 *     NEVER falls back to a local-only append — an unbroadcast entry
 *     stamped at the live term is a phantom log row that can win a
 *     later election on log-comparison and then force-deliver itself
 *     over the true entry at the same (term, index): a same-term log
 *     fork.
 *   NOT_RUN — the embedder's own class: its owner never ran the submit
 *     it posted.  Retry-safe: nothing minted, nothing appended.
 *   ADMISSION — the embedder's admission hook refused the append at the
 *     mint point.  Park/re-offer class: nothing minted, nothing appended.
 *   OTHER — populate/commit/storage failures; caller policy.
 */
typedef enum kraftSubmitRefusal {
    KRAFT_SUBMIT_REFUSAL_NONE = 0,
    KRAFT_SUBMIT_REFUSAL_NOT_LEADER,
    KRAFT_SUBMIT_REFUSAL_TERM_ADVANCED,
    KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED,
    KRAFT_SUBMIT_REFUSAL_STALE_MINT,
    KRAFT_SUBMIT_REFUSAL_INDEX_OCCUPIED,
    KRAFT_SUBMIT_REFUSAL_BEGIN_FOREIGN,
    KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED,
    /* NOT_RUN — produced by EMBEDDERS, never by kraft: a submit the
     * embedder posted to the state's owner that the owner never ran
     * (the post was refused, stale, stopped, or abandoned before its
     * claim).  Nothing was minted and nothing was appended, so the
     * caller re-drives.  Distinct from every other class: this is not
     * a refusal ABOUT the entry, it is a statement that no mint was
     * attempted. */
    KRAFT_SUBMIT_REFUSAL_NOT_RUN,
    /* ENCODE_FAILED — the entry could not be encoded into the wire
     * frame (codec refused, allocation); nothing minted past the
     * index sync, nothing appended.  Caller policy, retry-safe.
     * TXN_COMMIT_FAILED — the store refused the local log
     * transaction's commit; kraft ABORTED it, rolled currentIndex back
     * to the durable maximum it reads, and broadcast nothing.  Whether
     * the row can come back after a crash is the STORE's property,
     * not kraft's: a store whose commit can fail after its record is
     * already durable (a write-ahead log whose sync failed after the
     * commit frame was written) may replay the entry on restart.
     * Retry-safe only on a store that guarantees a failed commit
     * leaves nothing durable; on any other, treat this class as
     * fail-stop (stop the node rather than answer), since a retry
     * could commit beside a replayed original.  A nonzero count names
     * the durable store, not consensus.  Both were
     * charged to OTHER, which made a storage fault and a codec fault
     * one indistinguishable reading. */
    KRAFT_SUBMIT_REFUSAL_ENCODE_FAILED,
    KRAFT_SUBMIT_REFUSAL_TXN_COMMIT_FAILED,
    /* REENTRANT — this thread is ALREADY inside this state's
     * mint, in the embedder's own standalone-write callback, and asked
     * to submit again.  That callback is appending rows at the tail it
     * read, so a nested mint would take the same tail: two writers of
     * one index range, interleaved by the call stack.  Refusing is
     * retry-SAFE in the strongest sense — nothing was minted, nothing
     * appended, no index consumed.
     *
     * The shape it closes: the embedder's persist drain runs INSIDE
     * that callback and appends to data shards; each append fires the
     * replication hook, which submits.  Whether the hook's submit
     * lands on THIS state depends on whether per-group routing is
     * active, so the old guard was a side effect of unrelated
     * conditions rather than an invariant.  MUST STAY ZERO: movement
     * names a write path that reaches the hook from inside the
     * standalone-write callback, which is a statement about which
     * code exists, never about load. */
    KRAFT_SUBMIT_REFUSAL_REENTRANT,
    /* TERM_FENCED — the caller named the term its entry may be minted in
     * (`expected_term`, non-zero) and this leader's term is another: the
     * mint act refused before minting, so nothing was appended.  The
     * embedder that forwards an entry on a peer's behalf names the term
     * the peer addressed, and answers this refusal as not-appended. */
    KRAFT_SUBMIT_REFUSAL_TERM_FENCED,
    /* ADMISSION — the embedder's admission hook (internals.submit.admit)
     * answered false at the mint point: the entry is one the embedder's
     * append rule refuses at this leader now.  Nothing was minted and
     * nothing appended, so the caller answers it as not-appended and
     * re-offers on its own schedule; the forwarded proposal's receive
     * answers it with the not-appended response (first = last = 0). */
    KRAFT_SUBMIT_REFUSAL_ADMISSION,
    /* STORE_BUSY — the store did not grant the log's write lock, or a
     * read the mint needed, within its budget (KVIDX_ERROR_LOCKED): a
     * foreign process or another thread holds the file.  Nothing minted,
     * nothing appended; NOT remintable, since no kraft terminal publishes
     * that holder's release: the caller re-drives at its own next act,
     * as it does ADMISSION. */
    KRAFT_SUBMIT_REFUSAL_STORE_BUSY,
    /* STORE_FAILED — the store refused for a reason no wait clears
     * (a failure code, CORRUPT, IO, NOMEM, or a nest this thread caused):
     * nothing minted, nothing appended; the caller refuses by name or,
     * with no refusal channel, fail-stops. */
    KRAFT_SUBMIT_REFUSAL_STORE_FAILED,
    /* STORE_CLOSED — no store is open behind the log
     * (KVIDX_ERROR_CLOSED): a detached handle, or a state published
     * before its log opened.  Nothing minted; the caller refuses by
     * name. */
    KRAFT_SUBMIT_REFUSAL_STORE_CLOSED,
    KRAFT_SUBMIT_REFUSAL_OTHER,
    KRAFT_SUBMIT_REFUSAL__COUNT,
} kraftSubmitRefusal;

/* THE FILE A REFUSAL NAMES, beside its class: the log (a failed read of
 * its max, a refused log Begin), or one of the embedder's data files,
 * named by an opaque index the embedder hands kraft and kraft never
 * interprets.  NONE for a refusal that names no file (a fence, a
 * transfer freeze) and for a call that was not refused. */
typedef enum kraftRefusedFile {
    KRAFT_REFUSED_FILE_NONE = 0,
    KRAFT_REFUSED_FILE_LOG,
    KRAFT_REFUSED_FILE_DATA,
} kraftRefusedFile;

typedef struct kraftRefusalOrigin {
    kraftRefusedFile file;
    uint64_t dataIndex; /* the embedder's own index of a DATA file */
} kraftRefusalOrigin;

/* WHAT A STANDALONE WRITER REPORTS when a Begin it takes is refused: the
 * store's answer and the file it was taken on.  `begun` is KVIDX_OK when
 * no Begin was refused (the slot as the arm hands it). */
typedef struct kraftWriterRefusal {
    kvidxError begun;
    kraftRefusalOrigin origin;
} kraftWriterRefusal;

/* THE STANDALONE WRITER: handed the log at `startIdx` and the term its rows
 * take, it takes the log's Begin itself, mints its rows, commits its data
 * then the log, and returns the last index it committed (`startIdx` when
 * none).  A Begin it takes that is refused is REPORTED in `refused` and
 * nothing is committed after it: the arm then refuses the call with that
 * Begin's class and file (INV-A-REFUSED-BEGIN-IS-A-REFUSAL).
 *
 * ON A STANDALONE STATE its rows are LOCAL_INDEX with no body (the writer
 * is the apply: the data each row indexes is the embedder's own, committed
 * before the row), and they are committed and applied at the arm's return
 * (kraftStandaloneCommitWriterRange, rpc.h): commit, applied and
 * materialized stand at the returned index unless an index below the
 * range is held.  On a RAFT state (the arm's fall-through for a caller
 * with no entry getter) its rows are entries like any other, committed by
 * a quorum. */
typedef uint64_t kraftStandaloneWriter(kvidxInstance *restrict ki,
                                       void *restrict customSource,
                                       uint64_t startIdx, uint64_t term,
                                       kraftWriterRefusal *refused);

/* THE STORE'S BEGIN VERDICT AS A REFUSAL CLASS, the one mapping:
 * TRANSACTION_ACTIVE is BEGIN_FOREIGN (another owner's bracket stands);
 * LOCKED is STORE_BUSY; CLOSED is STORE_CLOSED; any other non-OK code is
 * STORE_FAILED.  KVIDX_OK maps to NONE.  The same mapping names a failed
 * read the mint path made (a tail read), whose LOCKED is STORE_BUSY. */
kraftSubmitRefusal kraftSubmitRefusalOfBegin(kvidxError begun);

/* THE STORE'S INSERT ANSWER AS A REFUSAL CLASS: DUPLICATE_KEY (the index's
 * row is held) is INDEX_OCCUPIED, remintable; every other non-OK code takes
 * kraftSubmitRefusalOfBegin's store class (LOCKED is STORE_BUSY), never
 * INDEX_OCCUPIED. */
kraftSubmitRefusal kraftSubmitRefusalOfInsert(kvidxError inserted);

/* Note the refusal class from a refusal arm (thread-local + a
 * per-class tally).  Called by the arms themselves; embedders read
 * the class via kraftSubmitEx. */
void kraftSubmitRefusalNote(kraftSubmitRefusal why);

/* THE APPENDED INDEX, reported by the call that appended it.
 *
 * `out_index` (may be NULL) receives the log index this submit put the
 * entry at, and is written ONLY on a true return.  On false it is left
 * untouched, because a refusal appended nothing kraft can read: every
 * refusal arm either never minted (NOT_LEADER, TERM_ADVANCED,
 * TRANSFER_BLOCKED, REENTRANT, CODEC_UNWIRED, ADMISSION, ENCODE_FAILED)
 * or rolls `currentIndex` back to durable truth before returning
 * (STALE_MINT, INDEX_OCCUPIED, TXN_COMMIT_FAILED, the standalone
 * append-failure arm).  TXN_COMMIT_FAILED holds that only on a store
 * whose failed commit leaves nothing durable (see its class): on
 * another, the entry can reappear after a restart.  A caller may
 * therefore treat a reported index as proof that
 * THIS call put the entry in THIS node's log at exactly that position
 * — which is what makes it safe to arm a commit-await on it.
 *
 * WHY IT EXISTS.  An embedder that must not act before its entry is
 * irrevocable arms a commit-await on the range it appended.  The
 * FORWARD path already returns a range (the leader answers with one),
 * but a LEADER-LOCAL append returned only `true`, so a caller seated
 * on the leader had nothing to await against and answered its client
 * after the APPEND and before the APPLY.  The index is not new work:
 * the mint produced it and it was simply discarded.
 *
 * WHY IT IS SOUND ON THE RAFT ARM, where mint and append are two
 * steps: `kraftRpcLeaderSendRpc` does not RE-MINT a stale pre-mint, it
 * REFUSES it (rpcLeader.c, STALE_MINT / INDEX_OCCUPIED), so a true
 * return means the entry landed at exactly the pre-minted index; and
 * the read happens in the mint's own act on the state's owner. */

/* AND THE TERM THAT INDEX WAS MINTED UNDER, reported beside it and read
 * IN THE SAME ACT THAT MINTED BOTH.
 *
 * `out_term` (may be NULL) is written exactly where `out_index` is, and
 * the PAIR is what identifies this entry.  `commitIndex >= index` says
 * only that SOME entry at that index is committed; after a leadership
 * change that entry can be the NEW leader's, written over an
 * uncommitted append and committed there (Raft Figure 8).  The
 * replacing entry carries the new term, so an embedder holding
 * (index, term) can ask whether the entry at its index is still its
 * own — and an embedder holding only the index cannot ask at all.
 *
 * WHY IT IS READ HERE and not by the caller afterwards: a term read
 * after the submit returned names the term the entry was OBSERVED
 * under, not the one it was WRITTEN under, and the two differ in
 * exactly the leadership-change window the pair exists to describe.
 * Every mint on this state is one act of its owner (mint + append +
 * broadcast), so the value read there is the entry's own by
 * construction. */

/* kraftSubmit with the refusal class reported.  On true, *out_why is
 * NONE; on false it is the LAST refusal the submit path noted on
 * this thread (OTHER when an arm predates the classification). */
bool kraftSubmitEx(kraftState *state, const uint8_t *bytes, size_t len,
                   kraftSubmitRefusal *out_why, uint64_t *out_index,
                   uint64_t *out_term);

/* THE SAME SUBMIT, FENCED TO A TERM.  `expected_term` non-zero: the entry
 * is minted only while the term this leader would stamp equals it, tested
 * inside the mint act beside the one-writer-per-term re-test, so no term
 * change can fall between the test and the mint; otherwise the submit
 * refuses TERM_FENCED with nothing appended.  0 is unfenced — exactly
 * kraftSubmitEx. */
bool kraftSubmitFencedEx(kraftState *state, const uint8_t *bytes, size_t len,
                         uint64_t expected_term, kraftSubmitRefusal *out_why,
                         uint64_t *out_index, uint64_t *out_term);

/* Per-class refusal tally (STATS export). */
uint64_t kraftSubmitRefusedByClassTotal(kraftSubmitRefusal why);

/* The one spelling of a refusal class, for every line that prints one:
 * the enumerator's name without its KRAFT_SUBMIT_REFUSAL_ prefix
 * ("NOT_LEADER", "BEGIN_FOREIGN", ...); "?" outside the enum. */
const char *kraftSubmitRefusalName(kraftSubmitRefusal why);

/* HAS THIS LEADER'S OWN-TERM ENTRY APPLIED HERE?  True iff `state` leads
 * in RAFT mode and the entry at its materialized frontier
 * (`materializedIndex`, the post-completion apply frontier) carries the
 * leadership term — terms are non-decreasing along a log, so that is
 * exactly "some entry of this leader's own term, its election no-op
 * first, is applied here", and then every entry of an earlier term in
 * this leader's log is committed (it precedes a committed own-term
 * entry) and applied.  A STANDALONE state answers true: its one writer
 * appended every entry of its log and each commits at its append.
 * `out_term` (may be NULL) receives the leadership term the answer was
 * judged against (0 when the state does not lead).  ON THE OWNER: the
 * term is the owner's, and the log read takes the read lock. */
bool kraftStateLeaderOwnTermApplied(kraftState *state, uint64_t *out_term);

/* Is THIS THREAD inside `state`'s mint, in the embedder's
 * standalone-write callback?  The submit funnel asks before it mints,
 * so a nested submit refuses (REENTRANT) instead of minting at the
 * tail the outer mint is appending.  Exported so an embedder that wants to
 * decide BEFORE building a submit can ask the same question. */
bool kraftSubmitWouldReenter(const kraftState *state);

/* Is THIS THREAD inside the leader's own log transaction?
 *
 * THE CONSUMER is the embedder's durable-store holder-class probe: the
 * store NAMES the holder of every connection whose bracket it refuses,
 * and it can answer only from levels the layers above it keep.
 * Answering true means "the bracket being claimed right now is this
 * leader's own log append".  The level is raised across exactly that
 * transaction, and raised BEFORE the Begin, because the store consults
 * the probe from inside it. */
bool kraftLeaderLogAppendOnThisThread(void);

/* Is THIS THREAD inside the follower's AppendEntries log transaction?
 * The leader level's twin, for the same consumer: under one owner per
 * group one thread runs a group's leader appends, its follower appends
 * and the log door's brackets, so the thread's identity does not name
 * the role and only a positive level can.  Raised across exactly the
 * follower's bracket, BEFORE its Begin. */
bool kraftFollowerLogAppendOnThisThread(void);

/* The last refusal class noted on THIS thread.  The mint arms run on
 * the submitting thread (the state's owner), so after a false return
 * from an append funnel this IS that append's class — the in-tree
 * equivalent of what kraftSubmitEx reports to embedders. */
kraftSubmitRefusal kraftSubmitRefusalLastOnThread(void);

/* ELECTION DECISIONS — the record of which seat campaigned, who voted
 * for whom, and who won (definitions with the counters in kraft.c).
 * Rendered per node so a bundle can answer "why did B win the boot
 * election" from counters instead of reconstructing it. */
void kraftNoteElectionCampaign(void);
void kraftNoteElectionVoteGranted(void);
void kraftNoteElectionVoteReceived(void);
void kraftNoteElectionWon(void);
/* THE WON ELECTION'S DURATION, taken once: returns the microseconds from
 * this node's last departure from FOLLOWER to campaign to the promotion
 * that followed it, and clears the record, so each won election is
 * reported exactly once; 0 when nothing is owed (no promotion since the
 * last take, or a seat taken with no campaign).  An owner act. */
uint64_t kraftStateTakeElectionDurationUs(kraftState *state);
uint64_t kraftElectionCampaignsTotal(void);
uint64_t kraftElectionVotesGrantedTotal(void);
uint64_t kraftElectionVotesReceivedTotal(void);
uint64_t kraftElectionWonTotal(void);

/* ELECTION ENTRY — how a round ends without a campaign.  Informational,
 * never rails; each names a refusal that leaves the term where it is.
 *
 * vote_refused_log_not_current: this node, as a VOTER, refused a
 *   RequestVote because its own log is more up to date (§5.4.1).  It
 *   is the refusal that decides a group whose only up-to-date member is
 *   not the one campaigning, and the requester's term is already
 *   adopted by the time it is counted.
 * candidacy_reprobed: a CANDIDATE whose round timed out stood down to
 *   the pre-vote probe at the term it holds instead of burning another
 *   (kraftRpcRequestPreVote).  One per failed candidacy; the probes
 *   that follow start from PRE_CANDIDATE and are not counted here.
 * conversion_declined: a probe a majority granted was NOT converted,
 *   because under the vote binding its premise had moved — the term,
 *   the role, or the vote binding changed between the fold's verdict
 *   and the conversion — or because the probe's vote is bound to ANOTHER
 *   candidate at this term by a grant younger than one minimum election
 *   timeout, which that candidate is owed (Figure 2)
 *   (kraftRpcRequestVoteFromProbe).
 * promotion_superseded: a real round a majority granted did NOT take the
 *   seat, because under the vote binding the candidacy had moved — a
 *   term adoption, a fold to follower, or a moved vote landed between
 *   the fold's verdict and the role flip (kraftRpcPromoteToLeader).  The
 *   transition that moved it owns the timers.
 * prevote_refused_log_not_current: the pre-vote twin of the first — this
 *   node refused a PROBE because its own log is more up to date.  No
 *   term moves on either side; a prober held at its term by this
 *   refusal is a behind voter correctly kept from standing.
 * election_refused_ineligible: an election entry (the probe's or the
 *   direct campaign's) refused because this state is not voter-eligible.
 *   Eligibility is judged HERE, at the entry the timer's fire runs, and
 *   nowhere else; each refusal re-arms the backoff at the election
 *   cadence, so a state that reads ineligible at one expiry asks again
 *   at the next, and a pure learner pays one refusal per election
 *   timeout. */
void kraftNoteVoteRefusedLogNotCurrent(void);
void kraftNotePreVoteRefusedLogNotCurrent(void);
void kraftNoteElectionCandidacyReprobed(void);
void kraftNoteElectionConversionDeclined(void);
void kraftNoteElectionPromotionSuperseded(void);
void kraftNoteElectionRefusedIneligible(void);
uint64_t kraftVoteRefusedLogNotCurrentTotal(void);
uint64_t kraftPreVoteRefusedLogNotCurrentTotal(void);
uint64_t kraftElectionCandidacyReprobedTotal(void);
uint64_t kraftElectionConversionDeclinedTotal(void);
uint64_t kraftElectionPromotionSupersededTotal(void);
uint64_t kraftElectionRefusedIneligibleTotal(void);

/* ── THE TALLY FOLD's own numbers (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER).
 *
 * folds        one per owner pass that evaluated a live round — a
 *              settled node pays a relaxed load and moves nothing.
 * posted       ballots recorded, one per vote-reply frame the owner
 *              credits (kraftElectionBallotPost), each folded in the
 *              same act.
 * folded       ballots the owner COUNTED.
 * staleDropped ballots present in a slot whose term is not the round's
 *              — the filter `rpc->term != electionTerm` used to be,
 *              now read where the decision is taken.
 * overflow    the encoding's FAIL-STOP: a term at or above
 *              KRAFT_BALLOT_TERM_MAX met a slot and the ballot was
 *              REFUSED rather than truncated.  MUST STAY ZERO. */
void kraftNoteVoteTallyFold(void);
void kraftNoteVoteBallotPosted(void);
void kraftNoteVoteBallotFolded(void);
void kraftNoteVoteBallotStaleDropped(void);
void kraftNoteVoteTallyOverflowFailstop(void);
uint64_t kraftVoteTallyFoldsTotal(void);
uint64_t kraftVoteBallotsPostedTotal(void);
uint64_t kraftVoteBallotsFoldedTotal(void);
uint64_t kraftVoteBallotsStaleDroppedTotal(void);
uint64_t kraftVoteTallyOverflowFailstopTotal(void);

/* THE FOLD — the ONE evaluator of this state's election tally, and the
 * ONE place a tally decision is taken (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER).
 *
 * Call it from the embedder's per-state tick pass, at the TOP and
 * BEFORE the election / backoff timer slots fire: a pass in which the
 * backoff is due would otherwise RESET the round before folding the
 * ballots that would have won it, losing one election round per
 * coincidence.  In a typical embedder that seat is one line in its
 * per-state tick, immediately after `kraftStateDrainNodeGraveyard`.
 *
 * The fold also runs from every ballot's record (kraftElectionBallotPost),
 * so a closing majority promotes in the reply's own act.
 *
 * Returns true when the pass did work.  NULL state is a no-op. */
bool kraftElectionOwnerPass(kraftState *state);

/* THE TALLY, as a value — the fold's count of DISTINCT voters that
 * have balloted in the current REAL election round, per configuration.
 * In the JOINT phase a voter named by both configurations is counted
 * in both; in the C_new-only phase it is counted in C_new only.
 * Diagnostics and the unit runner read these; the fold's own decisions
 * do not go through them.  0 when this state runs no election. */
uint32_t kraftElectionTallyCountOld(kraftState *state);
uint32_t kraftElectionTallyCountNew(kraftState *state);

/* A vote reply's ballot: record `node`'s ballot for this round kind,
 * then fold — one act of the state's owner.  `granterTerm` is the term
 * the granter declared; `jointStart` is `kraftRpcHasJointConsensusStart`
 * evaluated on the granter's frame, which the fold cannot re-derive; it
 * is carried as a reading and counts toward nothing. */
void kraftElectionBallotPost(kraftState *state, kraftNode *node, bool preVote,
                             kraftTerm granterTerm, bool jointStart);

/* TELL THE INVITING LEADER WE WILL NOT CAMPAIGN — the invitation's
 * return leg, sent from the TARGET.
 *
 * Called from two kinds of site.  The OWNER PASS declines after the
 * intent was posted, and reads the inviter out of the intent because it
 * has no frame.  The TRANSPORT's early refusal arms (an announced
 * participation pause, transfers disabled by config) decline BEFORE any
 * intent exists, and pass the frame's own sender and term straight in —
 * those are the clearest "this node will never campaign" cases there
 * are, and leaving them silent would keep exactly the write freeze this
 * leg removes.
 *
 * Resolves the inviter inside a membership read section and sends after
 * closing it; an inviter no longer in the membership is silently
 * skipped. */
void kraftSendTimeoutNowDeclined(kraftState *state, uint64_t inviterId,
                                 uint64_t inviterTerm,
                                 kraftTimeoutNowDeclineReason why);

/* TEST HOOK setter — arm/release the election-entry park (see
 * config.testElectionEntryParkUntilMs).  `armed` with a positive
 * `budgetMs` stamps a monotone deadline `kraftStateNowMs(state)+budgetMs`; a
 * zero budget or `armed=false` releases at once.  Same mandatory-expiry
 * discipline as the joint-END park — the park runs on the embedder's
 * tick, so an un-expiring hold would stop every group's heartbeat send
 * and every election timer for the rest of the process.  `fired`
 * installs (or, as NULL, removes) the embedder's park callback; with no
 * callback the level's semantics are DECLINE rather than park, so a
 * single-threaded embedder can arm it without blocking itself.
 * Idempotent; NULL state is a no-op. */
void kraftElectionEntryParkSet(kraftState *state, bool armed, uint64_t budgetMs,
                               void (*fired)(kraftState *state));

/* PROMOTION BARRIER ACCOUNTING.  A promotion's §5.4.2 current-term
 * no-op ends in exactly one of: appended; skipped because the log
 * tail already carried a current-term entry (legitimate only for a
 * same-term re-election — under a transfer it is the signature of a
 * client append that reached the tail before the barrier); refused
 * by the control-append funnel (per refusal class).  The three sum to
 * promotions; a shortfall is an unaccounted path.  Charged by
 * kraftRpcPromoteToLeader. */
void kraftPromoteNoopNoteAppended(void);
void kraftPromoteNoopNoteSkippedTailCurrentTerm(void);
void kraftPromoteNoopNoteRefused(kraftSubmitRefusal why);
uint64_t kraftPromoteNoopAppendedTotal(void);
uint64_t kraftPromoteNoopSkippedTailCurrentTermTotal(void);
uint64_t kraftPromoteNoopRefusedTotal(kraftSubmitRefusal why);
uint64_t kraftPromoteNoopRefusedTotalAll(void);

/* THE ELECTION NO-OP'S SECOND PRODUCER: a membership submit refused
 * TERM_UNCOMMITTED on a leader whose log tail holds no entry of its own
 * term re-appends the no-op (kraftSubmitMembershipChange,
 * INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT).  appended counts the
 * re-appends that landed; refused counts the ones the control funnel
 * refused (the next refused submit re-attempts).  INFORMATIONAL: a
 * nonzero appended is a promotion whose own no-op was refused or
 * skipped, repaired here. */
void kraftMembershipTermNoopRedrivenNote(bool appended);
uint64_t kraftMembershipTermNoopRedrivenTotal(void);
uint64_t kraftMembershipTermNoopRedriveRefusedTotal(void);

/* LEADER SEND-SIDE LIVENESS — the promise that every peer, at the tail
 * or not, hears from its leader within one heartbeat interval.  The
 * entry broadcast skips peers whose nextIndex is not at the tail, so
 * that promise is kept ONLY by the heartbeat callback (the per-node
 * entry-less frame plus the deferred catch-up drain), whose cadence is
 * therefore fixed and never pushed by entry traffic.  Definitions with
 * the counters in kraft.c.  `prev_lookup_miss` and `starved` MUST STAY
 * ZERO; `skipped_behind` is the informational numerator of the repair
 * the drain owes; `heartbeat_broadcast` is its denominator. */
void kraftNoteBroadcastSkippedBehind(void);
void kraftNoteHeartbeatPrevLookupMiss(void);
void kraftNoteHeartbeatBroadcast(void);
void kraftNoteHeartbeatStarved(void);
uint64_t kraftBroadcastSkippedBehindTotal(void);
uint64_t kraftHeartbeatPrevLookupMissTotal(void);
uint64_t kraftHeartbeatBroadcastTotal(void);
uint64_t kraftHeartbeatStarvedTotal(void);

/* LEVEL: this state leads and its F(term) leadership-acquisition
 * frontier has not latched — no entry of its own term is committed,
 * so by §5.4.2 it can commit NOTHING (no prior-term tail, no
 * membership, no reshard row) until one is.  Transiently true between
 * promotion and the no-op's commit; true for longer than the commit
 * budget names a group with a leader that cannot commit. */
bool kraftLeaderLacksCurrentTermEntry(const kraftState *state);

/* True for the mint-collision class: refused at once, nothing minted;
 * the caller re-submits after the log-transaction terminal
 * (kraftLogTxnWake.h).  kraft's own control appends make one attempt
 * each; a refused own-term no-op is re-driven by the leader's next
 * heartbeat act, a refused END by the next commit advance or the
 * embedder's tick, a refused START by its caller. */
static inline bool kraftSubmitRefusalIsRemintable(kraftSubmitRefusal w) {
    return w == KRAFT_SUBMIT_REFUSAL_STALE_MINT ||
           w == KRAFT_SUBMIT_REFUSAL_INDEX_OCCUPIED ||
           w == KRAFT_SUBMIT_REFUSAL_BEGIN_FOREIGN;
}

/* ONE WRITER PER TERM — the shared refusal tally.
 *
 * Every leader-side append path re-checks, in the mint's act and
 * immediately before an index is minted, that our term has not advanced
 * since we won leadership.  A role test a caller passed before its
 * submit reached the owner can be stale by the time the index is
 * assigned; appending then would stamp the NEW term at our local next
 * index and fork the log at the same (term, index) as the true leader's
 * entry.
 *
 * The check was previously silent, which made a permanent State Machine
 * Safety violation and a healthy cluster produce identical readings.
 * Both append paths — the CustomV2 data submit and kraftSubmit — bump
 * this counter on refusal, so the fence's activity is one number.
 *
 * Non-zero is the fence WORKING, not a fault: it counts submits refused
 * retryably during a leadership change, which the embedder re-routes to
 * the real leader.  A value that climbs in a settled cluster means
 * submits are being aimed at a node that is no longer leading.
 *
 * NOT closed by this fence: demote-and-re-elect strictly between a
 * caller's admission decision and its append.  Detecting that needs the
 * ADMISSION-time term carried down to the append, which no struct on
 * the keyed-write path currently spans. */
void kraftNoteSubmitRefusedTermAdvanced(void);
uint64_t kraftSubmitsRefusedTermAdvancedTotal(void);

/* Submits refused at the leader SEND chokepoint because this node was
 * deposed between the mint's leadership re-test and the send.  This
 * interleaving is legal; the
 * locally appended entry is stamped with the OLD leaderTerm and is
 * truncated by the live leader's next AppendEntries.  The refusal is
 * the routing class (NOT_LEADER) — never re-minted; the embedder
 * re-routes.  Non-zero under leadership churn is the fence WORKING;
 * before it existed this path was an assert that crashed the node. */
void kraftNoteSubmitRefusedDeposedMidSubmit(void);
uint64_t kraftSubmitsRefusedDeposedMidSubmitTotal(void);

/* Mints refused because a leadership transfer has frozen the log
 * frontier (Raft thesis §3.10: the prior leader stops accepting new
 * entries before it sends TimeoutNow).  The freeze opens when the
 * transfer's catch-up gate goes READY, not at Begin: catch-up runs
 * under live writes.  Counts every mint refused under the freeze —
 * client submits, custom submits, and kraft's own control entries
 * (the election and readIndex no-ops, joint-consensus START and END).
 * Without this freeze the gate is unsound under sustained load: the
 * gate snapshots targetMatch >= currentIndex, TimeoutNow fires, and
 * entries appended between the snapshot and the target's RequestVote
 * make the leader's log longer than the target's — the leader then
 * DENIES the vote on log comparison, the target sticks as candidate,
 * and every re-driven transfer repeats the race (observed as an
 * unbounded election storm: terms 80+ on a resharded group while
 * siblings sat at term 1).  Refusals are retryable and bounded by the
 * per-transfer timeout (~1s); the embedder re-submits and kraft
 * re-drives its control entries once the freeze ends. */
void kraftNoteSubmitRefusedTransferBlocked(void);
uint64_t kraftSubmitsRefusedTransferBlockedTotal(void);

/* Voluntary abdication: if this node currently believes it leads
 * `state`'s group, step down to follower (role, leader=NULL, transfer
 * cancel, heartbeat stop — the canonical step-down bookkeeping) and
 * return true; no-op false otherwise.  Unconditionally safe per Raft:
 * a leader may abdicate at any time — nothing is truncated and no
 * committed entry is lost; the group re-elects within one election
 * timeout.  THREAD CONTRACT: call ONLY on the state's owner (`ownerId`;
 * with no owner registered, the embedder's tick/loop thread) — role
 * moves from foreign threads race the RPC handlers.  Primary use: an
 * embedder whose tick was deliberately parked (consensus pause /
 * partition simulation) resumes with provably-stale leadership
 * beliefs — it has sent no heartbeats the whole park, so abdicating
 * on resume asserts a fact and converts the first post-resume write
 * from a full commit-await burn into an immediate retryable
 * not-leader bounce. */
bool kraftStepDownIfLeader(kraftState *state);

/* Log-fork detections on the follower append path.  Self-healed = a
 * same-term content fork at an UNCOMMITTED index, repaired by
 * truncate+overwrite with the leader's copy; legal Raft repair,
 * informational.  Committed-conflict = a leader frame contradicting a
 * COMMITTED position, at a different term, or at the same term over a
 * different prefix — a SAME-TERM CONTENT DIVERGENCE, seen by the log
 * chain digest (INV-A-LOG-POSITION-IS-ITS-PREFIX) at an entry, at a
 * frame's previous position at or below commit, at a CUT bound or at an
 * install's covered pair (rpcFollower.c, the one committed-conflict
 * disposition): MUST BE ZERO, because reaching it means a durability lie,
 * a same-term content divergence (two leaders of one term, which a lost
 * (term, vote) produces) or a forced quorum was observed — Leader
 * Completeness holds while every acknowledged entry persists, every
 * (term, vote) persists and every electorate is a true majority, and
 * under those premises an equal pair is an equal chain digest.  An
 * operator's FORCE QUORUM breaks the last with no fault at all; its own
 * count is the embedder's force_quorum_forced_total.  Counted once per
 * (group, member, process) — the state's committedConflictLatch —
 * whatever the disposition (a rebuild through an install floor, or a
 * HOLD), and whichever arm reached it: an entry contradicting a committed
 * one in the body, a previous position or install contradicting one by
 * its chain digest, or a frame contradicting the committed entry a CUT
 * bound states.  A latch the activation restored from its durable record
 * counts nothing: the rise was counted by the process that met it. */
void kraftNoteLogForkSelfHealed(void);
void kraftNoteLogForkCommittedConflict(void);
uint64_t kraftLogForkSelfHealedTotal(void);
uint64_t kraftLogForkCommittedConflictTotal(void);

/* SELF-AUTHORED TRUNCATIONS: a follower removing, at a live leader's
 * AppendEntries, entries THIS node itself appended while it believed it
 * led — the deposed-leader tail.  An ORDINARY COUNTER, never a rail: it
 * is legal Raft (log matching discarding an uncommitted append) and
 * every partition, pause and leadership-churn ladder produces it on
 * purpose.  It exists because it is the PRECONDITION of the
 * acked-truncated-write class, and until it was counted the only
 * surface for it was the [TRUNCATE] stderr line — so a bundle could be
 * asked "did this node lose its own tail?" only by reading text.
 *
 * AUTHORSHIP IS DECIDED HERE, and exactly: the removed entry's stored
 * term is compared with this node's `self->leaderTerm`, the term in
 * which it last won leadership (leader-side appends stamp leaderTerm,
 * never the live term — see the field's own contract).  One leader per
 * term makes the match SUFFICIENT: no other node can have authored an
 * entry carrying our leadership term.  It is not NECESSARY — a node
 * that led term 3, lost it, led term 6 and is deposed again keeps only
 * the later leaderTerm, so an uncommitted term-3 tail of its own reads
 * as foreign.  The counter therefore never over-counts and may
 * under-count across multiple leaderships of one node: it is a
 * precondition census, not an accounting identity. */
void kraftNoteLogTruncatedSelfAuthored(void);
uint64_t kraftLogTruncatedSelfAuthoredTotal(void);

/* MEMBERSHIP ROLLBACK ON LOG TRUNCATION (Ongaro §4.1's second half).
 *
 * config_transitions_rolled_back_total: applied-but-uncommitted
 * joint-consensus transitions undone because the AppendEntries that
 * carried the conflict removed their log entries.  Non-zero is NORMAL
 * under election churn — it is Raft reverting to the configuration its
 * log now orders — and its value is that the reversion is readable at
 * all.  A count that climbs while membership churns and a joint window
 * stays open is the signature of a round being re-driven repeatedly.
 *
 * joint_window_rolled_back_stale_total: the LAST LINE OF DEFENCE arm in
 * kraftRpcJointConsensusFold — a second START arrived while a
 * window was open whose own START is no longer in the log.  With the
 * truncation-site rollback in place this is unreachable BY
 * CONSTRUCTION, so a non-zero value names a log-removal path that does
 * not maintain the undo journal, at the moment it is introduced.  MUST
 * STAY ZERO. */
void kraftNoteConfigTransitionRolledBack(void);
uint64_t kraftConfigTransitionsRolledBackTotal(void);
void kraftNoteJointWindowRolledBackStale(void);
uint64_t kraftJointWindowRolledBackStaleTotal(void);

/* THE JOINT-END FAMILY (INV-JOINT-ONE-END).  For every joint round R,
 * identified by the log index s of its JOINT_CONSENSUS_START, the log
 * holds at most ONE JOINT_CONSENSUS_END whose round key is s.  These
 * ten numbers are what that invariant — and the departing leader's
 * publication rule below it — read as from outside; the embedder
 * renders them as one `joint_end` map.
 *
 * appended_total — ENDs this node appended, summed over both drivers.
 *   One per round on the leader.
 *
 * reemitted_total — the TICK driver's share of appended_total.  The
 *   tick and the commit-advance driver are ONE producer with two
 *   callers, and whichever the owner runs first appends: a
 *   nonzero value is a healthy round whose tick pass won, NOT a missed
 *   edge.  The missed-edge reading belongs to
 *   `refused_already_ended_total == 0 && reemitted_total > 0` over a
 *   round that saw no commit advance.
 *
 * refused_already_ended_total — REPORTED, not zero: a driver reached
 *   the lock after the round's END was appended and declined.  The race
 *   made visible, and the pin's oracle.
 *
 * The remaining four MUST STAY ZERO — each names a second END that was
 * APPENDED somewhere and reached an apply side, which is the defect the
 * invariant forbids:
 *   duplicate_applied_total — an END for a round whose END phase is
 *     already open (applied as a no-op that touches neither index, vec
 *     nor journal).
 *   after_finalize_total — an END above the END of a round already
 *     finalized on this node.
 *   orphaned_window_total — an END naming a START that IS in the
 *     durable log with no END above it, while this node holds no open
 *     window: a window closed without its END (a rollback ran against a
 *     dropped record).  No repair exists; the arm makes the residue a
 *     reading instead of a silent no-op.
 *   widowed_total — an END naming a START that is NOT in the durable
 *     log with nothing ever compacted: the round's START was lost.
 *   malformed_total — an END whose payload is missing or is not a flex
 *     carrying one unsigned round key.
 *
 * The last three belong to the publication rule stated below, and
 * they split the members of C_new into exactly three populations:
 *   self_removed_publish_total — frames a leader whose own END commit
 *     removed it put on the wire for the members of the NEW
 *     configuration, one per member, before it stepped down.  One per
 *     addressable member per such round; zero on every round that
 *     keeps its leader, which is nearly all of them.
 *   self_removed_publish_uncontacted_total — INFORMATIONAL.  A member
 *     of the new configuration whose per-peer record names NO match
 *     point: this leader has never had an acknowledgement from it, so
 *     no anchored frame exists to send and the only frame that could
 *     be built is the `previousIndex == 0` shape whose OK acknowledges
 *     a chain nothing proved.  The ordinary producer is a round that
 *     installs a member no process answers at yet (a rename, whose
 *     C_new names an address the operator has not moved the node to),
 *     and such a member is not owed a commit it could not act on.
 *   self_removed_publish_failed_total — MUST STAY ZERO.  A member of
 *     the new configuration that HAS a match point — so an anchored
 *     frame exists — and could not be addressed anyway, which leaves
 *     that member holding the round appended and uncommitted with no
 *     producer of the commit left alive. */
void kraftNoteJointEndAppended(bool byTickDriver);
void kraftNoteJointEndRefusedAlreadyEnded(void);
void kraftNoteJointEndDuplicateApplied(void);
void kraftNoteJointEndAfterFinalize(void);
void kraftNoteJointEndOrphanedWindow(void);
void kraftNoteJointEndWidowed(void);
void kraftNoteJointEndMalformed(void);
uint64_t kraftJointEndAppendedTotal(void);
uint64_t kraftJointEndReemittedTotal(void);
uint64_t kraftJointEndRefusedAlreadyEndedTotal(void);
uint64_t kraftJointEndDuplicateAppliedTotal(void);
uint64_t kraftJointEndAfterFinalizeTotal(void);
uint64_t kraftJointEndOrphanedWindowTotal(void);
uint64_t kraftJointEndWidowedTotal(void);
uint64_t kraftJointEndMalformedTotal(void);

/* THE APPLIED FRONTIER'S FENCE (INV-APPLIED-FRONTIER-IS-APPLIED, at the
 * install section of rpc.c).  One tick per INSTALL_SNAPSHOT frame that
 * reached a state declaring no install authority — no
 * `internals.snapshot.install_apply` — and was refused with nothing
 * raised.  Process-wide, owned in kraft.c like the other integrity
 * counters here.  MUST STAY ZERO: a leader ships installs only for a
 * group whose members install, so a tick names a frame routed to a
 * state that cannot take it. */
void kraftNoteSnapshotInstallUnauthorised(void);
uint64_t kraftSnapshotInstallUnauthorisedTotal(void);

/* THE BOUNDED LOG'S COUNTERS (process-wide, owned in rpc.c beside the
 * functions that move them).
 *
 *   InstallShipped   — an install payload a leader's embedder produced
 *                      for a peer (its READY answer,
 * kraftLeaderInstallAnswered); a request taken and then declined is not
 * counted. InstallApplied   — a receiver completed an install: CUT bound
 *                      durable, frontiers raised, INSTALL_OK sent.
 *   InstallRefused   — a receiver lowered its installing level without
 *                      completing: a stale frame, a payload the hook
 *                      refused, a stated result that does not match the
 *                      frame, or a bound that could not be made durable.
 *   LogTruncations / LogTruncatedEntries — truncations that moved the
 *                      bound, and the entries their cuts covered (the
 *                      derived first index to the cut).
 *   LogTruncateRefused — a truncation that moved nothing for a reason
 *                      other than "already at or past the cut": the cut
 *                      above lastApplied or commit, inside an open joint
 *                      round, with no configuration nameable, no ship
 *                      hook, or the record refused.
 *   LogCutAboveFloor — MUST STAY ZERO.  A truncation asked to cut above
 *                      the store floor its caller attested: the prefix
 *                      it would drop is not yet in the store, so the cut
 *                      is refused here and counted. */
uint64_t kraftInstallShippedTotal(void);
uint64_t kraftInstallAppliedTotal(void);
uint64_t kraftInstallRefusedTotal(void);
uint64_t kraftLogTruncationsTotal(void);
uint64_t kraftLogTruncatedEntriesTotal(void);
uint64_t kraftLogTruncateRefusedTotal(void);
uint64_t kraftLogCutAboveFloorTotal(void);

/* ── INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT ───────
 *
 * A leader that commits a JOINT_CONSENSUS_END whose new configuration
 * does not name it MUST, while it is still the leader, publish that
 * commit to EVERY member of the new configuration — one entry-less
 * AppendEntries carrying a REAL (previousIndex, previousTerm) pair out
 * of this leader's own log and `leaderCommit` at or above the END's
 * index — BEFORE it steps down, stops its heartbeat timer or clears
 * `state->leader`.
 *
 * WHY IT IS OWED.  The rule already exists for the members the round
 * REMOVES (the farewell, below), and rests on one sentence: a node
 * cannot act on a round it cannot see committed, and the leader that
 * established the commit is the only source of it.  The SURVIVORS'
 * case is strictly worse than the departing members'.  A removed
 * member that never learns the round committed merely fails to retire;
 * a NEW configuration that never learns it has no leader, no commit
 * and no producer of either — its members hold the END appended and
 * uncommitted, the phase they are in makes C_new alone the deciding
 * set, and the one node that could have advanced them has retired
 * inside the very funnel that established the commit.
 *
 * WHY IT IS SAFE.  It is ONE frame per surviving member per round,
 * with no next pass (the same bound the departing member's farewell
 * carries, and the same reason both sit outside
 * INV-CATCHUP-BOUNDED-REPAIR's in-flight gate).  It changes no quorum,
 * no vote and no log: a survivor honours it through the ordinary
 * follower `leaderCommit` rule, whose two caps are proofs about the
 * LEADER's log (the §5.3-verified previous pair, the current-term log
 * tail) and are indifferent to who is or is not a member.  And it is
 * sent while IS_LEADER still holds, so it takes no path a leader's own
 * sends do not already take.
 *
 * WHO IS OWED THE FRAME.  Every member of C_new whose per-peer record
 * names a match point, and no other.  A member this leader has never
 * heard from has no anchor to stamp, and the only frame that could be
 * built for it is the `previousIndex == 0` shape the farewell's own
 * contract exists to keep off the wire — so it is counted apart
 * (`self_removed_publish_uncontacted_total`) rather than treated as a
 * failure.  That population is REAL and ordinary: a round that renames
 * a node installs a C_new member whose address no process answers at
 * until the operator moves it, and a commit it cannot act on is not
 * owed to it.
 *
 * WHAT IT READS AS.  `joint_end.self_removed_publish_total` counts the
 * frames; `..._uncontacted_total` counts the members with no anchor;
 * `..._failed_total` MUST STAY ZERO and counts the members that had an
 * anchor and could not be addressed anyway.  A round that keeps its
 * leader moves none of them. */
void kraftNoteJointEndSelfRemovedPublish(void);
void kraftNoteJointEndSelfRemovedPublishUncontacted(void);
void kraftNoteJointEndSelfRemovedPublishFailed(void);
uint64_t kraftJointEndSelfRemovedPublishTotal(void);
uint64_t kraftJointEndSelfRemovedPublishUncontactedTotal(void);
uint64_t kraftJointEndSelfRemovedPublishFailedTotal(void);

/* FOLLOWER COMMIT-ADVANCE — the only commit driver a non-leading
 * replica has, and the resolution path of every embedder await armed
 * against one.
 *
 * deferred_total: the leaderCommit rule ran with leaderCommit ahead of
 * our commitIndex and DECLINED to advance because this RPC carried no
 * proof that our log agrees with the leader's at any index (no entries,
 * no verified previous pair, tail term not the leader's).  Bounded
 * bursts around a term change are normal — the leader's next
 * entry-carrying RPC clears them.  A COUNT THAT CLIMBS WITHOUT BOUND
 * while writes are outstanding is the frozen-replica wedge:
 * commitIndex, lastApplied and every await armed on this replica are
 * stuck, and nothing else in the system says so.
 *
 * This counter has already paid for itself: reading 117 / 65 / 25 and
 * FROZEN through a full 90 s write stall is what disproved the
 * hypothesis that follower commit-advance was the binding constraint,
 * and retired the heartbeat agreement-anchor built to relieve it. */
void kraftNoteFollowerCommitAdvanceDeferred(void);
uint64_t kraftFollowerCommitAdvanceDeferredTotal(void);

/* ELECTION-STORM DAMPERS — read these two together.
 *
 * prevote_refused_leader_live_total: the §9.6 stickiness gate firing —
 * a pre-vote denied because a current-term leader was heard within the
 * minimum election timeout.  Non-zero under churn proves the gate is
 * armed and reached; ZERO under churn means it is not, and terms are
 * free to inflate.  (Its first shipped form keyed on `state->leader`
 * being non-NULL, which the term-adoption path clears — so it silently
 * disabled itself in exactly the storm it exists to damp.)  A
 * non-member's leader-live refusal is counted here and answered
 * NOT_A_MEMBER.
 *
 * stale_term_rejections_enqueued_total: §5.1 AppendEntries rejections
 * that carry OUR currentTerm back to a behind-the-times leader.  This is
 * the only channel by which a node stranded at a higher term can tell a
 * live leader to step down; the path used to send nothing at all, which
 * wedges a group permanently once two voters strand.  Expect small
 * non-zero values around churn — each one CAN resolve a divergence.  A
 * cluster holding stranded candidates with ZERO here is not
 * reconciling, and that is the wedge.
 *
 * ENQUEUED, not delivered.  This counter is stamped where the reply
 * command is chosen and handed to kraftRpcSendSingle, whose outcome
 * says only whether the embedder's transport TOOK the frame, never
 * whether it reached the peer.  Named `_sent` it read as proof
 * of transmission, and a node with a dead outbound reported tens of
 * thousands while the cluster heard nothing from it.  A rising value
 * here proves only that this node keeps DECIDING to reject; whether the
 * rejections land is a transport question, answered by the embedder's
 * delivery-stamped transport counters. */
void kraftNotePreVoteRefusedLeaderLive(void);
void kraftNoteStaleTermRejectionEnqueued(void);
uint64_t kraftPreVoteRefusedLeaderLiveTotal(void);
uint64_t kraftStaleTermRejectionsEnqueuedTotal(void);

/* Term runaway (kraftStateEvaluateTermRunaway).  Counts evaluation
 * windows in which this node held a term strictly above every peer's
 * highest declared term, led nothing, and stayed that way past the
 * derived persistence window.
 *
 * Every other election counter in this header reports the protocol
 * defending itself.  This one reports the case the protocol cannot
 * reach: §5.1 only ever raises a term, so the node holding the highest
 * term in the cluster has no mechanism that can bring it back.  Zero
 * is the only healthy reading, and a single increment says the fault
 * is BELOW consensus — read the transport's outbound-liveness counters
 * next, not kraft's. */
void kraftNoteTermRunawayDetected(void);
uint64_t kraftTermRunawayDetectedTotal(void);

/* ELECTION CONVERGENCE — the §9.6 gate's second refusal arm and the two
 * timer-liveness instruments.
 *
 * prevote_refused_self_leader_total: §9.6 refusals attributable to being
 * the LEADER.  Kept separate from prevote_refused_leader_live_total:
 * that one says "a follower still hears the leader", this one says "the
 * leader declined to endorse its own deposition".  A LEADER never
 * stamps its own contact clock, so before this arm existed it was a
 * GUARANTEED grant for any disruptive pre-vote — in a 3-voter group,
 * the whole majority a disruptor needs.  ZERO during a leadership storm
 * means that grant is still being handed out.
 *
 * election_timer_rearmed_on_grant_total: Figure 2's reset-on-granting-a-
 * vote.  Read it against vote-grant volume: the two track 1:1.  Without
 * the reset, a voter that grants at term T and times out microseconds
 * later campaigns at T+1 and strands the candidate it just endorsed.
 *
 * stepdown_timers_rearmed_total: depositions that went through the
 * single step-down funnel and therefore left this node with an ARMED
 * election timer.  Every increment is one node that would otherwise
 * have become a follower with no election slot armed and no code path
 * that would ever arm one. */
void kraftNotePreVoteRefusedSelfLeader(void);
void kraftNoteElectionTimerRearmedOnGrant(void);
void kraftNoteStepDownTimersRearmed(void);
uint64_t kraftPreVoteRefusedSelfLeaderTotal(void);
uint64_t kraftElectionTimerRearmedOnGrantTotal(void);
uint64_t kraftStepDownTimersRearmedTotal(void);

/* CHECK-QUORUM (Ongaro thesis §6.2) — the leader-side liveness level
 * that closes the deaf-but-audible leader.
 *
 * Raft's Figure 2 has no way out of an asymmetric fault: a leader that
 * can SEND but not RECEIVE keeps heartbeating, so no follower ever
 * times out and no higher term is ever raised, while the leader itself
 * commits nothing because no acknowledgement reaches it.  The wedge is
 * unbounded — it ends only when the fault heals.  The level restores
 * the missing invariant: a leader that has not heard from a majority of
 * EACH quorum set the current configuration names (self counts) within
 * one election timeout steps down through the single step-down funnel.
 *
 * check_quorum_stepdown_total is INFORMATIONAL, deliberately NOT a
 * must-stay-zero tripwire: a genuine partition increments it and that
 * increment is the mechanism working.  What it names is an ASYMMETRIC
 * fault or a partition that reached this node — a rising count on one
 * node with a flat count on its peers is the one-way-fault signature,
 * because a symmetric partition also deposes by higher term.
 *
 * check_quorum_contact_lost_ms_max is a process high-water of the
 * longest contact age observed BEYOND the window at any leader-tick
 * evaluation.  Zero on a healthy cluster; the first non-zero reading
 * separates a voter that just crossed the line from one that is gone.
 * It is recorded on every evaluation that finds a silent voter, not
 * only on the evaluations that depose, so a group that repeatedly
 * approaches the window without crossing it is still a reading.  Both
 * are safe from any thread. */
void kraftNoteCheckQuorumStepDown(void);
void kraftNoteCheckQuorumContactLostMs(uint64_t silentMs);
uint64_t kraftCheckQuorumStepDownTotal(void);
uint64_t kraftCheckQuorumContactLostMsMax(void);

/* THE WITHHELD STEP-DOWN's tally — a COUNTER, never a rail.
 *
 * Its ONLY producer is the hooks-only level at
 * config.testCheckQuorumHoldUntilMs, so on a build that seats no level
 * handler it has no producer at all and a must-stay-zero reading of it
 * would assert nothing.  What it IS is the held schedule's own
 * evidence: a non-zero reading says this node reached the
 * majority-lost verdict and did not act on it, which is the premise a
 * stale-leader fixture would otherwise have to infer from the ABSENCE
 * of a step-down — a reading a cut that never took satisfies
 * vacuously.  It advances one per heartbeat while the level stands,
 * plus one per inline heartbeat pass.  Safe from any thread. */
void kraftNoteCheckQuorumStepDownWithheld(void);
uint64_t kraftCheckQuorumStepDownWithheldTotal(void);

/* The single step-down funnel (role + transfer marker + BOTH timers),
 * defined in rpc.c beside the §5.1 adoption sites it serves.  Timers
 * move only where code moves them: a step-down that changes the role
 * and leaves the timers behind produces a follower that can neither
 * campaign nor time out. */
void kraftStepDownToFollower(kraftState *state);

/* LEADERSHIP TRANSFER outcomes — two states that were invisible, and
 * both load-bearing.
 *
 * transfer_expired_total: a transfer abandoned at its deadline with the
 * catch-up gate never met.  The expiry is silent by construction (it
 * cancels itself), so before this counter a transfer that never
 * happened and one that completed read identically from outside.  Read
 * it BESIDE kraft_submits_refused_transfer_blocked_total: expiries with
 * a large refusal count means the write freeze was spent on a transfer
 * that failed anyway — which is exactly the state that was measured
 * (1 / 75 / 155 refusals against 133 write attempts) before the freeze
 * was narrowed to the READY window.
 *
 * transfer_rebegin_redriven_total: a Begin naming the target already
 * being driven, which now refreshes the deadline and re-drives instead
 * of refusing ALREADY_IN_PROGRESS.  Non-zero means callers doing what
 * the failure terminal tells them ("Re-run PROMOTE") are being helped
 * rather than bounced for the rest of the deadline window. */
void kraftNoteTransferExpired(void);
void kraftNoteTransferRebeginRedriven(void);
uint64_t kraftTransferExpiredTotal(void);
uint64_t kraftTransferRebeginRedrivenTotal(void);

/* transfer_cancelled_at_ready_total: a transfer retired while READY —
 * TimeoutNow had been sent and something cancelled before the deadline.
 * Overwhelmingly that something is the step-down caused by the target
 * WINNING, but any step-down cancels, so the counter is named for the
 * FACT observed rather than the succession inferred.
 *
 * Read it against expired_total to separate completion from
 * abandonment: expiries are transfers whose catch-up gate never closed;
 * cancels-at-READY are transfers that got as far as forcing an election.
 * A build once read expired == 0 on every node beside 442 honored
 * TimeoutNows and could not tell why — nothing was expiring because
 * everything was being cancelled by depositions a heartbeat-cadence
 * re-send arm was manufacturing.  This counter makes that visible. */
void kraftNoteTransferCancelledAtReady(void);
uint64_t kraftTransferCancelledAtReadyTotal(void);

/* transfer_target_detached_total: an episode retired because the node
 * id it named is no longer in this state's configuration.
 *
 * INFORMATIONAL, deliberately not a rail: an operator force-quorum
 * eviction of a node an autonomous sweep had just aimed at is a LEGAL
 * sequence — two correct decisions taken by two actors that do not know
 * about each other — and that sequence is the one this terminal was
 * reported on.
 *
 * WHAT IT MUST BE READ BESIDE is kraft_transfer_expired_total: before
 * the terminal existed every one of these was counted there, and "the
 * target did not catch up" is the wrong thing to say about a target
 * that left the cluster. */
void kraftNoteTransferTargetDetached(void);
uint64_t kraftTransferTargetDetachedTotal(void);

/* RPC REPLY/RESPONSE TOTALITY.
 *
 * One defect class, ten instruments: a reply or response arm that
 * EXISTS in the protocol but is dropped, ignored, or absorbed in the
 * implementation.  Every arm below used to return silently, so the
 * resulting stall read exactly like an idle cluster — the same shape
 * as the §5.1 stale-term rejection that was dropped for years with a
 * "shouldn't happen during current testing" comment on it and wedged a
 * quorum permanently.
 *
 * rpc_encode_failed_total: the embedder's protocol.encodeRpc refused a
 * frame.  MUST BE ZERO.  Non-zero means an RPC — possibly a
 * protocol-mandatory reply — never reached the wire.  (The three send
 * paths used to ignore this result entirely and hand the UNINITIALISED
 * buffer/length straight to sendRpc and freeRpc.)
 *
 * rpc_reply_suppressed_total: kraftRpcReplyError reached a status class
 * with no protocol reply to send (INVALID_SELF_ROLE, or an unmapped
 * status).  MUST BE ZERO: every status a receiver raises should have a
 * wire reply.  Each increment names the status in stderr.
 *
 * higher_term_adopted_on_forward_total: §5.1 ("If RPC request or
 * response contains term T > currentTerm ... convert to follower")
 * firing on the FORWARD channels — TimeoutNow, forwarded ReadIndex and
 * forwarded proposals, request and response alike.  Those five commands
 * early-return before the dispatcher's adoption block, so a deposed
 * node could ride a stale term indefinitely across them.  Small
 * non-zero around churn is the rule WORKING.
 *
 * timeout_now_honored_total / timeout_now_refused_total (§3.10): read
 * as a pair per transfer.  Honored counts a target that campaigned
 * (follower, or a pre-candidate that abandoned its §9.6 probe — a
 * pre-vote CANNOT succeed against the live leader that is transferring,
 * so an unhandled TimeoutNow there froze the old leader's writes for a
 * whole transfer deadline).  Refused counts every arm that declined:
 * an announced pause, transfers disabled on the receiver (config
 * asymmetry — the sender still freezes), an invitation at a term below
 * the receiver's (superseded), an invitation whose judgement the
 * receiver's log is behind, a campaign that could not start, an
 * already-campaigning candidate (benign), or a LEADER receiving one
 * (anomalous; each is printed loudly).  A transfer that times out with
 * ZERO of both on the target means the RPC never arrived at all.
 *
 * timeout_now_declined_behind_total: of the refusals, the invitations
 * whose last-entry pair (the inviter's, stamped at the send) was ahead
 * of the receiver's own last entry under the vote rule — the receiver
 * lost entries the inviter's gate credited (a restart) or acknowledged
 * entries it never held.  INFORMATIONAL: each was declined STRUCTURAL,
 * so the inviter lifted its freeze at once.
 *
 * install_snapshot_unhandled_total: an InstallSnapshot frame reached
 * the kraft dispatcher with NO assembled, verified payload behind it
 * (the snapshot manager is not holding a checksum-proven install), or
 * while this state was not a follower at the frame's term.  The
 * embedder assembles a frame's chunks into the manager before it hands
 * the frame to kraftRpcProcess, so non-zero means a frame bypassed that
 * assembly; nothing is raised and nothing is answered, and the leader
 * re-ships when the peer's answer to a later frame names the install
 * lost.
 *
 * forward_resp_unroutable_total: a forwarded ReadIndex / proposal
 * response could not be addressed — the requester was not resolvable as
 * a node (unknown source, or it left the configuration during the
 * confirmation window).  The requester falls back on its own budget, so
 * this is a latency defect rather than a safety one, but it is
 * otherwise invisible: the readIndex drain counts such a round as
 * "replied" even though nothing left this node.
 *
 * follower_append_refused_silent_total: an AppendEntries refused with
 * NO reply because the follower could not even open its log (entry
 * codec unwired mid tier-transition, or the log transaction owned by a
 * foreign writer).  Safe — Raft treats a lost reply as a lost message
 * and the leader retransmits — but a count that climbs without bound is
 * a replica that is never going to ack.  A frame that brings no entry asks
 * an answered log for no transaction (kraftState.logChain, `answered`), so
 * a log that refuses is counted from the first entry it refuses, and by
 * every frame after it until a Begin is granted.
 *
 * ack_rejected_not_same_chain_total: an AppendEntries OK whose reported
 * (matchIndex, matchTerm) is not present in OUR log, so it was
 * discarded rather than counted toward quorum.  Correct — by Log
 * Matching an unverifiable ack must not advance commit math — but
 * unbounded growth means a follower is stuck on a foreign chain and the
 * catchup machinery is not repairing it.
 *
 * stale_term_rejections_received_total: the RECEIVE twin of
 * stale_term_rejections_enqueued_total.  A rejection enqueued on one
 * node must show up as received on another; enqueued climbing with
 * received frozen at zero cluster-wide means the term-bearing rejection
 * is being lost in transit, which is the same permanent wedge as never
 * sending it.  Because the enqueued side cannot witness delivery, THIS
 * counter read on the peers is the only proof the frames land.
 *
 * ack_rejected_stale_term_total: INFORMATIONAL.  A reply to this leader
 * — an AppendEntries OK or refusal, a refused install's answer, an
 * INSTALL_OK — discarded by the one term exit every leader reply arm
 * takes (rpcLeader.c, leaderReplyTermIsCurrent_) because its term is
 * below the leader's: it answers a frame of an earlier stint, and acting
 * on it could feed the commit walk a match no majority of this term
 * proved, or walk, retire or floor a record the stint's seed re-based.
 * Expected non-zero after any re-election: the replies in flight across
 * the election land here.
 *
 * peer_record_out_of_range_total: MUST STAY ZERO.  A leader's per-peer
 * record obeys `matchIndex <= currentIndex` and `nextIndex <=
 * currentIndex + 1` FOR THIS STATE — those numbers can only ever have
 * been written by replies to this state's own sends.  A record outside
 * that bound therefore NAMES A RECORD WRITTEN BY A DIFFERENT STATE: an
 * embedder running one raft per shard that hands the same `kraftNode`
 * object to two states will, on any frame the second state cannot
 * attribute to one of its own objects, write the second state's
 * indexes into the first state's record — and the first then believes
 * the peer already holds entries it never wrote, so it ships that peer
 * nothing for the life of the leadership.  The term guard cannot see
 * it: both states run the same term.  Counted here and CLAMPED to the
 * reply's own facts, so any future aliasing heals on the next reply
 * instead of standing forever.  Non-zero is an embedder demux defect,
 * not a kraft one. */
const char *kraftRpcCmdName(uint64_t cmd);
void kraftNoteRpcEncodeFailed(void);
void kraftNoteRpcReplySuppressed(void);
void kraftNoteHigherTermAdoptedOnForward(void);
void kraftNoteTimeoutNowHonored(void);
void kraftNoteTimeoutNowRefused(void);
void kraftNoteTimeoutNowDeclinedBehind(void);
/* THE INVITATION LEDGER.  DROPPED counts TimeoutNow invitations a STRUCTURAL
 * refusal ended, which is the state a transferring leader cannot tell
 * from silence and which MUST STAY ZERO on a healthy cluster — a
 * learner should never have been chosen as a transfer target. */
void kraftNoteCampaignIntentDropped(void);
/* THE DECLINE LEDGER, read from the leader's side — see the counters'
 * own note beside their definitions.  STRUCTURAL ended an episode
 * early; IGNORED failed one of the handler's three guards and is
 * expected rather than alarming. */
void kraftNoteTransferDeclineStructural(void);
void kraftNoteTransferDeclineIgnored(void);
uint64_t kraftTransferDeclineStructuralTotal(void);
uint64_t kraftTransferDeclineIgnoredTotal(void);
uint64_t kraftCampaignIntentDroppedTotal(void);
void kraftNoteInstallSnapshotUnhandled(void);
void kraftNoteForwardRespUnroutable(void);
/* READ-INDEX ROUND-IDENTITY accounting (process-wide, node-level).
 *
 * The per-state kraftReadIndex counters are the library's own
 * per-group view; these totals are what an embedder running one raft
 * per shard renders node-wide without walking every group.
 *
 *   RoundLookupMiss          — a readiness / release / forward-drain
 *     lookup found no slot for an id.  INFORMATIONAL: the timeout
 *     sweep or the role-transition retirement may legitimately have
 *     retired the round first.  With exact-id matching it is the ONLY
 *     way a round can vanish from under its own consumer.
 *   ConfirmCertificateReused — the retired index-keyed lookup would
 *     have answered READY for a round whose OWN slot is unconfirmed:
 *     the direct measurement of a round admitted on another round's
 *     certificate.  MUST STAY ZERO under exact-id matching.
 *   RoundsRetiredTermChange  — rounds removed by the leadership-stint
 *     retirement whose armTerm is NOT the state's current term: the
 *     state left the view they armed under, so a newer term is already
 *     known here.  INFORMATIONAL, and expected non-zero under
 *     election churn.
 *   RoundsRetiredSameTermDeparture — rounds removed by the same
 *     retirement whose armTerm IS the state's current term: this state
 *     left LEADERSHIP without the term moving (a leadership transfer
 *     handed the stint away, or the state removed itself from the
 *     membership).  Split from the arm above because the two name
 *     different departures and only this one can climb on a cluster
 *     whose term is stable — a permanent zero here across transfers
 *     means the retirement is not reaching every departure funnel.
 *     INFORMATIONAL: a retirement serves nothing, it only frees a slot
 *     that could no longer admit anything.
 *   RoundsConfirmedFresh     — rounds that reached a majority of
 *     POST-ARM echoes.  Counted PER ROUND.
 *   RoundsExpiredUnconfirmed — rounds dropped by the timeout sweep
 *     without ever confirming. */
void kraftNoteReadIndexRoundLookupMiss(void);
void kraftNoteReadIndexConfirmCertificateReused(void);
void kraftNoteReadIndexRoundRetiredTermChange(void);
void kraftNoteReadIndexRoundRetiredSameTermDeparture(void);
void kraftNoteReadIndexRoundConfirmedFresh(void);
void kraftNoteReadIndexRoundExpiredUnconfirmed(void);
/* A BATCH OF ROUNDS STAMPED: one per broadcast that gave at least one
 * round its baseline — a confirming broadcast (kraftReadIndexConfirmArmed)
 * or a heartbeat.  Every armed round is stamped by exactly one counted
 * broadcast, so rounds per count is the batch size. */
void kraftNoteReadIndexRoundConfirmInline(void);
/* CHECK-QUORUM's evaluation count (every heartbeat).  Which thread ran
 * it is the owner entry check's reading (kraft.h, `ownerId`). */
void kraftNoteCheckQuorumEvaluated(void);
void kraftNoteFollowerAppendRefusedSilent(void);
void kraftNoteAckRejectedNotSameChain(void);
void kraftNoteAckRejectedStaleTerm(void);
void kraftNotePeerRecordOutOfRange(void);
void kraftNoteStaleTermRejectionReceived(void);

/* ── THE TRUNCATED-FOLLOWER REPAIR RAILS ─────────────────────────────
 *
 * `matchIndex` is monotone only while a follower never LOSES a durable
 * entry.  A power loss on a lying fsync breaks that premise: the peer
 * comes back with a log tail SHORTER than the record the leader holds
 * for it, and a leader that keeps its term across that restart never
 * re-runs the one path that re-initialises the record (promotion).
 * These four name every step of the repair that closes it.
 *
 *   MismatchNextIndexWalkback — MUST MOVE whenever a non-stale
 *     IDX_TERM_MISMATCH is processed.  The arm used to compute the
 *     retry position and discard it; a MISMATCH that changes no record
 *     is the defect itself, so this counter moving is the positive
 *     proof the probe is walking.
 *
 *   MatchIndexRetreatedOnMismatch — INFORMATIONAL, expected non-zero
 *     only after a follower lost durable entries.  Names the truncation
 *     class explicitly instead of leaving it as a frozen `match_index`.
 *
 *   CatchupEmptyBatchRefused — INFORMATIONAL.  A catch-up pass that
 *     encoded ZERO entries sends NOTHING.  An entry-less AppendEntries
 *     carries `previousIndex == 0`, which every follower accepts
 *     unconditionally, so the frame is a false acknowledgement the
 *     leader minted for itself; the periodic heartbeat is the correct
 *     carrier for "still your leader".
 *
 *   AckPrevZeroBelowRecord — INFORMATIONAL, and deliberately NOT a
 *     rail.  An AE-OK's `previousIndex` is the match point the follower
 *     CONFIRMED — for a heartbeat, this leader's OWN sent prevIdx
 *     echoed back — so a zero names a frame that asserted no prefix,
 *     not a follower that lost its log.  A truncated follower answers
 *     IDX_TERM_MISMATCH and never OK; and because the walk-back lowers
 *     `nextIndex` and `matchIndex` TOGETHER, the record is already 0 at
 *     the instant any prev=0 frame is sent.  What this counts is
 *     therefore the IN-FLIGHT OK — a heartbeat answered while the
 *     record was 0, landing after a later ack advanced it, which every
 *     churning group produces (measured non-zero on a healthy 5-node
 *     drain) — plus the follower's own defensive `(0, 0)` fallbacks,
 *     which report a storage anomaly on the FOLLOWER.  The echo stamp
 *     is NOT withheld for it: confirmation is a statement about CONTACT
 *     at this term.  A sound rail for the follower-anomaly class alone
 *     would need per-peer memory of the last prev=0 send stamp — a
 *     different rail for a different class, not added on speculation. */
void kraftNoteMismatchNextIndexWalkback(void);
void kraftNoteMatchIndexRetreatedOnMismatch(void);
void kraftNoteCatchupEmptyBatchRefused(void);
void kraftNoteAckPrevZeroBelowRecord(void);
/* THE OBSERVED-RESTART RESET.  Counted once per
 * per-peer record this node actually re-initialised because the
 * transport saw that peer's incarnation change.  INFORMATIONAL, and
 * READ BESIDE `cluster.kraft_transport.peer_incarnation_changes_total`:
 * the two must track, because an incarnation change with no record
 * reset is a restart the consensus layer slept through. */
void kraftNotePeerRecordResetOnRestart(void);

/* ── THE BOUNDED-REPAIR RAILS (INV-CATCHUP-BOUNDED-REPAIR) ───────────
 *
 * The repair drive's own cost discipline, and the two silent decisions
 * that made its absence unreadable.
 *
 *   CatchupDeclinedInFlight — INFORMATIONAL, and EXPECTED LARGE on any
 *     leader whose peers are behind under load: it is the suppression
 *     WORKING.  One per drive that met an outstanding batch for that
 *     peer and shipped nothing.  Read beside the peer's
 *     append_send_total: the two used to climb together, one send per
 *     drive, which is what a repair that re-ships an unacked prefix
 *     once per pass looks like from the wire.
 *
 *   CatchupInFlightBudgetExpired — MUST STAY ZERO OVER A WINDOW IN
 *     WHICH NOTHING WITHHELD A REPLY OR LOST A FRAME, and nothing wider.
 *     A shipped install is retired by its own answer (INSTALL_OK, or the
 *     one refusal answer every refused install sends), and a re-hosting
 *     peer's install await by its seat's next floor.  It counts two
 *     classes, each on its own line: the PEER await's no-seat exits,
 *     whose one-frame time bound exists because no frame ends that wait
 *     (`in-flight backstop fired`); and an ARMED install whose loss was
 *     named by its own link — the peer answered a frame sent after the
 *     install's last chunk while the install's own answer never came
 *     (`install lost on its link`; no clock judges an install).  A
 *     catch-up BATCH has no clock and is never counted here: its loss is
 *     retired by the peer's answer to the next frame sent after it,
 *     uncounted, as the batch's own answer is.  So movement names a peer
 *     whose install frames or replies are not arriving — a dead leg, a
 *     dropped or evicted frame, a frame reordered across a stream
 *     switch — or a re-host that ended with no seat to answer.  Nonzero
 *     here with `kraft_transport` healthy is a follower-side stall or a
 *     receiver-side drop, not a network one.
 *
 *     THE QUALIFIER IS LOAD-BEARING, and it is why the embedder that
 *     renders this counter may decline to declare it a rail: a
 *     partition machine, a withheld-reply level or a killed follower
 *     is a schedule in which the expiry is the DESIGNED outcome, and a
 *     flat MUST-STAY-ZERO over a whole process reads every one of them
 *     as a product red.  An embedder may render it as a COUNTER for
 *     exactly that reason, with its pins holding the zero over the
 *     phase in which nothing was withheld.
 *
 *   CatchupResetToBeginning — MUST STAY ZERO on a gapless log.  The
 *     builder reaches it when neither the body nor the snapshot bound
 *     names an entry below an index above the log's derived start
 *     (`lastIncludedIndex + 1`), which on a hole-free log can only be a
 *     READ ERROR folded into "absent" (INV-LOG-READ-ERROR-IS-NEVER-
 *     ABSENCE).  A peer BELOW the start is never reset: it is installed.
 *     The consequence is a re-ship from the log's start that repairs
 *     nothing — the follower's ack cannot advance a record standing
 *     above the batch's end — and until this rail existed it left no
 *     trace in STATS or stderr at all.
 *
 *   AckIgnoredStale — INFORMATIONAL.  A current-term, same-chain AE-OK
 *     that moved neither the match nor the record: its position is at or
 *     below the match and below the record, and it carries no withhold
 *     flag.  Two cases: a heartbeat restating a known match point, and a
 *     duplicate or late answer of a pipelined frame (the record rides
 *     the sends, so most answers of a stream name a position below it).
 *     Every idle peer books one per heartbeat; it is the missing half of
 *     the send/ack ratio and reads beside `append_send_total` /
 *     `append_ack_total`.
 *
 *   MismatchIgnoredStale — INFORMATIONAL.  A current-term IDX_TERM_MISMATCH
 *     that walked nothing because the record already states it: a refusal
 *     echoing a stamp below an outstanding batch's (it answers a frame
 *     sent before the batch), or a refusal naming a position at or above
 *     the record (kraftLeaderMismatchWalkOf declines to raise it).  It
 *     exists to make the WALKBACK rail's zero readable: without it, "no
 *     mismatch arrived" and "every mismatch was judged already stated"
 *     are the same reading. */
void kraftNoteCatchupDeclinedInFlight(void);
void kraftNoteCatchupInFlightBudgetExpired(void);
void kraftNoteCatchupResetToBeginning(void);
void kraftNoteAckIgnoredStale(void);
void kraftNoteMismatchIgnoredStale(void);
uint64_t kraftCatchupDeclinedInFlightTotal(void);
uint64_t kraftCatchupInFlightBudgetExpiredTotal(void);
uint64_t kraftCatchupResetToBeginningTotal(void);
uint64_t kraftAckIgnoredStaleTotal(void);
uint64_t kraftMismatchIgnoredStaleTotal(void);

/* ── THE CATCH-UP ENCODE'S OWN SIZE ──────────────────────────────────
 *
 * Bytes this process has put on the wire as catch-up batches, summed
 * over every (state, peer).  INFORMATIONAL, and it exists for ONE
 * consumer: a serial loop that ships a catch-up batch from inside a
 * bounded step needs to tell "this step was HELD" from "this step
 * legitimately encoded a batch", and the batch's admission threshold
 * (`KRAFT_CATCHUP_MAX_BYTES_PER_BATCH`, rpcLeader.h) bounds the encode
 * at a size a serial step's own cadence bound cannot contain.  Read as
 * a DELTA across such a step, it turns an unattributable over-budget
 * span into a measured one that names its cargo.
 *
 * A PROCESS TOTAL and not a per-state one, for the reason its
 * neighbours above are: the consumer brackets ONE call at a time on the
 * thread that owns the leader send path, so the delta it reads across
 * that bracket is that call's, and a per-state form would publish a
 * second place for the same fact to be wrong.  It is bumped at the ONE
 * site a catch-up frame reaches the wire, with the encoded length the
 * builder actually produced — never with the cap, which is a threshold
 * the last entry of a batch is admitted BELOW and may exceed. */
void kraftNoteCatchupBytesShipped(uint64_t bytes);
uint64_t kraftCatchupBytesShippedTotal(void);

/* ── THE DEPARTING MEMBER'S FAREWELL ─────────────────────────────────
 *
 * A joint round's END removes a member; the swap that installs C_new
 * narrows this leader's AppendEntries fan-out in the same step, so from
 * that instant the ordinary paths — the broadcast, the heartbeat, the
 * catch-up drain — address the departing peer no more.  ONE frame is
 * left, sent from the END's commit transition immediately before the
 * GOAWAY, and its whole cargo is `leaderCommit`: the departing member's
 * OWN commit of the END is what runs its retirement (the OLD<-NEW swap,
 * notify_self_removed, the timer stops).
 *
 *   FarewellUnsent — MUST STAY ZERO.  The transition addressed a
 *     departing peer and this leader could put NO commit-carrying frame
 *     on the wire for it, so that member can only learn the END from an
 *     embedder-level backstop.  It counts what this leader DECIDED, not
 *     what the peer received: a frame handed to the transport for a peer
 *     that is dead, partitioned or paused is SENT, and the leg's own
 *     drop is invisible here — which is why killing the departing peer
 *     does not move this rail and why no fault ladder in the tree does.
 *     Its only producers are leader-local and each is its own integrity
 *     condition: a caller that is not the leader, and a peer whose
 *     record names index 0 with the catch-up having shipped nothing
 *     (the builder rewrites a zero-match batch to start at the log's
 *     derived start, `lastIncludedIndex + 1`, so
 *     on a non-empty log that pair means the builder refused for a
 *     reason of its own — an unwired entry codec, a broken log-order
 *     invariant, a failed entry copy).  A log read that ERRORS and folds
 *     into "absent" can reach it too; that class has its own rail,
 *     `kraft_catchup_reset_to_beginning_total`, and the same
 *     MUST-STAY-ZERO reading.
 *
 * TWO POPULATIONS SEND THIS FRAME, and the second one is the mirror of
 * the first: when the member the round removes IS THE LEADER, the same
 * transition addresses every member of the NEW configuration with the
 * identical frame, because those members are the ones who now have to
 * run the cluster and the resigning leader is the only source of the
 * commit that seats them
 * (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT, above).
 * A refusal on that arm moves THIS rail and
 * `joint_end.self_removed_publish_failed_total` beside it, so the two
 * populations stay separable while the integrity condition stays one
 * number. */
void kraftNoteFarewellUnsent(void);
uint64_t kraftFarewellUnsentTotal(void);

uint64_t kraftRpcEncodeFailedTotal(void);
uint64_t kraftRpcReplySuppressedTotal(void);
uint64_t kraftHigherTermAdoptedOnForwardTotal(void);
uint64_t kraftTimeoutNowHonoredTotal(void);
uint64_t kraftTimeoutNowRefusedTotal(void);
uint64_t kraftTimeoutNowDeclinedBehindTotal(void);

/* THE ANNOUNCED-PAUSE WITHHOLDS — the three facts a stood-down node
 * refuses, all read from `state->config.participation` and all
 * ANSWERED on the wire rather than dropped.
 *
 *   vote_refused — a RequestVote or a PreVote met a PAUSED voter and
 *     was REJECTED.  Declining is unconditionally Raft-safe: it can
 *     never elect a WRONG leader, only decline to elect this one.
 *     Replying rather than falling silent keeps the candidate's timers
 *     honest and this node's CONTACT level fresh.
 *
 *   timeout_now_refused — a leadership transfer aimed at a PAUSED
 *     target.  Honouring it would install the very leader the pause
 *     exists to remove.
 *
 *   matchindex_withheld — an entry-carrying AppendEntries reached a
 *     PAUSED follower and was NOT appended, so the OK reply reports a
 *     non-advancing matchIndex.  The reply still fires, so the leader's
 *     per-peer lastContact stays fresh and check-quorum keeps it
 *     seated; only the commit-quorum arithmetic stalls.  This is what
 *     makes a paused node's log lag benign — it never claims durability
 *     it declined to take — and what makes a paused MAJORITY genuinely
 *     unable to commit, since countLoggedRemotely folds matchIndex and
 *     nothing else, so a frozen matchIndex is ARITHMETICALLY excluded
 *     from every majority with no "is it paused" test on the leader.
 *
 * All three INFORMATIONAL: nonzero is the level working. */
void kraftNoteParticipationPausedVoteRefused(void);
void kraftNoteParticipationPausedTimeoutNowRefused(void);
void kraftNoteParticipationPausedMatchIndexWithheld(void);
/* A candidacy already in flight when the level armed reached its
 * majority: the promotion is REFUSED and the node steps down, so a
 * paused node never leads through the pause window. */
void kraftNoteParticipationPausedPromotionRefused(void);
uint64_t kraftParticipationPausedVoteRefusedTotal(void);
uint64_t kraftParticipationPausedTimeoutNowRefusedTotal(void);
uint64_t kraftParticipationPausedMatchIndexWithheldTotal(void);
uint64_t kraftParticipationPausedPromotionRefusedTotal(void);

uint64_t kraftInstallSnapshotUnhandledTotal(void);
uint64_t kraftForwardRespUnroutableTotal(void);
uint64_t kraftReadIndexRoundLookupMissTotal(void);
uint64_t kraftReadIndexConfirmCertificateReusedTotal(void);
uint64_t kraftReadIndexRoundsRetiredTermChangeTotal(void);
uint64_t kraftReadIndexRoundsRetiredSameTermDepartureTotal(void);
uint64_t kraftReadIndexRoundsConfirmedFreshTotal(void);
uint64_t kraftReadIndexRoundsExpiredUnconfirmedTotal(void);
uint64_t kraftReadIndexRoundsConfirmInlineTotal(void);
uint64_t kraftCheckQuorumEvaluationsTotal(void);
uint64_t kraftFollowerAppendRefusedSilentTotal(void);
uint64_t kraftAckRejectedNotSameChainTotal(void);
uint64_t kraftAckRejectedStaleTermTotal(void);
uint64_t kraftPeerRecordOutOfRangeTotal(void);
uint64_t kraftStaleTermRejectionsReceivedTotal(void);
uint64_t kraftMismatchNextIndexWalkbackTotal(void);
uint64_t kraftMatchIndexRetreatedOnMismatchTotal(void);
uint64_t kraftCatchupEmptyBatchRefusedTotal(void);
uint64_t kraftAckPrevZeroBelowRecordTotal(void);
uint64_t kraftPeerRecordResetOnRestartTotal(void);

/* Predicate: returns true iff this node is currently the elected
 * leader for `state` (Raft mode) or always-true for STANDALONE.
 * NULL-safe (returns false on NULL state/self).
 *
 * Used by callers that want to wait-for-leader before invoking
 * kraftSubmit (which silently returns false on followers).  See
 * kraftLeaderAwait for the wait primitive. */
bool kraftStateIsLeader(const kraftState *state);

/* Outcome of one membership-change submit.
 *
 * Every refusal arm is DISTINCT and returned to the caller.  The arms
 * were previously reported only through KC_LOG, which the default
 * KRAFT_C_DEBUG setting compiles out — so a submit refused sixty times
 * in a row was indistinguishable, from outside, from one that was
 * never issued at all.  Embedders fold these into per-arm counters and
 * a diagnostic line; a caller that wants only the boolean answer
 * compares against KRAFT_MEMBERSHIP_SUBMIT_OK. */
typedef enum kraftMembershipSubmitOutcome {
    KRAFT_MEMBERSHIP_SUBMIT_OK = 0,
    /* state/self missing, or not running in KRAFT_RUN_MODE_RAFT —
     * joint consensus is not meaningful on a standalone state, which
     * IS its own quorum. */
    KRAFT_MEMBERSHIP_SUBMIT_NOT_RAFT,
    /* This node does not lead: only a leader appends config entries. */
    KRAFT_MEMBERSHIP_SUBMIT_NOT_LEADER,
    /* A joint round is already open on this state.  Raft allows ONE
     * membership change at a time, so the round in flight must finish
     * (or be re-driven) before another can begin. */
    KRAFT_MEMBERSHIP_SUBMIT_JOINT_OPEN,
    /* NULL/empty payload, or bytes that are not a valid flex. */
    KRAFT_MEMBERSHIP_SUBMIT_BAD_PAYLOAD,
    /* Preconditions held; the control-entry append refused at its one
     * attempt: a foreign bracket on the log (BEGIN_FOREIGN), the store's
     * own refusal of the Begin or the insert (STORE_BUSY, STORE_FAILED,
     * STORE_CLOSED), a mint collision, a configuration fold whose read
     * failed, or the transfer freeze; the class is
     * kraftSubmitRefusalLastOnThread, printed by kraftSubmitRefusalName. */
    KRAFT_MEMBERSHIP_SUBMIT_APPEND_FAILED,
    /* This leader has not yet committed an entry of its own term:
     * term(log[commitIndex]) != the leadership term
     * (INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT, at
     * kraftSubmitMembershipChange).  TRANSIENT by construction: the
     * leader's current-term entry commits by ordinary replication (and
     * the refusal itself re-appends the election no-op when the tail
     * holds none), so a retry after that commit is admitted. */
    KRAFT_MEMBERSHIP_SUBMIT_TERM_UNCOMMITTED,
    /* The payload's member ids differ from the published baseline's by
     * MORE THAN ONE identity (INV-KRAFT-ONE-MEMBER-PER-ROUND).  PERMANENT
     * for that payload: a round that changes two members is never
     * admitted, whoever authored it; the author reaches the same set
     * through successive single-member rounds. */
    KRAFT_MEMBERSHIP_SUBMIT_MULTI_MEMBER,
    /* A baseline row carries `nodeId == 0` (or self has no id), so the
     * identity difference cannot be computed.  Refused rather than
     * guessed: a row with no id names no member, and a difference over
     * it could hide a second change. */
    KRAFT_MEMBERSHIP_SUBMIT_UNIDENTIFIABLE_MEMBER,
    /* The proposed configuration names no VOTER: a group of learners
     * alone can elect nothing and commit nothing, so the round that
     * would make it is refused by name. */
    KRAFT_MEMBERSHIP_SUBMIT_NO_VOTER,
} kraftMembershipSubmitOutcome;

/* FEATURE MARK: this kraft judges membership rounds by identity
 * (INV-KRAFT-ONE-MEMBER-PER-ROUND) and carries config.nodeIdForEndpoint.
 * The unit runner keys its
 * shims on it, so the same test source compiles against a kraft built
 * without the judge and FAILS there — which is how those rows prove
 * they can go red. */
#define KRAFT_MEMBERSHIP_IDENTITY_JUDGE 1

/* Stable lower-case arm name ("ok", "not_raft", ...) for counter
 * suffixes and diagnostic lines.  Never NULL. */
const char *
kraftMembershipSubmitOutcomeName(kraftMembershipSubmitOutcome outcome);

/* Begin a Raft joint-consensus membership change (Raft paper §6).
 *
 * Submits a KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START log entry whose
 * payload is a flex describing the NEW cluster membership.  The
 * leader's AppendEntries processing of the entry installs nodesNew,
 * enters joint-consensus mode (both OLD and NEW quorums must agree
 * on subsequent commits), and — once the START entry commits in
 * both quorums — automatically emits a JOINT_CONSENSUS_END entry
 * that, when committed, swaps nodesNew into nodesOld and exits
 * joint consensus.
 *
 * Payload format: whole member records (kraftMemberRecord, built by
 * kraftConfigPayloadBuild): four flex elements per member — the ip
 * bytes, the port, the role and the endpoint bytes.  Length includes
 * the full flex header — pass `flexBytes(f)`.
 *
 * On apply, kraft parses the payload whole and seats every member it
 * names in one membership section, each under the id
 * `config.nodeIdForEndpoint` derives from its address; then it calls
 * the embedder's `internals.network.connectOutbound` once per record so
 * the embedder can open its transport.
 *
 * Preconditions, each mapped to its own outcome arm:
 *   - state is non-NULL and initialized     (NOT_RAFT)
 *   - state runs in KRAFT_RUN_MODE_RAFT     (NOT_RAFT)
 *   - this node is currently the Raft leader (NOT_LEADER)
 *   - not already operating under joint consensus (JOINT_OPEN)
 *   - payload pointer is non-NULL, length is non-zero, and the
 *     bytes are a valid flex (flexValidateBuffer)  (BAD_PAYLOAD)
 *   - this leader has committed an entry of its own term:
 *     term(log[commitIndex]) == the leadership term, read from
 *     `snapshot.lastIncludedTerm` when commitIndex is the snapshot
 *     boundary  (TERM_UNCOMMITTED)
 *
 * ── INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT ───────────────────────────
 *
 * A START is appended only by a leader whose commitIndex names an entry
 * of its own term.  That entry being committed commits every entry
 * below it (Raft §5.4.2), and every END this leader holds from an
 * earlier term sits below its first own-term entry — so whenever a
 * START is admitted, every earlier END in this leader's log is
 * COMMITTED.  That is the premise a follower's START arm relies on
 * when it takes a higher START as proof that its open END committed
 * (rpc.c, configUndoCompleteOpenEndPhase), and
 * the JOINT_OPEN gate alone does not supply it: the boot fold closes an
 * appended END's phase without proof of its commit, so a rebooted node
 * that wins an election reads the phase CLOSED over an uncommitted END.
 *
 * LIVENESS: when the gate refuses and this leader's log tail holds no
 * entry of its own term (the election no-op was refused or skipped),
 * the same critical section re-appends the no-op through the control
 * funnel, counted on kraftMembershipTermNoopRedrivenTotal().  It
 * appends only while the tail lacks an own-term entry, so it appends
 * at most once per term, and the no-op then commits by ordinary
 * replication wherever a majority is reachable.
 *
 * ── INV-KRAFT-ONE-MEMBER-PER-ROUND ───────────────────────────────────
 *
 * A START is appended only when its configuration differs from the
 * published baseline by AT MOST ONE member, BY IDENTITY:
 *
 *   OLD := { row.nodeId : row in the view's baseline run }, self's row
 *          read as `state->self->nodeId`;
 *   NEW := { config.nodeIdForEndpoint(e) : e in the payload }, a set,
 *          so a self endpoint named twice is one id;
 *   |OLD Δ NEW| <= 1, else MULTI_MEMBER.
 *
 * Any baseline row with id 0 refuses UNIDENTIFIABLE_MEMBER.  Evaluated
 * in the START's own act, after the JOINT_OPEN gate and BEFORE the term
 * gate (whose refusal may append), so a refused payload
 * mutates nothing.  With single-member rounds C_old and C_new share a
 * majority, which is what makes any two electorates of one round
 * intersect.  Not evaluated on a state whose embedder bound no
 * `config.nodeIdForEndpoint` (see that field).
 *
 * Returns KRAFT_MEMBERSHIP_SUBMIT_OK if the START entry was appended
 * and replication has begun; otherwise the arm that refused.
 *
 * Thread safety: an act of the state's owner (a checked entry). */
kraftMembershipSubmitOutcome
kraftSubmitMembershipChange(kraftState *state, const uint8_t *new_config_bytes,
                            size_t new_config_len);

/* The (term, command) of the log entry at `idx`, read under
 * logReadLock.  KVIDX_OK when this state's log holds the entry,
 * KVIDX_ERROR_NOT_FOUND when it holds none there (never appended,
 * truncated, or compacted below the snapshot), else the store's failure
 * class: a read that failed is never "no entry".  An embedder that holds
 * a CLAIM about an entry — "the entry at (idx, term) is committed", as
 * another log may state it — checks it against its own copy here: by Log
 * Matching, the same (idx, term) is the same entry; a failed read proves
 * nothing either way. */
[[nodiscard]] kvidxError kraftLogReadEntryTermCmd(kraftState *state,
                                                  kraftRpcUniqueIndex idx,
                                                  kraftTerm *out_term,
                                                  uint64_t *out_cmd);

/* WHICH CALLER IS DRIVING THE ONE JOINT-END PRODUCER.
 *
 * The drivers differ only in their schedule and in which counter an
 * append charges — never in the decision, which is the same one, made
 * in the same place, under the same lock.
 *
 * COMMIT_ADVANCE — the leader's own AppendEntries-OK processing, fired
 *   the moment the round's START commits.  The mainline edge.
 * TICK — a periodic maintenance pass over every state this node leads.
 *   The LEVEL backstop: a group with no further traffic produces no
 *   further commit advance, so a round whose commit-advance edge was
 *   missed (the append refused on a mint collision, the edge consumed
 *   by a role change) would otherwise have NO producer at all and its
 *   joint window would hold every further membership submit at the
 *   JOINT_OPEN arm until some unrelated write happened by. */
typedef enum kraftJointEndDriver {
    KRAFT_JOINT_END_DRIVER_COMMIT_ADVANCE = 0,
    KRAFT_JOINT_END_DRIVER_TICK,
} kraftJointEndDriver;

/* What one call to the joint-END producer decided. */
typedef enum kraftJointEndOutcome {
    /* An END for the open round was appended by this call. */
    KRAFT_JOINT_END_APPENDED = 0,
    /* Not running RAFT, or this node does not lead: only a leader
     * authors config entries. */
    KRAFT_JOINT_END_NOT_LEADER,
    /* No round is open and none has been ended on this node — the
     * steady state, and the outcome of nearly every commit advance. */
    KRAFT_JOINT_END_NO_ROUND,
    /* A probe the decision needs (the round's START, or the END range
     * above it) could not be read: the store answered a failure, never
     * "no round" and never "no END".  This attempt refuses with nothing
     * appended; the next commit advance or the next tick re-drives it. */
    KRAFT_JOINT_END_UNREAD,
    /* A round is open but its START is not committed yet.  An END is
     * authored only above a committed START. */
    KRAFT_JOINT_END_START_UNCOMMITTED,
    /* This round's END is ALREADY appended — by the other driver, or
     * durably by a previous incarnation (the log holds one above the
     * START).  The producer declines; INV-JOINT-ONE-END's whole point
     * is that this decision is made under the lock, so the decline is
     * a proof rather than a hope.  Counted
     * (joint_end.refused_already_ended_total). */
    KRAFT_JOINT_END_ALREADY_ENDED,
    /* Preconditions held; the control-entry append refused at its one
     * attempt (a foreign bracket, a mint collision, a storage refusal).
     * Already counted by the funnel's own refusal classes, so it gains
     * no row of its own.  The next commit advance or the next tick
     * re-drives it. */
    KRAFT_JOINT_END_APPEND_REFUSED,
    /* The COMMIT_ADVANCE driver met the armed joint-END decline level
     * (config.testJointEndDeclineUntilMs) and declined without deciding
     * anything.  Test-hook only, uncounted. */
    KRAFT_JOINT_END_DECLINED_BY_HOOK,
} kraftJointEndOutcome;

/* Stable lower-case arm name ("appended", "already_ended", "unread", ...) for
 * diagnostic lines.  Never NULL. */
const char *kraftJointEndOutcomeName(kraftJointEndOutcome outcome);

/* What the producer SAW, read under the same lock it decided in, so an
 * embedder's diagnostic names the round rather than re-reading fields
 * that have since moved.  Written for every outcome; a field the arm
 * could not know reads 0. */
typedef struct kraftJointEndReport {
    /* The open round's START index (APPENDED / START_UNCOMMITTED /
     * ALREADY_ENDED via the durable arm), or the round the standing END
     * phase closes (ALREADY_ENDED via the phase arm). */
    kraftRpcUniqueIndex roundStart;
    /* The END that stands: the index this call appended (APPENDED), or
     * the one already in place (ALREADY_ENDED). */
    kraftRpcUniqueIndex endIndex;
    /* This state's commitIndex as the decision read it. */
    kraftRpcUniqueIndex commitIndex;
    /* ALREADY_ENDED only: how the standing END was found.  false = the
     * in-memory END PHASE (this node applied it: the other driver got
     * there first); true = the DURABLE probe found an END above an
     * OPEN window (an END whose apply was structurally refused, or one
     * learned by replay) — nothing here knows which driver, if any,
     * authored it, so the decline line must not name one. */
    bool endFoundInLog;
    /* Has this round's decline already been reported in the log?  The
     * decline is a LEVEL — a window left open with its END already in
     * the log re-declines on every maintenance pass — so the line is
     * printed once per round and the counter carries the rate. */
    bool declineAlreadyReported;
} kraftJointEndReport;

/* THE ONE PRODUCER of a round's JOINT_CONSENSUS_END (INV-JOINT-ONE-END).
 *
 * Both drivers call THIS function, and every part of the decision — is
 * a round open, is its START committed, does the log already hold an
 * END above it — is read in the same act of the state's owner as the
 * append it gates, and every append on a leader is that owner's act.
 * That is what makes the decision a proof: the first END's append zeroes
 * jointConsensusStartIndex before the act ends, so every later
 * producer's read is false and declines with ALREADY_ENDED.  A gate read
 * in a different act from its append — which is what the commit-advance
 * producer used to have — lets a second END be
 * appended for a round the first one already closed, and a duplicate
 * END is a forged proof that the round's END committed (the "a config
 * entry above an open END phase" arm), finalizing the round on every
 * node at the SECOND END's APPEND rather than at the first's COMMIT.
 *
 * The END entry CARRIES its round key: a flex holding one unsigned, the
 * log index of the START it closes.  The apply side reads that key
 * instead of inferring the round from the phase index, which is exactly
 * the field a duplicate confuses.
 *
 * An unlocked pre-screen (RAFT, leader, a window open) runs first so
 * the tick's common case never touches the lock; it decides nothing.
 * Callers pass their own driver so an append charges the right counter
 * and the diagnostic names the producer.  `out` (may be NULL) receives
 * what the decision saw, read under the lock it was made in.  Safe to
 * call on any state and from either schedule; NULL state answers
 * NOT_LEADER. */
kraftJointEndOutcome kraftLeaderJointEndDrive(kraftState *state,
                                              kraftJointEndDriver driver,
                                              kraftJointEndReport *out);

/* Restate the log tail after an APPEND: term first, index last, both
 * release.  Its two callers are the owner's two roles declared at
 * `currentIndex` — the leader's mint, the follower AppendEntries arm. */
void kraftStateSetLogTail(kraftState *kraft, kraftRpcUniqueIndex previousIndex,
                          kraftTerm previousTerm);

/* Restate the log tail after the log was shortened (a truncation, an
 * aborted follower batch, recovery): from the published chain vector,
 * which is the chain of the committed rows; from storage while the vector
 * is unfolded.  The state's owner, or boot before the hand-over (declared
 * at `currentIndex`).  An empty body restates the bound.  False only when
 * that storage read FAILED: the tail is then left exactly as it stood,
 * never restated from a read never made, and the caller names "tail
 * unchanged". */
[[nodiscard]] bool kraftStateRefreshLogTail(kraftState *state);

/* Write the CURRENT in-memory (consensus.term, votedFor) pair to the
 * embedder's stable store via internals.persistState.saveTermVote.
 * Raft Figure 2 lists both as persistent state that must be on stable
 * storage before responding to RPCs; every internal mutation site
 * (term adoption, vote grant, candidacy term-increment + self-vote)
 * calls this BEFORE acting on the new values.
 *
 * FAIL-STOP CONTRACT: a persist that cannot reach its durable home
 * NEVER returns true unwritten.  True means the write LANDED.  False
 * means the embedder's store failed — or that no store was wired at
 * all, which is the limiting case of not reaching one and is counted
 * (kraftTermVotePersistNoHookTotal).  On false the caller MUST abort /
 * roll back the enclosing action, which kraft's own sites do: the vote
 * reply is never sent, the candidacy reverts to follower with its term
 * decremented and its backoff armed, the adopted term is not acted on.
 * A RAFT-mode state with no persistState slots is therefore NOT a
 * supported posture — it will grant no vote and win no election. */
bool kraftStatePersistTermVote(kraftState *state);

/* Term/vote persists REFUSED because the embedder wired no
 * saveTermVote slot.  MUST STAY ZERO: every count is a vote grant, a
 * term adoption or a candidacy kraft refused outright, so the visible
 * effect is a node that cannot participate — this rail names a WIRING
 * defect, not a durability incident.  (A store that EXISTS and failed
 * never comes here: that is the embedder's own false return, and it
 * reaches the same rollback sites.)  Refusing rather than proceeding
 * is what closes Raft's double-vote hole: grant T to X, restart with
 * no record below T, grant T again to Y — two leaders at one term,
 * each committing different entries at the same index, a fork the
 * follower log-matching check (terms only) can never detect.
 * Process-wide, mirroring the other library-wide tallies above; the
 * line naming the unwired slot is emitted once per process. */
uint64_t kraftTermVotePersistNoHookTotal(void);

/* Boot-time restore of the Raft persistent (currentTerm, votedFor)
 * pair via internals.persistState.loadTermVote.  Call AFTER the log-
 * tail seed (kraftStateRefreshLogTail or
 * kraftStateSetLogTail) and BEFORE any election timer arms:
 *
 *   consensus.term = max(persistedTerm, logTailTerm)
 *   votedFor       = persistedVotedFor iff persistedTerm is the
 *                    restored term, else 0
 *
 * The log-tail floor covers legacy stores with no term/vote record:
 * appending an entry at term T implies the node had adopted T, so the
 * restored term can never be below the last log entry's term.  A
 * virgin store (no record) restores term=logTailTerm, votedFor=0.
 * KVIDX_OK on success or when no persistence is wired; KVIDX_ERROR_IO
 * when the loader answered false (the store errored: the hook carries no
 * finer class), with nothing restored; KVIDX_ERROR_INVALID_ARGUMENT for a
 * state with no self.  On any refusal the boot stops: a vote this node
 * cannot read is a vote it cannot keep, and booting on votedFor 0 would
 * grant a second vote in the term it already voted in.  Called by
 * kraftStateBoot (its TERM_VOTE step); an embedder calls kraftStateBoot. */
[[nodiscard]] kvidxError kraftStateRestorePersistentTermVote(kraftState *state);

/* THE ACTIVATION'S ONE JUDGE OF THE COMMITTED-CONFLICT RECORD
 * (persistState.loadCommittedConflict / saveCommittedConflict).  Call
 * AFTER the snapshot bound, the chain fold, the log tail, the term/vote
 * restore and — on a boot — the applied and commit seeds, and BEFORE the
 * membership fold (whose GOAWAY populate reads the latch) and before the
 * state is published, so no reader and no frame meets the state with the
 * latch still NONE.  Called by kraftStateBoot (its CONFLICT step); an
 * embedder calls kraftStateBoot.
 *
 * The record (d, s, R, class) is ENDED — saveCommittedConflict with
 * divergence 0, one `[KRAFT-INTEGRITY] COMMITTED-CONFLICT RECORD ENDED`
 * line, nothing restored — on the first of five proofs that the
 * divergence is gone, each a durable fact the next activation reads again
 * if the end itself is lost:
 *   (a) the bound is a SEAT: the log was unlinked (a forget or re-host
 *       seat, which holds no store and starts with no latch);
 *   (b) the bound is a CUT past d, or at d under a term other than s: an
 *       install landed (no compaction cuts while the latch stands, so a
 *       CUT past d is only ever an install's);
 *   (c) the log holds a position at d under a term other than s (the
 *       chain vector, kraftLogReadPositionAtLocked): a later leader's write;
 *   (d) a PROVABLE record's d lies above the commit index the activation
 *       seeded: the suffix at d is no longer committed here, and a
 *       leader's frame truncates it legally.  A PROVABLE d is the least
 *       index this log does not share (the decode loop's entry arm over a
 *       prev matched by position, or the CUT bound's own arms), so no
 *       committed index of the fork lies at or below the seeded commit.
 *       A HELD record's d is not: the gate's digest arm records d = prev
 *       for a fork AT OR BELOW it, and the escalation records the
 *       escalating frame's d, so a seeded commit below a HELD d may still
 *       cover the fork — (d) never ends a HELD record.  The cost of
 *       keeping one above the seeded commit is a false HOLD the operator
 *       releases, never a served fork;
 *   (e) the log's tail term exceeds R: a later leader of the recorded
 *       lineage appended here, so the contradicting lineage did not win.
 * Otherwise the latch is SEEDED with a release store — REBUILD with d as
 * its floor for a PROVABLE record on a state with install authority, HOLD
 * for every other — the record's (d, s, class) is seeded as the one the
 * state offered (kraftState.committedConflictRecord*), and one
 * `[KRAFT-INTEGRITY] COMMITTED-CONFLICT RESTORED` line names it.  A
 * restore counts nothing on the conflict
 * rail: that count is the rise's, in the process that met it.
 *
 * Returns UNREADABLE when the load refused (a present record this node
 * cannot read, or a store error): the caller stops the activation by the
 * embedder's latched sentence and never proceeds as if no record stood.
 * ABSENT with no slot wired or no record.  The thread that builds the
 * state, before it is published. */
kraftCommittedConflictRestore
kraftStateRestorePersistentCommittedConflict(kraftState *state);

/* The one spelling of a record class and of a restore verdict, for every
 * line that prints them; "?" outside the enum. */
const char *kraftCommittedConflictClassName(kraftCommittedConflictClass klass);
const char *
kraftCommittedConflictRestoreName(kraftCommittedConflictRestore verdict);
/* The one spelling of a latch value ("none", "rebuild", "hold") and of an
 * activation byte (kraftStateCommittedConflictActivationAcquire):
 * "unjudged" for 0, else the verdict's restore name; "?" outside the
 * enums. */
const char *kraftCommittedConflictLatchName(kraftCommittedConflictLatch latch);
const char *kraftCommittedConflictActivationName(uint8_t activation);

/* The one spelling of an install request's cause
 * (kraftInstallDriveCause); "?" outside the enum. */
const char *kraftInstallDriveCauseName(kraftInstallDriveCause cause);

/* A new record stint (leaderData.stint): the next value of one
 * process-wide monotone counter, never 0.  Any thread. */
uint64_t kraftPeerStintMint(void);

/* Seed lastApplied + commitIndex from the embedder's durable state
 * machine high watermark at restart.  Raft Figure 2 classifies these
 * as volatile state, which is correct only when the state machine is
 * also volatile.  An embedder with a durable state machine (a
 * WAL-backed shard, persistent KV store, etc.) hands its proof to the
 * boot's APPLIED step (kraftStateBoot's `applied` source) so the
 * apply loop doesn't re-fire for entries already materialized into
 * the durable state — otherwise non-idempotent ops (LPUSH, SADD,
 * INCR) double-apply on restart.
 *
 * Contract:
 *   - state->lastApplied = applied_watermark (truth from embedder)
 *   - state->commitIndex = max(state->commitIndex, applied_watermark)
 *     (preserve a higher commitIndex if one is already set; an
 *     entry that's applied is necessarily also committed, so this
 *     is the Raft invariant lastApplied ≤ commitIndex preserved.)
 *
 * Idempotent.  It touches no tail field, but it precedes the boot's
 * membership fold, whose undo disposition reads the commit this raises
 * (kraftReconstructMembershipReadFromLog).  KVIDX_OK when state is NULL.
 *
 * Returns KVIDX_OK when the seed took (clamped as the contract says).  A
 * FAILED read of the log's high-water mark returns its code with
 * NOTHING seeded and nothing raised: the clamp cannot be computed, and a
 * seed left above the log would claim entries this node does not hold.
 * The boot refuses by name on it.
 *
 * Called by kraftStateBoot, which runs the restart sequence (rpc.h, THE
 * BOOT; docs/guides/embedding.md section 9, "Restart"); an embedder
 * calls kraftStateBoot. */
[[nodiscard]] kvidxError
kraftStateApplySeedFromDurable(kraftState *state,
                               kraftRpcUniqueIndex applied_watermark);

/* Seed commitIndex — and ONLY commitIndex — from an embedder's durable
 * proof that every index <= `proven_applied` took effect on THIS node.
 *
 * WHY SUCH AN INDEX IS COMMITTED HERE.  An embedder applies an entry only
 * after this node's commitIndex reached it, so an index its durable
 * state machine proves applied was at or below this node's commit when
 * it applied.  The seed restores that commit after a restart, when the
 * applied seed (kraftStateApplySeedFromDurable) stopped LOWER — at an
 * index whose effect it could not prove, below which it must not claim
 * an apply.  lastApplied stays where that seed put it, so (lastApplied,
 * commit] re-applies; the embedder's applies are idempotent, which is the
 * same premise the applied seed's "too low merely re-applies" rests on.
 *
 * WHY NO HEALTHY FOLLOWER CHANGES.  Without a durability lie, Leader
 * Completeness puts every entry this node committed in every later
 * leader's log, so no leader's frame may legally truncate any of them and
 * the raised commit changes no verdict.  With a lie, an entry at or below
 * the raised commit that a leader contradicts reaches the
 * committed-conflict disposition instead of being truncated beneath an
 * effect this node already applied — which is the reason to seed it.
 *
 * WHY THE RE-DRIVE IS THE EDGE.  Applies run only when commit advances or
 * the apply re-drive clock fires; a follower advances commit only when a
 * leader's commit exceeds its own, so a seed equal to the leader's commit
 * on an idle group would leave (lastApplied, commit] unapplied with no
 * edge to apply it — and a backlog at the apply window would withhold
 * appends with no edge to clear it.  A raise therefore arms the re-drive
 * due NOW (kraftApplyRedriveArmYield, the sole-voter deferral's own
 * resumption path): apply is level-driven from commitIndex, and the
 * state's owner drains the backlog on its first pass, no frame needed.
 *
 * Contract: CLAMPED to the local log's high-water mark exactly as the
 * applied seed clamps (a CUT bound counts; a SEAT bound does not), and an
 * EMPTY log raises nothing — a commit above every held entry claims
 * entries this node does not hold.  RAISE-ONLY: a value at or below the
 * standing commit moves nothing and arms nothing.  Never touches
 * lastApplied or materializedIndex.  Boot-only, on the thread that owns
 * the state before its hand-over: called by kraftStateBoot (its COMMIT
 * step); an embedder calls kraftStateBoot.  KVIDX_OK when state is NULL.
 *
 * Returns KVIDX_OK when the seed took or raised nothing by the contract;
 * a FAILED read of the log's high-water mark returns its code with
 * nothing seeded and nothing armed, and the boot refuses by name. */
[[nodiscard]] kvidxError
kraftStateCommitSeedFromDurable(kraftState *state,
                                kraftRpcUniqueIndex proven_applied);

/* Node Managment */
kraftNode *kraftNodeNew(kraftClient *client);
kraftNode *kraftNodeAllocateSelf(kraftClusterId clusterId, kraftNodeId nodeId);

kraftClient *kraftClientNew(kraftState *state, void *stream);
/* A client no node owns, by whoever made it (a node frees the one it owns). */
void kraftClientFree(kraftClient *client);

/* IMMEDIATE free.  Legal for a node that is NOT PUBLISHED — a failed
 * push's cleanup, where no walker can hold the pointer — and at
 * teardown, where no walker exists.  kraftStateDestruct frees every
 * record the sets still hold, so a caller frees a record here before the
 * state's destruction or not at all.  A published node on a LIVE state
 * leaves through kraftStateDeferNodeFree instead, because a walker may
 * read the removed slot for the length of the removal (the contract at
 * kraftNodeDetach states why, and the graveyard grace window is what
 * makes that read safe). */
void kraftNodeFree(kraftState *state, kraftNode *node);

/* Deferred-free variant of kraftNodeFree for the RUNTIME membership
 * shrink path: detaches `node` from the membership vecs
 * immediately (identical to kraftNodeFree's detach) but parks its memory
 * in the state's node graveyard instead of freeing it, so a concurrent
 * worker-thread walk that still holds an interior pointer never reads
 * freed bytes.  Runtime only — at teardown kraftStateDestruct frees what
 * the sets still hold.
 * The park goes through the state's `ownedArena`, whose row lock is a
 * LEAF taken by every retiring thread (see ownedState.h),
 * because this path is driven from the tick AND from the boot thread.
 *
 * RETURNS whether THIS call retired the node.  False, with nothing
 * latched, detached or parked, in two cases:
 *   - another retire path already claimed the node (it is that path's);
 *   - THE REFUSAL: a membership round is open (its joint window or its
 *     END phase) and `node` is the last VOTER of the configuration the
 *     round installs.  An open round's C_new keeps a voter until the log
 *     closes the round: with none, the END's swap would install a
 *     baseline that can elect and commit nothing, and with NEW emptied
 *     the swap is refused and the round cannot complete.  The test, the
 *     latch and the detach are one membership section.
 * WHAT ENDS A REFUSED RETIRE.  The caller re-drives it once the round is
 * closed: by its END's commit (the node is then a member of the baseline
 * and retires like any other), or by a removal of the round's entries
 * from the log.  When the members of C_new are gone for good the END can
 * never commit and C_new can elect no leader to remove it; the events
 * left are an operator's FORCED configuration (which unwinds the round)
 * or a snapshot install that covers it.  No retire of a node that is in
 * no run (a known-peers object) is ever refused. */
bool kraftStateDeferNodeFree(kraftState *state, kraftNode *node);

/* THE KNOWN-PEERS TABLE (`knownPeers` above).  Each call takes the
 * membership section for itself: the lookups take it to READ, so they
 * publish no view and move no generation; adopt and take mutate.
 * Adoption is the embedder's: a sender whose request kraft answers
 * (kraftRpcCmdSenderNeed), or the leader its directory reports; a one-way
 * frame or a reply adopts nothing. */
/* The table's node for `nodeId`, or NULL. */
kraftNode *kraftStateKnownPeerFind(kraftState *state, kraftNodeId nodeId);
/* Put a node that is in no configuration run into the table.  False if it is
 * already there, is the state's own node, or the push failed; the caller keeps
 * ownership on false. */
bool kraftStateKnownPeerAdopt(kraftState *state, kraftNode *node);
/* Remove and return the table's node for `nodeId`, or NULL. */
kraftNode *kraftStateKnownPeerTake(kraftState *state, kraftNodeId nodeId);
uint32_t kraftStateKnownPeerCount(const kraftState *state);
/* Where a resolved peer object lives.  A receive path that must treat a
 * configured member differently from a merely-known one (a reply from a
 * known peer credits no member record; a request from one is served)
 * reads the arm beside the object. */
typedef enum kraftPeerArm {
    KRAFT_PEER_ARM_NONE = 0,  /* unknown here */
    KRAFT_PEER_ARM_SELF = 1,  /* the state's own node */
    KRAFT_PEER_ARM_OLD = 2,   /* the baseline run */
    KRAFT_PEER_ARM_NEW = 3,   /* the new run of an open round */
    KRAFT_PEER_ARM_KNOWN = 4, /* the known-peers table */
} kraftPeerArm;

/* The node object for peer `nodeId`, looked up in this order: the
 * state's own node, the configuration runs (learners included), the
 * known-peers table (the three are disjoint, so the order changes no
 * answer).  NULL
 * when the peer is unknown here.  The `Arm` form also reports which
 * holder answered (`*arm` is NONE when the result is NULL). */
kraftNode *kraftStateResolvePeerArm(kraftState *state, kraftNodeId nodeId,
                                    kraftPeerArm *arm);
kraftNode *kraftStateResolvePeer(kraftState *state, kraftNodeId nodeId);

/* THE READER SIDE of INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS.
 *
 * Enter STRICTLY BEFORE the first lookup that can return a kraftNode of
 * `state`, and exit on every return path — entering after the load
 * would leave a window in which the drain samples an idle gate while
 * this reader already holds the pointer.  Both are NON-BLOCKING (one
 * atomic RMW each, plus one acquire load and at most one release store
 * on the exit that reaches zero), which is what makes them legal on the
 * embedder's transport-loop and tick thread classes, whose rule is
 * may_block = false.
 *
 * NULL-safe on both sides so a caller can bracket a state it may not
 * have resolved.
 *
 * THE COROLLARY, and it is the one this pair was misread against:
 * ENTERING THE GATE AROUND A DEREF OF A POINTER THAT WAS LOADED OUTSIDE
 * IT DISCHARGES NOTHING.  The gate protects a LOOKUP AND ITS USE, not a
 * remembered address — the drain's sample is honest and still wrong
 * when the address was stored by an earlier call stack that has already
 * exited (INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD, at the drain
 * below).  A remembered node is remembered as an id and resolved here,
 * inside the bracket, at each use. */
void kraftStateNodeReadersEnter(kraftState *state);
void kraftStateNodeReadersExit(kraftState *state);
uint32_t kraftStateNodeReadersDepth(const kraftState *state);

/* THE SCOPED FORM: enters at the declaration and exits on EVERY way out
 * of the enclosing scope — return, break, continue, goto, the opcode
 * runtime's NEXT() — through the cleanup attribute, so a walk with three
 * exits cannot leave the gate entered on one of them.  NULL-safe like
 * the pair it wraps.  Use it around the whole of a walk that holds a
 * kraftNode pointer off the owning thread (a class-A reader): entered
 * ONCE around everything, because a gate re-entered per element leaves
 * a window between elements. */
static inline void kraftStateNodeReadersExitCleanup_(kraftState **held) {
    kraftStateNodeReadersExit(*held);
}
#define KRAFT_NODE_READERS_HOLD_NAME_(line) kraftNodeReadersHold_##line
#define KRAFT_NODE_READERS_HOLD_(state, line)                                  \
    kraftState *KRAFT_NODE_READERS_HOLD_NAME_(line)                            \
        __attribute__((cleanup(kraftStateNodeReadersExitCleanup_))) =          \
            (kraftStateNodeReadersEnter((state)), (state));                    \
    (void)KRAFT_NODE_READERS_HOLD_NAME_(line)
#define KRAFT_NODE_READERS_HOLD(state)                                         \
    KRAFT_NODE_READERS_HOLD_((state), __LINE__)

/* Release every arena row whose release condition is met.  Called
 * once per tick on the kraft tick thread.
 *
 * INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS is an INSTANCE of
 * INV-OWNED-STATE-SINGLE-WRITER-GATED-READERS (ownedState.h), and the
 * conjunction below is that invariant's clause (3) with this state's
 * grace and this state's cargo: the mechanism is the substrate's, the
 * reader sets each conjunct discharges are kraft's.  A kraftNode that has
 * ever been reachable from a published structure — a membership vec,
 * state->leader — is released by ONE mechanism, and only
 * when every reader that could have held its address at park time has
 * demonstrably departed.  NO CLOCK DECIDES IT: the arena is declared
 * OWNED_RELEASE_READERS_ONLY (ownedState.h), whose predicate is the gate
 * alone, sampled by an RMW or proven by a retire epoch.  Detaching it from its
 * structure is the FAIL-FAST half and is never the lifetime half.  A node whose
 * readers have not departed is HELD, never freed, and the hold is counted.
 *
 * THE PREDICATE IS THE GATE ALONE (it was a conjunction with a 2 s
 * bounded-walk grace, C1, until every reader C1 discharged was brought
 * into the gate).  A row is released when EITHER
 *
 *   (a) an RMW sample of the gate, taken under the arena's lock (which
 *       excludes every retire, so every row present was retired before
 *       it), reads ZERO — every scope that entered before it has exited
 *       and released into it, and every later scope synchronizes with
 *       it and therefore sees the detach; OR
 *
 *   (b) an exit whose decrement took the gate to zero had first read a
 *       retire epoch at or past the row's own — the same two halves,
 *       proven through the published idle epoch instead of the sample.
 *
 * Neither arm reads a clock.  The price is the obligation C1 used to
 * absorb: EVERY reader of a published kraftNode that is not the tick
 * enters the gate BEFORE its lookup, and the lookup-outside-gate rail
 * (kraftStateNodeLookupNoteGate) is the reading that says so.
 *
 * ────────────────────────────────────────────────────────────────────
 * INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD
 *
 * WHAT THE CONJUNCTION DOES NOT COVER, and the reason it does not: C1
 * and C2 are statements about HOLDS — a bounded walk that has finished,
 * a gate that has been observed empty — and a STORED ADDRESS is not a
 * hold.  Read as an exhaustive partition of readers they invite exactly
 * one mistake, and it was made: a per-episode record keeping a
 * `kraftNode *` across parks, dereferenced inside a reader gate ENTERED
 * AT THE DEREF, which LOOKS discharged and discharges nothing.
 *
 *   A `kraftNode *` may be held only INSIDE one
 *   kraftStateNodeReadersEnter / Exit bracket, on ONE call stack.  No
 *   structure that outlives a call stack — no field of kraftState, no
 *   per-episode record, no per-peer slot — may store one.  A structure
 *   that must remember a node remembers its `kraftNodeId` and RESOLVES
 *   it, under the gate, at each use (kraftStateNodeByIdLocked); a
 *   resolve that finds nothing is a NAMED TERMINAL, never a skipped
 *   step.
 *
 * AND THE RULE REACHES COPIES, NOT ONLY STORED FIELDS.  The clause
 * above says "no structure that outlives a call stack may store one",
 * and read alone it misses the larger population: a pointer COPIED out
 * of a hold and used microseconds later, on the same call stack, after
 * the hold is gone.  That is not a stored field and it is the same
 * defect, so the corollary at the gate's declaration above is part of
 * this invariant's body rather than a note beside it:
 *
 *   A POINTER LOADED UNDER A HOLD AND USED AFTER IT IS DISCHARGED BY
 *   NOTHING THE HOLD DID.  Either the use stays INSIDE the hold, or
 *   what leaves the hold is a VALUE, or what leaves is an IDENTITY
 *   re-resolved under the hold at each use, with a named terminal on
 *   not-found.
 *
 *   The corollary's two halves are the same statement read from each
 *   end: entering a gate around a deref of an address loaded outside it
 *   discharges nothing, and carrying an address out of a hold to
 *   dereference it later discharges nothing either.  A hold is a fact
 *   about an interval, never about an address.  Two sites in this tree
 *   already state the rule IN CODE and are the shapes to copy: a
 *   notification registry that UNLINKS its entries into a private list
 *   under its own mutex before firing them outside it, and
 *   configUndoApplyStart's RE-TEST of a selection made in an earlier
 *   section (rpc.c) before acting on it.
 *
 * TWO DECLARED EXCEPTIONS, and there are no others:
 *
 *   kraftState.self — written once at construction and released only by
 *   kraftStateDestruct, after every thread that could read it is
 *   joined.  It is never a detach victim.
 *
 *   kraftState.leader — CONDITIONAL.  The field is _Atomic, is NULLed
 *   on the detach path (kraftNodeDetach) and on a departed member's
 *   release (kraftStateRetireDepartedNode), and every consumer either
 *   takes ONE kraftLeaderSnapshot INSIDE a reader hold and finishes with
 *   it there, or reads the identity through kraftLeaderIdSnapshot.  A consumer
 * that carries a snapshot across a park violates this invariant and must
 * resolve by id like everyone else.
 * ────────────────────────────────────────────────────────────────────
 *
 * Readers sited on the TICK need neither, and are named here rather
 * than left to be silently attributed to C1: this drain is the FIRST
 * statement of the embedder's per-state tick pass, on the single tick
 * thread, so kraft's own heartbeat fan-out, quorum survey and silence
 * walks are serialized with the free BY THREAD IDENTITY.
 *
 * IT SAMPLES AND NEVER WAITS.  inflightGateAwaitZeroMs on this gate is
 * forbidden here: the tick is the thread that fires elections and
 * flushes heartbeats, and parking it on a busy transport loop would be
 * a self-inflicted stall of consensus.  A row that fails C2 simply
 * survives to the next pass. */
void kraftStateDrainNodeGraveyard(kraftState *state);

/* Process-wide readings of the release mechanism, rendered by the
 * embedder under `cluster.kraft.node_release`.  Totals span the
 * singleton and every per-group state, because the mechanism is one. */
uint64_t kraftNodeReleaseDeferredTotal(void);
uint64_t kraftNodeReleaseFreedTotal(void);
/* Drain passes that declined a row because its readers were still in
 * the gate.  A COUNTER, not a rail: it moves exactly while a reader is
 * long. */
uint64_t kraftNodeReleaseReaderHeldPassesTotal(void);
uint64_t kraftNodeReleaseHeldReadersNeverLeftTotal(void);
uint64_t kraftNodeReleaseLiveRows(void);

/* THE LOOKUP-OUTSIDE-GATE RAIL — MUST STAY ZERO.  Every kraftNode lookup
 * door — kraftLeaderSnapshot, kraftStateNodeByIdLocked, the member finder
 * and the embedder's peer finders — calls kraftStateNodeLookupNoteGate
 * first; a call ON ANY THREAD, the tick included, that finds this
 * state's gate EMPTY is counted, named once on stderr and asserted.  It
 * reads the state's global depth, so another thread's hold can MASK a
 * violation (false negatives only; never a false positive).  ARMED ONLY
 * BY A SERVING PROCESS (kraftNodeReleaseLookupRailArm, called by the
 * persist init): unit hosts that drive finders on states they built on
 * their own thread are exempt by construction, not by a filter. */
void kraftNodeReleaseLookupRailArm(void);
uint64_t kraftNodeReleaseLookupOutsideGateTotal(void);

/* THE CLIENT-SHARING RAIL — MUST STAY ZERO.  A kraftClient is owned by
 * exactly the ONE node it was constructed with (kraftNodeNew); a detach
 * that finds another live node carrying the same client counts here,
 * and the release then frees only the owner's reference. */
uint64_t kraftNodeReleaseClientSharedTotal(void);

/* A second park of an already-parked node, REFUSED (the park is
 * idempotent).  Informational: a survivor force-shrunk while a joint
 * END's commit step was running reaches the departed-member release
 * already parked, and that is the legitimate producer. */
uint64_t kraftNodeReleaseDoubleParkRefusedTotal(void);

/* Live kraftNode / kraftClient objects minted by kraft's own
 * constructors and not yet released through kraftNodeFreeMemory — the
 * unit runner's leak baseline.  Embedder failure arms that zfree a
 * never-published node directly are outside it. */
uint64_t kraftNodeLiveTotal(void);
uint64_t kraftClientLiveTotal(void);

/* THE DEPARTED MEMBER'S RELEASE.  A member of C_old absent from C_new is
 * dropped from the voter vecs by the END's finalize WITHOUT a detach (the
 * vecs are cleared and swapped), so no retire ever reached it: this is
 * that retire.  Under the membership section it RE-TESTS that the node
 * is in no membership vec (a survivor is left alone), latches it, scrubs
 * `state->leader`, a standing transfer aimed at it, the undo journal and
 * its known-peers row (the detach's own scrub), and then parks it into the
 * same readers-only arena.  Returns true iff it
 * parked.  Caller: the END's commit step, inside a reader hold. */
bool kraftStateRetireDepartedNode(kraftState *state, kraftNode *node);

/* ════════════════════════════════════════════════════════════════════
 * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION
 *
 * A kraftState's MEMBERSHIP OBJECT — the two membership vecs (`nodes`
 * of each `kraftNodes` instance), the two `kraftNodes`
 * FIELDS themselves, the three joint-phase indices and the round key,
 * the view configuration epoch and `selfVoterEligible`
 * — AND THE CONFIG-UNDO JOURNAL (`configUndo`, its count, and a
 * record's own fields) is mutated ONLY inside this state's membership
 * SECTION, by EVERY mutator and by NO walker, and every mutator is the
 * state's owner (or BOOT / a seat's builder before the hand-over, or a
 * no-pool unit host's one thread).  The section is therefore never
 * contended and takes no lock: the owner's program order is the
 * exclusion, and the section is the bookkeeping that makes ONE logical
 * mutation publish ONCE.  Every off-owner reader reads an immutable,
 * value-carrying `kraftMembershipView` published as the last act of the
 * outermost section.
 *
 * THE JOURNAL USED TO BE EXCLUDED HERE — "owned by the
 * apply/commit-advance thread, with no off-thread reader" — and that
 * exclusion was false in both of its clauses and contradicted the
 * field's own contract (see `configUndo` below, and rpc.c's `TAKING A
 * RECORD OUT OF THE JOURNAL`).  kraftRpcConfigUndoForgetNode WALKS and
 * WRITES the journal, and its caller kraftNodeDetach is reached by an
 * embedder's retire — today an act of the state's owner, like the
 * apply.  The journal is a member of this object, and
 * its records' C_old pointer lists carry a lifetime rule of their own
 * (INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD, at
 * `kraftConfigUndo::priorOldNodes`) that rests on this one.  What is
 * genuinely outside the section is a record's CONSUMPTION — an END's
 * commit transition, a START's undo — which is the irrevocable half and
 * is never held across.
 *
 * IT IS AN INSTANCE of INV-OWNED-STATE-SINGLE-WRITER-GATED-READERS
 * (ownedState.h): the view lives in an `ownedCell`, INDIRECT, whose
 * declared discipline is SERIALIZED and whose injected writer predicate
 * is `kraftMembershipSectionHeldBySelf` — the depth record below.  Clause
 * (1) is that predicate (and `mutation_off_section_total` is what it
 * moves), clause (2) is the publication at the outermost End, and
 * clause (3) is the arena the displaced view retires into.
 *
 * WHAT THE SUBSTRATE DOES NOT CLOSE, AND IT IS THE PREDICATE'S OWN
 * LIMIT: the predicate is the OPENER'S TOKEN (`membershipOwner`, a
 * thread identity), so a SECOND thread — of any class — cannot pass it,
 * which is strictly stronger than a class test.  But a LEAKED BEGIN
 * defeats it.  The balance record is guarded in ONE direction only: an
 * End without a Begin is named (below), while a path that returns out of
 * a NESTED section without its End leaves `membershipDepth > 0` at the
 * outermost End, so `membershipOwner` is never cleared — and THAT
 * THREAD's `kraftMembershipSectionHeldBySelf` then answers TRUE forever
 * while it holds nothing logically, and a later write from it outside
 * any section reads as compliant.  The leaked-section detector names it
 * at a quiescent point; the repair is that every section is opened and
 * closed on one control path, which is a property of the mutation sites
 * rather than of the cell.
 *
 * WHY THE TOKEN STAYS WHEN NOTHING CONTENDS.  "Held by self" must be
 * exact on every shape a section is opened on, including a seat whose
 * builder opens sections before its hand-over, while an off-owner
 * resolver can already reach the attached seat (its `ownerId` is still
 * 0, so the owner test passes every thread).  The token compare sends
 * such a reader to the published view; a depth test would let it read
 * the builder's live fields mid-mutation.
 *
 * THE FOLD STAYS ON THE THREAD PERFORMING THE ACT.  Nothing is posted,
 * queued or deferred: the owner folds its own append (so
 * INV-JOINT-ONE-END's proof — that the append CLOSES the window in the
 * same owner act — is untouched), a follower's append, its finalize,
 * its snapshot install and its known-peer adoption; BOOT folds the
 * reconstruction.  There is therefore no unfolded window, no
 * fold-frontier gate, no ring and no fallback level.
 *
 * EVERY MEMBER OF THE OBJECT IS AN ATOMIC PUBLICATION, and that is the
 * second half of the invariant rather than an implementation detail.
 * The owner's program order serialises the WRITERS; it says nothing
 * about the off-owner READERS.  So each field a reader may touch off
 * the owner is declared `_Atomic` — the two container
 * pointers `nodesOld.nodes` / `nodesNew.nodes`, the three joint-phase
 * indices, the round key, the configuration epoch pair and
 * `selfVoterEligible` — which makes every existing read through the
 * `NODES_*` macros and the `kraftOperatingUnderJointConsensus*` macros
 * a sequentially-consistent load with NO SITE EDITED and no second
 * spelling to keep in step.  A plain field here is not "probably fine":
 * ThreadSanitizer reported the container pointers directly, and a C11 race is a
 * licence for the compiler and the hardware to reorder, not merely a chance of
 * a stale value.
 *
 * ATOMIC FIELDS ARE NOT A SUBSTITUTE FOR THE VIEW, and the split is
 * exact.  An atomic field makes ONE datum's read well-defined.  It does
 * NOT make two of them a coherent pair — the END arm writes
 * `startIndex = 0; endIndex = idx;` and a reader of both atomics can
 * still land between them — and it does not make a container's CONTENTS
 * stable for the length of a walk.  So:
 *
 *   A reader whose question is about the SET (how many voters, is this
 *   id a member, what is the phase, which epoch) reads the
 *   published `kraftMembershipView`, which answers from ONE instant.
 *
 *   A reader whose question is about a LIVE NODE (matchIndex,
 *   nextIndex, lastContact, the ballot word, the client to send on)
 *   cannot be served by a value view at all, and reads the container —
 *   now atomically — inside the node-release reader gate, tolerating
 *   element-level motion exactly as vec.h's contract describes.
 *
 * NESTING.  The mutation sites call each other, so Begin/End is
 * a DEPTH-COUNTED section: a nested Begin on the owning thread joins
 * the outer one, and the view is published exactly ONCE per LOGICAL
 * mutation, at the outermost End.
 *
 * UNCONSTRUCTED STATES DECLINE.  A kraftState that never reached
 * `kraftStateConstruct` has no section: Begin/End are then no-ops and no
 * rail moves, so kraft's own single-threaded runners are unaffected.
 * ════════════════════════════════════════════════════════════════════ */
void kraftMembershipMutateBegin(kraftState *state);
void kraftMembershipMutateEnd(kraftState *state);

/* THE SECTION, TAKEN TO READ.  For a question the published view cannot
 * answer — the config-undo journal is not in the view, and the learner
 * rule's candidacy check must read the flag and its inputs at ONE
 * instant — the state's owner opens the same section a mutator opens,
 * and gets the same nesting (a thread already inside this state's
 * section joins it).  A read section MUTATES NOTHING and PUBLISHES
 * NOTHING BY ITSELF: when no mutator ran inside it, the outermost
 * ReadEnd clears the opener's token without building a view, without
 * minting a generation and without moving `mutations_total`, and it
 * runs no learner-rule re-derivation, because a read changed no input.
 * A MUTATOR NESTED INSIDE IT (kraftMembershipMutateBegin on the same
 * thread) joins it and marks it dirty, and the outermost ReadEnd then
 * publishes ONCE, exactly as a mutate section's outermost End would:
 * an act that reads, decides and only sometimes mutates opens ONE read
 * section and publishes only on the arm that mutated.  Never held across a
 * callback or a send.  An unconstructed state declines, exactly as Begin/End
 * do. */
void kraftMembershipReadBegin(kraftState *state);
void kraftMembershipReadEnd(kraftState *state);

/* ── THE CANDIDATE-CONFIGURATION VISITOR ──────────────────────────────
 *
 * Ongaro §4.1, as kraft implements it: a configuration takes effect at
 * APPEND, and when its entry is removed from the log the state reverts
 * to the configuration that entry overwrote.  So the configurations
 * this state can still have in effect, after any sequence of
 * truncations of its JOURNALED suffix, are exactly
 *
 *   (a) the published view's runs, and
 *   (b) for each config-undo record with `idx > aboveIdx`, the
 *       configuration a truncation at that record's index restores.
 *
 * NOT ENUMERATED, AND `*out_complete` SAYS SO: a removal that takes a
 * configuration row the journal does not hold — a whole entry (genesis,
 * forced), or an END completed without its commit in the log (the boot
 * fold's tail, the self-removed fold) — re-derives the configuration
 * from the surviving log (kraftRpcConfigRefoldReadFrom).  While such a
 * row stands above the committed frontier, `*out_complete` is false.
 *
 * (b) is computed the way kraft itself would revert: a truncation at
 * index i takes EVERY record at or above i, in DESCENDING index order
 * (configUndoTakeTailForRollback_), so the configuration restored by a
 * truncation at record r is the state after undoing records count-1 ..
 * r.  The visitor simulates exactly configUndoApplyStart (NEW cleared,
 * the window closed) and configUndoApplyEnd (the indices restored: a
 * journaled END names the open phase, whose runs still stand) over
 * value copies, touching nothing.  The run shape is
 * kraftQuorumViewSets' own: JOINT with a populated NEW is two runs,
 * the C_new-only phase is NEW, anything else is OLD.
 *
 * THE LISTS ARE POST-SCRUB.  A member the detach funnel scrubbed out of
 * a journaled record (kraftRpcConfigUndoForgetNode, reached from
 * kraftNodeDetach) is absent from the run the visitor reports, which is
 * the run kraft itself would revert to and count majorities over, and
 * its id is reported in that record's `scrubbedIds`.
 *
 * `*out_complete` IS TRUE ONLY WHEN EVERY CONFIGURATION A REMOVAL CAN
 * STILL RESTORE IS ENUMERATED, for removals above `aboveIdx`.  Two
 * conditions, both required:
 *   - no push ever failed (`configUndoPushFailed` is zero; that count is
 *     never lowered, so one failure makes this false for the state's
 *     life);
 *   - the newest transition the journal does not hold
 *     (`*out_lastCommittedTransition`) is at or below the committed
 *     frontier, max(commitIndex, the snapshot bound's index).  Every
 *     removal is above both, so a transition at or below the frontier is
 *     never taken back, and every configuration row above it then has a
 *     record, whose rollback this visitor simulates.
 * It is CONSERVATIVE, never permissive: a fresh genesis reads false until
 * its entry commits, and a START above a completed END reads false until
 * the local commit reaches that END.  WHAT MAKES IT TRUE AGAIN: the local
 * commit reaching the transition; a removal whose re-fold lands at or
 * below the frontier; a bound raised to it.  A member no leader
 * replicates to may read false until its group is retired.
 *
 * `*out_lastCommittedTransition` (nullable) is the index of the newest
 * configuration transition the journal does NOT hold: the first
 * record's `priorViewEpoch.index` when the journal is non-empty, and the
 * view epoch's index when it is empty — which, after a completion
 * without a commit in the log, is the completed END's, an entry the log
 * has not proved committed (and `*out_complete` is then false).  Read in
 * the same section as the candidates, so the two readings are of one
 * instant.
 *
 * EVERYTHING IS CAPTURED UNDER ONE READ SECTION AND VISITED AFTER IT IS
 * CLOSED: a section is never held across a callback, so the visitor
 * sees values from one instant and runs outside the section.  It is
 * called once per configuration, the view first,
 * then the records in DESCENDING index order.  Returns false (visiting
 * nothing, `*out_complete` false) on a NULL state, an unconstructed
 * state, or a failed capture allocation. */
typedef struct kraftCandidateConfig {
    bool isView;                    /* (a) when true; (b) when false */
    kraftRpcUniqueIndex recordIdx;  /* the record's log index; 0 for (a) */
    kraftConfigUndoKind recordKind; /* meaningful only when !isView */
    uint32_t runCount;              /* 1, or 2 for a joint window */
    const uint64_t *runIds[2];      /* node ids, self included as self's */
    uint32_t runLen[2];
    const uint64_t *scrubbedIds; /* ids the scrub removed from the record */
    uint32_t scrubbedCount;
} kraftCandidateConfig;

typedef void (*kraftCandidateConfigVisitor)(const kraftCandidateConfig *cfg,
                                            void *ctx);

bool kraftMembershipCandidateConfigsVisit(
    kraftState *state, kraftRpcUniqueIndex aboveIdx,
    kraftCandidateConfigVisitor visit, void *ctx, bool *out_complete,
    kraftRpcUniqueIndex *out_lastCommittedTransition);

/* The journal's completeness count (`configUndoPushFailed`), on the owner. */
uint64_t kraftStateConfigUndoPushFailed(const kraftState *state);

/* TEST SEAM (`config.testConfigUndoPushRefuseNext`): take the next
 * `count` journal pushes down the growth-failure arm.  Runner-only. */
void kraftConfigUndoPushRefuseNextSet(kraftState *state, uint32_t count);

/* Is THIS thread the opener of `state`'s membership section?  One
 * relaxed atomic load of the opener's token and a compare, so it is
 * affordable at the top of every mutation helper — which is where it is
 * called, as `kraftMembershipAssertInSection`. */
bool kraftMembershipSectionHeldBySelf(const kraftState *state);

/* THE OFF-SECTION DETECTOR.  Called at the top of every membership
 * mutation helper: if this thread has not opened the section, the
 * mutation is counted on `mutation_off_section_total` and named once on
 * stderr.  It does NOT open the section and does not refuse the
 * mutation — a mutation site added without the section is a CODE defect
 * whose repair is the section, and silently opening one here would hide
 * the very thing the rail exists to name. */
void kraftMembershipAssertInSection(const kraftState *state, const char *site);
/* The leaked-section detector (kraft.c): call at a thread's quiescent
 * point; counts and names a section still owned by the caller. */
void kraftMembershipSectionLeakCheck(const kraftState *state, const char *site);

/* THE WALKER'S ONE ACQUIRE LOAD.  Returns this state's published view,
 * or NULL before the first critical section has completed.
 *
 * THE CALLER MUST BE INSIDE `kraftStateNodeReadersEnter/Exit` FOR THIS
 * STATE, and that requirement is the whole reason the node release's
 * C1-AND-C2 conjunction transfers to views legitimately rather than by
 * assertion: a retired view is released under C1 AND C2, and C2 is a
 * statement about the gate.  Entering costs two non-blocking atomic
 * RMWs, so no walker ever blocks and every thread class may do it.
 *
 * The returned object is immutable for as long as the reader holds the
 * gate; it is never written again after publication. */
const kraftMembershipView *kraftMembershipSnapshot(kraftState *state);

/* ════════════════════════════════════════════════════════════════════
 * THE GROUP SNAPSHOT — the owner publishes, any thread acquires.
 *
 * kraftGroupSnapshotPublish — THE OWNER'S ACT, between its acts: at the
 *   end of every owner act (a turn of entries, a state's share of the
 *   owner's service), and wherever else the owner publishes before it reports
 *   an edge (an embedder that wakes readers of a leadership change
 *   publishes the record that states it first).
 *   Takes the scalar half in the owner's program order (the bound under
 *   `logReadLock`, the leader through the readers gate — both before the
 *   section, since the membership section is a leaf), then — inside a
 *   membership section — publishes the WHOLE record (membership half
 *   from the live vecs, each member's peer row and silence, scalar half
 *   `owned`) through the one cell, ONLY when a carried column moved: the
 *   scalar half compared field by field with the last take, every
 *   member's peer row and silence with the rows the last owner
 *   publication recorded.  True with nothing published when nothing
 *   moved (the record already states this act).  REFUSED — false, nothing
 *   published, the arm named on a stamped `[KRAFT-OWNER]` line and
 *   counted (kraftGroupSnapshotPublishRefusedTotal) — on an
 *   unconstructed state (`unconstructed`), with no owner registered
 *   (`no_owner`: a tuple taken where several threads write the fields is
 *   not one instant, so it is never published as owned), off the owner
 *   (`off_owner`, also counted on kraftOffOwnerEntryTotal), or from
 *   inside a membership section on this thread (`inside_section`).
 *
 * kraftGroupSnapshotAcquire — ANY THREAD.  Enters the readers gate,
 *   takes ONE acquire load of the record, copies its scalar half into
 *   `*out` by value (and the record's membership generation into
 *   `*outGeneration`, when non-NULL), leaves.  False — `*out` zeroed —
 *   when no record is published or its scalar half is not `owned`.  A
 *   reader that needs the scalars AND the members together opens
 *   KRAFT_MEMBERSHIP_HOLD and reads `hold.view->group` beside
 *   `hold.view->members`: one record, one load.
 *
 * WHY THIS IS SOUND.  One writer per state needs no lock: every field of
 * the scalar half is written on the owner, so the owner's reads of them
 * are its own program order.  The record is immutable once published and
 * is published by one release exchange (ownedCellPublish) and read by
 * one acquire load, so a reader holds a tuple that existed at one
 * instant on the owner and cannot see it torn — not across a leader
 * change, not across a membership change.  A reader that needs a newer
 * value waits one owner act. */
bool kraftGroupSnapshotPublish(kraftState *state);
bool kraftGroupSnapshotAcquire(kraftState *state, kraftGroupSnapshot *out,
                               uint64_t *outGeneration);
/* kraftStateLeaderKnownPublished — ANY THREAD.  "Does this group have a
 * leader", as the PUBLISHED record states it: the snapshot's
 * `leaderKnown`, one acquire load through the readers gate.  The plain
 * `kraftHasLeader` reads the live pointer and is exact only on the
 * state's owner; an off-owner reader that asked it read a value with no
 * publication order against anything else it then read.  A state that
 * owns no published record (standalone, a unit host, a state before its
 * owner's first pass) answers through the live pointer, which is the
 * only reading such a state has. */
bool kraftStateLeaderKnownPublished(kraftState *state);
uint64_t kraftGroupSnapshotPublishedTotal(void);
uint64_t kraftGroupSnapshotPublishRefusedTotal(void);

/* ════════════════════════════════════════════════════════════════════
 * THE WALKER'S HOLD — the gate, the snapshot and the release as ONE
 * declaration, so a reader cannot express half of the discipline.
 *
 * `kraftMembershipSnapshot`'s contract has two halves a caller can get
 * wrong independently: enter the reader scope BEFORE the load, and
 * leave it on EVERY path out.  A hand-written Enter/Exit pair satisfies
 * both only for as long as no later edit adds a return between them —
 * precisely the class `__attribute__((cleanup))` exists to remove, and
 * which this codebase already mandates for locks.
 *
 * USE:
 *      KRAFT_MEMBERSHIP_HOLD(hold, state);
 *      const kraftMembershipView *const view = hold.view;
 *      if (!view) { return ...; }
 *      for (size_t i = 0; i < kraftMembershipHoldRows(&hold); i++) { ... }
 *
 * `hold.view` is NULL when the state is NULL, unconstructed, or has not
 * completed its first critical section.  Every caller tests it, and an
 * empty membership is a VALID state rather than an error.
 *
 * WHAT THE CLOSE ADDS.  `kraftMembershipSnapshot` counts staleness at
 * the instant of the LOAD.  The close counts it again at the instant of
 * the LAST READ — a view that was current when it was taken and has
 * been superseded since, which is the reading that says how far a
 * walk's answer can travel relative to the mutation rate.  Both arms
 * land on the same INFORMATIONAL total
 * (`walker_saw_stale_view_total`): a walker one configuration behind is
 * a correct, self-consistent answer about a moment, so this is a
 * reading and never a rail. */
typedef struct kraftMembershipHold {
    kraftState *state;
    const kraftMembershipView *view;
} kraftMembershipHold;

void kraftMembershipHoldOpen(kraftMembershipHold *hold, kraftState *state);
void kraftMembershipHoldClose(kraftMembershipHold *hold);

#define KRAFT_MEMBERSHIP_HOLD(name, stateExpr)                                 \
    kraftMembershipHold name                                                   \
        __attribute__((cleanup(kraftMembershipHoldClose))) = {0};              \
    kraftMembershipHoldOpen(&(name), (stateExpr))

/* Row count of a held view — `oldCount` rows then `newCount` rows, the
 * layout `kraftMembershipView` declares.  Zero for a NULL view, so a
 * walk needs no separate NULL arm of its own. */
static inline size_t kraftMembershipHoldRows(const kraftMembershipHold *hold) {
    if (!hold || !hold->view) {
        return 0;
    }

    return (size_t)hold->view->oldCount + (size_t)hold->view->newCount;
}

/* THE LIVE NODE BEHIND A ROW, resolved UNDER THE HOLD.  Rows are values
 * (the docblock on `kraftMembershipMember` says why), so a fold that
 * needs a per-node live quantity — a matchIndex, a contact stamp, an
 * echoed send stamp — asks here, by the row's node id, against the
 * live sets.  The hold is what makes the answer safe to dereference:
 * it is the arena's reader scope, and no node is released while a
 * reader is inside it (INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS).
 * NULL for a row whose node has left the live sets since the view was
 * built — every fold counts that as "not" — and for a NULL hold or
 * row.  Nothing escapes: the pointer is not stored in the row, and a
 * caller that carried it past the hold would be the class the value
 * design exists to forbid. */
struct kraftNode *kraftMembershipRowNode(const kraftMembershipHold *hold,
                                         const kraftMembershipMember *row);
/* The view's row for `nodeId` in run `run` (self's row is matched by
 * `isSelf` when `selfId` is self's id), or NULL.  A value read off a
 * held view; nothing escapes. */
const kraftMembershipMember *
kraftMembershipViewRowForId(const kraftMembershipView *view, kraftMemberRun run,
                            uint64_t nodeId, uint64_t selfId);
/* The learner-row count of the last published view, one relaxed load
 * (kraftState::viewLearnerCount). */
static inline uint32_t kraftStateViewLearnerCountRelaxed(const kraftState *s) {
    return s ? atomic_load_explicit(&s->viewLearnerCount, memory_order_relaxed)
             : 0u;
}
/* ════════════════════════════════════════════════════════════════════ */

/* THIS STATE'S MEMBERSHIP GENERATION — the number minted inside the
 * membership section and stamped into every view, ONE acquire load.
 *
 * It is the observable for "has this state's membership CHANGED", and
 * it is strictly better than any function of the sets for that purpose:
 * it is monotone, so a fold over several states is monotone; and it
 * moves for changes a COUNT cannot see (a one-in-one-out shrink leaves
 * both cardinalities where they were).  Zero before the state's first
 * critical section completes, and for a NULL or unconstructed state —
 * all three of which mean "nothing has been published here yet". */
uint64_t kraftMembershipGeneration(const kraftState *state);

/* IS A JOINT ROUND OPEN ON THIS STATE — the phase pair as ONE READ, for
 * every caller that is not the mutating thread.
 *
 * `kraftOperatingUnderJointConsensusAny` is two loads of two plain
 * fields, and the END arm writes them in the order `startIndex = 0;
 * endIndex = idx;` — so a reader that observes the first store and not
 * the second answers FALSE while an END phase is open.  That is not an
 * exotic memory model: it is permitted on TSO and trivially by the
 * compiler.  Both indices are written inside ONE membership critical
 * section and published together, so one acquire load of the view is one
 * coherent observation of the pair.
 *
 * Inside the section it answers from the LIVE fields, because there the
 * caller is the writer and the view is one mutation behind by
 * construction.  Before the state's first section has completed it also
 * answers from the live fields, which are then the only fact there is.
 *
 * The macro form stays for the mutators and for kraft's own
 * single-threaded runners; every OFF-THREAD caller uses this. */
bool kraftStateJointOpenPublished(kraftState *state);

/* Process-wide readings of the membership critical section, rendered by
 * the embedder under `cluster.kraft.membership`.  Totals span the
 * singleton and every per-group state, because the mechanism is one. */
uint64_t kraftMembershipMutationsTotal(void);
uint64_t kraftMembershipViewPublishedTotal(void);
uint64_t kraftMembershipWalkerSawStaleViewTotal(void);
uint64_t kraftMembershipMutationOffSectionTotal(void);
uint64_t kraftMembershipSectionLeakedTotal(void); /* RAIL: MUST STAY ZERO */

/* Term-runaway tripwire.  Call once per tick, per group, from any
 * role — a runaway is by definition a CANDIDATE, so a leader-only or
 * heartbeat-driven hook would never see the node that needs it.
 *
 * Pure observation: it reads self's term and every peer's highest
 * declared term, reports the divergence when it persists past a
 * derived window, and changes no consensus state.  It deliberately
 * does NOT step the node down — a node cannot safely lower its own
 * term, and demoting on a peer-reported number would let any peer
 * that lies about its term depose us.  See the block comment above
 * the definition for the full argument and the threshold derivation. */
void kraftStateEvaluateTermRunaway(kraftState *state);

/* THE HOLD REPORT's horizon: a retired node whose readers are still in
 * the gate this long after its retire is REPORTED — named once on stderr
 * and counted on `held_readers_never_left_total` — and it is still HELD,
 * never freed.  A report, not a decision: no release reads it.
 *
 * DERIVED PER STATE from the election maximum, never chosen: the one
 * reader that can legitimately be long is the inbound-frame handler,
 * whose own stall tripwire fires at ONE election timeout, so a reader
 * still in the gate after KRAFT_NODE_RELEASE_REPORT_HORIZON_ELECTIONS of
 * them is inside a handler that will not return.  The FLOOR is the value
 * the retired grace x multiple produced (5 x 2 s) and is the horizon a
 * state reads before its embedder has configured an election window; a
 * process-wide ceiling for a hold budget (a test hook that has no state
 * to ask) is the floor, which is at or below every state's horizon.
 * kraftNodeReleaseReportHorizonUs(state) is the one derivation.
 *
 * KRAFT_NODE_RELEASE_REPORT_THRESHOLD_FLOOR_US IS A REPORT THRESHOLD and
 * nothing else: the least age at which a held row is REPORTED (never
 * released), documented rather than derived because it is the one value
 * that must hold before any election window is configured.  It is also
 * the ceiling every process-wide reader-scope hold (the test hooks that
 * park a reader) is clamped below, since it is at or below every state's
 * derived horizon. */
#define KRAFT_NODE_RELEASE_REPORT_HORIZON_ELECTIONS ((uint64_t)5)
#define KRAFT_NODE_RELEASE_REPORT_THRESHOLD_FLOOR_US ((uint64_t)10000000)
uint64_t kraftNodeReleaseReportHorizonUs(const kraftState *state);

/* THE SEAT FUNNEL.  Pushes `node` into `nodes` (unique) and writes its
 * role for that run; the ONE way a member enters a run with a role,
 * called inside the membership section.  Returns false only when the
 * push itself failed (the node is then in neither the run nor the
 * role). */
bool kraftNodeSeat(kraftNodes *nodes, kraftNode *node, kraftMemberRole role);
/* The seat from a configuration entry's record: the role, and the
 * endpoint when the record states one (an empty endpoint leaves the
 * node's as it was, so a later entry that omits it does not erase it). */
bool kraftNodeSeatRecord(kraftNodes *nodes, kraftNode *node,
                         const kraftMemberRecord *record);
/* The VOTER seat that also verifies the node and zeroes its ballots.
 * Returns the seat's result: false when the push failed (asserted; the
 * node is then in no run and its status is unwritten).  A caller that
 * only seeds a set it just built may ignore it. */
bool kraftNodeForceVerify(kraftNodes *nodes, kraftNode *node);
/* The node's role in run `run` — meaningful only while it is in it. */
static inline kraftMemberRole kraftNodeRoleIn(const kraftNode *node,
                                              kraftMemberRun run) {
    return node->role[run];
}
static inline bool kraftNodeIsVoterIn(const kraftNode *node,
                                      kraftMemberRun run) {
    return node->role[run] == KRAFT_MEMBER_VOTER;
}

/* Peer-liveness oracle (per-node lastContact, stamped by
 * kraftRpcProcess on every received RPC with the frame's intake instant —
 * see kraft.c docblock).
 * kraftNodeSilenceMs: ms from the last contact with nodeId to the intake
 * clock (kraftStateIntakeMs), so a frame of that peer still waiting in
 * the embedder's queue is no silence (0 for self, UINT64_MAX for
 * unknown/never-heard-from). */
uint64_t kraftNodeSilenceMs(kraftState *state, uint64_t nodeId);

/* LEADER_HEARD: this node leads `state`, or it heard the group's
 * current-term leader within the pre-vote refusal window (the minimum
 * election timeout, §9.6), the contact's age read on the intake clock
 * (kraftStateIntakeMs).  THE SAME FUNCTION the pre-vote refusal arm
 * reads, so an embedder that trusts the leader exactly while this node
 * would refuse a pre-vote can never disagree with the election.
 * `outAgeMs` (optional) receives the contact age: 0 when leading,
 * UINT64_MAX when no current-term leader was ever heard. */
bool kraftStateLeaderHeard(kraftState *state, uint64_t *outAgeMs);

/* TEST HOOK setter — stamp this state's leader contact as heard `ageMs`
 * ago on the state's clock, the datum kraftStateLeaderHeard and the
 * pre-vote refusal read.  An age that reaches the clock's now stores 0,
 * "never heard", so a fixture on a young virtual clock cannot write a
 * stamp ahead of now (which would read as age 0).  It moves no role, no
 * leader pointer and no term.  Inert in production as the check-quorum
 * hold is: nothing but a fixture calls it.  NULL state is a no-op. */
void kraftStateLeaderContactStampForTest(kraftState *state, uint64_t ageMs);

/* THE ONE WALK from a node id to this state's live kraftNode — the
 * resolve every structure that remembers a node by IDENTITY performs at
 * each use (INV-KRAFT-NODE-POINTER-NEVER-OUTLIVES-ITS-HOLD, at
 * kraftStateDrainNodeGraveyard).  It searches this state's live voter
 * containers, NODES_OLD then NODES_NEW, for `nodeId`.
 *
 * CALLER'S OBLIGATION, and it is the whole of the contract: the
 * returned pointer is valid only inside the CALLER'S OWN
 * kraftStateNodeReadersEnter / Exit bracket, which the caller must
 * already hold when it calls — this function neither takes nor
 * publishes a hold, exactly as vecPtrGet does not.  A caller that
 * copies the pointer out of its bracket has re-created the class this
 * resolver exists to close.
 *
 * Answers NULL for an id no container names — which is a FACT about the
 * configuration (detached, evicted, never a member), never an error,
 * and every caller owes it a named arm. */
kraftNode *kraftStateNodeByIdLocked(kraftState *state, kraftNodeId nodeId);

/* ====================================================================
 * PARTICIPATION, COMMIT and group MEMBERSHIP — the accessors the
 * embedder's liveness view reads instead of keeping copies.
 *
 * ONE PRODUCER PER FACT.  Each of these reads the field kraft already
 * owns: `state->config.participation` for this node's announced level,
 * `kraftNode.participation` for a peer's, `leaderData.matchIndex`
 * against `commitIndex` for the log-holding fact, and the membership
 * sets for voter-ness.  A view that stored any of them would be a
 * second producer wearing a reader's name.
 * ==================================================================== */

/* THIS node's announced participation for `state`.  Set by the
 * embedder's stand-down verb on every state it owns; read on the
 * transport thread by kraftRpcPopulate, which stamps it into every
 * outbound frame's flags. */
void kraftStateParticipationSet(kraftState *state, kraftParticipation p);
kraftParticipation kraftStateParticipation(const kraftState *state);

/* A PEER's announced participation, as its last frame declared it.
 * False when `nodeId` is not in this state's membership at all — the
 * caller's CANNOT-JUDGE, kept distinct from "announced ACTIVE".  Self
 * answers this node's own level. */
bool kraftNodeParticipation(kraftState *state, uint64_t nodeId,
                            kraftParticipation *out);

/* Does `nodeId` hold this group's log through the group's commit
 * index?  Leader-side (matchIndex is the leader's record); self is
 * trivially current, because the leader's log IS the log.  False when
 * the node is not in this state's membership. */
bool kraftNodeIsCurrent(kraftState *state, uint64_t nodeId, bool *out_current);

/* The leader's recorded matchIndex for `nodeId` — the highest index the
 * leader knows that peer holds — or 0 when unknown: self (the leader
 * keeps no record of itself), an id that is not a member of this state,
 * or a peer never matched.  Leader-side, like kraftNodeIsCurrent: the
 * record is written by AppendEntries replies to THIS node's leadership
 * and reset to 0 each time this node becomes leader, so on a node that
 * does not lead it is what its last leadership left.  The voter a stalled
 * commit waits on is the one with the LOWEST match among those the quorum
 * needs. */
kraftRpcUniqueIndex kraftStateMatchIndexOf(kraftState *state, uint64_t nodeId);

/* Is `nodeId` a MEMBER of this state's configuration — in NODES_OLD ∪
 * NODES_NEW, whatever its role?
 *
 * ANY THREAD MAY ASK, and the answer's source follows the membership
 * section, as the configuration epoch's does: the thread that holds the
 * section open reads the live sets (what it is changing); every other
 * thread reads one published view, so it is answered from one
 * configuration and reads no word the section's opener writes.  Off the
 * opener the answer is therefore as of the last section's exit. */
bool kraftNodeIsMember(kraftState *state, uint64_t nodeId);
/* Is `nodeId` a VOTER of this state — a member with role VOTER in some
 * run that names it (a learner is a member and not a voter)?  A member
 * a round is promoting is a learner in the old run and a voter in the
 * new one, and is a voter here.  Same thread rule as
 * kraftNodeIsMember. */
bool kraftNodeIsVoter(kraftState *state, uint64_t nodeId);

/* THE CONTACT SURVEY: one walk of every quorum set the current
 * configuration phase names, reporting its working, so a caller that
 * must both DECIDE and EXPLAIN reads one evaluation (two walks of a
 * moving datum can disagree).  `majorityInEverySet` is check-quorum's
 * verdict (INV-CHECK-QUORUM-COUNTS-ONLY-A-STAMP).
 *
 * `voters` and `silentVoters` are summed ACROSS the evaluated sets, so
 * during joint consensus a node aliased into both C_old and C_new is
 * counted in each — exactly as the commit math counts it.
 *
 * A voter counts toward a majority only by a lastContact stamp inside
 * windowMs of the intake clock (kraftStateIntakeMs, read once per
 * survey); a voter never heard from is no contact, for every reader.
 * Nothing seeds a stamp, at a new stint or at a seat: every voter that
 * elected a leader stamped contact by voting, and a live voter stamps it
 * by answering.  NEVER HEARD FROM is reported as its OWN population
 * (`unknownVoters`), not as an infinite silence, because there is no
 * elapsed time to measure.
 *
 * `maxSilentMs` is the largest MEASURED silence among the voters judged
 * silent, so it never carries a sentinel. */
typedef struct kraftQuorumContactSurvey {
    uint32_t setsEvaluated; /* quorum sets with at least one voter */
    uint32_t voters;        /* voters summed across those sets */
    uint32_t silentVoters;  /* of those, measured beyond windowMs */
    uint32_t unknownVoters; /* of those, never heard from at all */
    uint64_t maxSilentMs;   /* largest measured silence among them */
    bool majorityInEverySet;
} kraftQuorumContactSurvey;

void kraftQuorumSurveyContact(kraftState *state, uint64_t windowMs,
                              kraftQuorumContactSurvey *out);

/* THE two election-scale quantities, read in ONE place (definitions in
 * kraft.c).  The embedder owns the timers and hands both bounds in:
 * config.electionTimeoutMaxMs, and config.electionTimeoutMinMs when its
 * timer arms from a configured minimum — which the lower bound then IS.
 * Only when no minimum is named is it derived, as half the upper bound
 * floored at the paper constant.  Every election-scale deadline in the
 * library is a multiple of one of these two and never a fresh constant. */
uint64_t kraftElectionTimeoutMaxMs(const kraftState *state);
uint64_t kraftElectionTimeoutMinMs(const kraftState *state);

/* THE CATCH-UP IN-FLIGHT BUDGET (ms) — the re-hosting peer's PEER
 * install await's one-frame backstop (no catch-up batch and no ARMED
 * install reads a clock), DERIVED from the two cadences this library
 * already knows and never a fresh constant.  Definition and the
 * derivation's argument live with the drain in rpcLeader.c; exported so
 * a caller (and the unit runner) can read the number this state is
 * actually using rather than assume one. */
uint64_t kraftLeaderCatchupInFlightBudgetMs(const kraftState *state);

/* THE SAME BUDGET IN CADENCE BEATS — how many heartbeat PERIODS fit in
 * the millisecond budget above, which is the PEER await's second
 * measure.  Exported for the same reason, and for one more: a harness
 * that wants to drive a state to the edge of this measure must drive
 * EXACTLY this many beats, and re-deriving the number from the two knobs
 * at a second site is how the two would drift apart. */
uint64_t kraftLeaderCatchupInFlightBeatsBudget(const kraftState *state);

/* THE HEARTBEAT INTERVAL this state runs at, in ms (never zero): the
 * embedder's resolved value when it supplied one, else the interval the
 * election lower bound implies.  The catch-up LOST hold's millisecond
 * unit (`catchupLostAtMs`) is one of it.  Exported for the same reason
 * as the two above: a harness that rewinds the hold's stamp rewinds it
 * by exactly this number. */
uint64_t kraftLeaderHeartbeatIntervalMs(const kraftState *state);

/* THE library's stderr line emitter.  Every `[KRAFT...` line kraft
 * writes goes through this one function, which prefixes a wall-clock
 * ISO-8601 UTC stamp with milliseconds — `2026-09-03T23:14:39.466Z ` —
 * in the same shape the embedder's own diagnostics carry, so a
 * consensus line and a persistence line merge into one timeline by
 * sorting rather than by hunting for a neighbouring stamped line.
 *
 * The caller's format is emitted byte-identically AFTER the stamp
 * (including its trailing newline), so every existing grep still
 * matches.  Never add a per-site timestamp: a second rendering is a
 * second format to keep in step.  Safe from any thread — the stamp and
 * the body are written under the stream lock together. */
void kraftLogLine(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* THE ONE CLOCK READ (contract at kraftInternals.clock): the state's
 * installed clock, else datakit's monotonic clock.  A NULL state reads
 * the default.  Never goes backwards; process-local; never a wall time. */
uint64_t kraftStateNowUs(const kraftState *state);
uint64_t kraftStateNowMs(const kraftState *state);

/* THE INTAKE CLOCK'S READ (contract at kraftInternals.clock.intakeUs):
 * the installed intake clock clamped to now, else now, in milliseconds.
 * The one instant every silence the library judges is measured against. */
uint64_t kraftStateIntakeMs(const kraftState *state);

/* "Now" as a STAMP, for the fields where 0 means NEVER (a peer's last
 * contact, lastLeaderContactMs, voteGrantedAtMs, catchupLostAtMs):
 * kraftStateNowMs, but 1 at clock zero, so a virtual clock's first
 * instant is never read as "never". */
uint64_t kraftStateStampMs(const kraftState *state);

/* THE ONE ELAPSED-TIME SUBTRACTION: `now - since`, or 0 when `since` is
 * later.  Every age, silence and timeout reads it, so a stamp from before
 * a clock was installed, or from another state's clock, reads as "just
 * now" rather than underflowing to an age of ~2^64 that times everything
 * out at once (the backward-step failure once recorded at readIndex.c). */
static inline uint64_t kraftElapsed(const uint64_t now, const uint64_t since) {
    return now > since ? now - since : 0;
}

/* TEST HOOK setter — arm/release the follower-side matchIndex-advance
 * withhold (see config.testWithholdMatchIndexUntilMs).  `armed` with a
 * positive `budgetMs` stamps a monotone deadline
 * `kraftStateNowMs(state)+budgetMs`; a zero budget or `armed=false` releases at
 * once.  The MANDATORY expiry lives in the stamped deadline, so no timer is
 * needed: the follower AE path re-checks it on every heartbeat.  Idempotent;
 * NULL state is a no-op. */
void kraftFollowerWithholdMatchIndexSet(kraftState *state, bool armed,
                                        uint64_t budgetMs);

/* TEST HOOK setter — arm/release the leader-side catch-up index cap (see
 * config.testCatchupCapIndex).  `armed` with a positive `budgetMs` stamps
 * the cap and a monotone deadline `kraftStateNowMs(state)+budgetMs`; a zero
 * budget or `armed=false` releases at once.  Same mandatory-expiry
 * discipline as the withhold: both readers (the catch-up builder and the
 * broadcast's per-peer gate) re-check the deadline on every frame, so no
 * timer is needed.  Idempotent; NULL state is a no-op. */
void kraftLeaderCatchupCapSet(kraftState *state, bool armed, uint64_t capIndex,
                              uint64_t budgetMs);

/* TEST HOOK setter — arm/release the follower-side AE-OK withhold for
 * entry-carrying AppendEntries (see
 * config.testCatchupWithholdReplyUntilMs).  `armed` with a positive
 * `budgetMs` stamps a monotone deadline `kraftStateNowMs(state)+budgetMs` and
 * installs `fired`; `armed=false` releases at once and removes it.
 *
 * A ZERO BUDGET IS REFUSED rather than armed — returns false and
 * changes nothing.  A deadline in the past reads ARMED to the verb and
 * holds nothing, which is the one state a fixture cannot tell from a
 * hook that never landed; the sibling levels whose count argument is
 * already spoken for keep the same rule.  Idempotent; NULL state is a
 * no-op and returns false. */
bool kraftFollowerCatchupWithholdReplySet(kraftState *state, bool armed,
                                          uint64_t budgetMs,
                                          void (*fired)(kraftState *state));

/* The matchIndex-withhold FIXTURE level, read by kraftRpcPopulate so the
 * frames of an armed node ANNOUNCE it on the PAUSED bit: the leader skips
 * and does not drive a peer that withholds, and a withheld OK re-anchors
 * its record instead of drawing a refusal burst
 * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES).  True while the level
 * stands; the production levels (PAUSED, the apply window) announce
 * themselves. */
bool kraftFollowerWithholdMatchIndexArmed(const kraftState *state);

/* TEST HOOK setter — arm/release the leader-side check-quorum step-down
 * hold (see config.testCheckQuorumHoldUntilMs).  `armed` with a
 * positive `budgetMs` stamps a monotone deadline
 * `kraftStateNowMs(state)+budgetMs` and installs `fired`; `armed=false`
 * releases at once and removes it.
 *
 * A ZERO BUDGET IS REFUSED rather than armed — returns false and
 * changes nothing, the rule every sibling whose count argument is
 * already spoken for keeps: a deadline in the past reads ARMED to the
 * verb and holds nothing, the one state a fixture cannot tell from a
 * hook that never landed.  Idempotent; NULL state is a no-op and
 * returns false. */
bool kraftLeaderCheckQuorumHoldSet(kraftState *state, bool armed,
                                   uint64_t budgetMs,
                                   void (*fired)(kraftState *state));

/* TEST HOOK setter — arm/release the joint-END commit-advance DECLINE
 * level (see config.testJointEndDeclineUntilMs).  `armed` with a
 * positive `budgetMs` stamps a monotone deadline
 * `kraftStateNowMs(state)+budgetMs`; a zero budget or `armed=false` releases at
 * once.  Same mandatory- expiry discipline as the catch-up cap.  Idempotent;
 * NULL state is a no-op. */
void kraftLeaderJointEndDeclineSet(kraftState *state, bool armed,
                                   uint64_t budgetMs);

/* TEST HOOK setter — arm/release the membership-START orphan level (see
 * config.testMembershipStartOrphanUntilMs).  `form` is 0 (REFUSE) or 1
 * (ORPHAN) and is the ARM COUNT, so the expiry rides `budgetMs`:
 * `armed` with a positive budget stamps a monotone deadline
 * `kraftStateNowMs(state)+budgetMs` and installs `fired`; `armed=false`
 * releases at once and removes it.
 *
 * A ZERO BUDGET IS REFUSED rather than armed — returns false and
 * changes nothing — and a form outside the two named above is refused
 * the same way, so a caller cannot arm a level that destroys nothing.
 * The expiry is MANDATORY in its sharpest form: while the level stands,
 * no membership change this node authors can ever land.  Idempotent;
 * NULL state is a no-op and returns false. */
bool kraftMembershipStartOrphanSet(kraftState *state, bool armed, uint64_t form,
                                   uint64_t budgetMs,
                                   void (*fired)(kraftState *state));

/* The two forms, by name: the ARM COUNT is the form, so it is an ENUM
 * rather than a number a caller and a reader must agree about. */
typedef enum kraftMembershipStartOrphanForm {
    KRAFT_MEMBERSHIP_START_ORPHAN_REFUSE = 0,
    KRAFT_MEMBERSHIP_START_ORPHAN_ORPHAN = 1,
} kraftMembershipStartOrphanForm;

/* ====================================================================
 * Apply re-drive arm — see the applyRedriveDueUs field
 * comment for the full contract.  Arm/Clear run on the state's owner
 * (the hold sites and kraftApplyCommitted itself); DueUs is read by the owner's
 * pass (and by the deinit epitaph after every owner is joined).  The
 * re-drive consumer clears BEFORE driving so a re-hold re-arms with a
 * fresh backoff.
 * ==================================================================== */
void kraftApplyRedriveArm(kraftState *state);
uint64_t kraftApplyRedriveDueUs(const kraftState *state);
void kraftApplyRedriveClear(kraftState *state);

/* YIELD arm: the pass exhausted config.applyPassBudgetMs with work
 * remaining.  Not a fault, so the clock is set due NOW (not
 * now+backoff) — the owner's pass resumes it on its next turn.  The
 * state's owner only (kraftApplyCommitted). */
void kraftApplyRedriveArmYield(kraftState *state);

/* THE re-drive consumer, for the state's owner (`ownerId`, the writer of
 * commitIndex/lastApplied): if the clock is due at `now_us`, clears it,
 * runs any deferred leader commit re-evaluation, and re-enters the
 * apply loop via the documented same-index kraftUpdateCommitIndex.
 * Returns true when it drove.  A pass that yields again re-arms
 * inside; a fully-caught-up pass leaves the clock clear. */
bool kraftApplyRedriveDriveIfDue(kraftState *state, uint64_t now_us);

/* Apply-pass budget tallies (library-wide, STATS export).
 *   budget_exits — passes that yielded with work remaining.  Non-zero
 *                  is the bound WORKING; climbing with a flat re-drive
 *                  driven count names a broken delivery leg.
 *   backlog_max  — largest commitIndex - lastApplied seen at a yield;
 *                  sizes the real catch-up backlog. */
uint64_t kraftApplyPassBudgetExitsTotal(void);
uint64_t kraftApplyPassBudgetExitBacklogMax(void);

/* Sole-voter commits whose apply was DEFERRED to the state's owner (the
 * writer of lastApplied) because the submitting thread answered the
 * inline-apply predicate true (kraftInternals.apply.inline_unsafe: it
 * was inside the durable store's write section, or its embedder must act
 * on the minted index before any apply of it).  EXPECTED NON-ZERO on a
 * single-voter group taking writes; each one is a commit that landed and
 * an apply that ran one re-drive later. */
uint64_t kraftSoleVoterApplyDeferredTotal(void);

/* Applies held on the embedder's own release edge (KRAFT_APPLY_HELD_EDGE),
 * none of which armed the re-drive clock.  Informational. */
uint64_t kraftApplyHeldEdgeTotal(void);

/* THE APPLY WINDOW'S LEVEL (config.applyWindowEntries): true while this
 * state holds at least its window of committed-but-unapplied entries.
 * A pure read of the state's own commit and applied indexes, asked on the
 * state's owner (their writer).  Read by the follower's withhold and by
 * the frame populate that announces it. */
bool kraftStateApplyWindowFull(const kraftState *state);

/* Entry-bearing AppendEntries this member did not append because its
 * apply window was full, and catch-up drives a leader declined because
 * the peer WITHHOLDS APPENDS — its apply window full
 * (KRAFT_RPC_FLAG_APPLY_WINDOW_FULL: the window, a held prefix, an
 * install applying, a re-host owed) or its participation PAUSED
 * (KRAFT_RPC_FLAG_PARTICIPATION_PAUSED, declined after the install arms
 * so a paused peer is still installed).  Counted PER DRIVE: the beat,
 * every readIndex round and every transfer re-drive reach every peer.
 * Both informational: a peer whose install hook never lowers
 * keeps the second climbing, named by the drive's decline line. */
uint64_t kraftApplyWindowAppendWithheldTotal(void);
uint64_t kraftCatchupDeclinedPeerWindowFullTotal(void);
void kraftNoteApplyWindowAppendWithheld(void);
void kraftNoteCatchupDeclinedPeerWindowFull(void);

/* ====================================================================
 * NON-MEMBER VOTE REFUSAL (Ongaro §4.2.3's disruptive-server rule).
 *
 * A node the committed configuration excludes keeps campaigning: its
 * own election timer is armed by its own state, and its probe reaches
 * the leader its embedder names, and the leader's named refusal tells
 * it.  Until now both vote receivers
 * answered such a campaigner on log currency alone — a node in NEITHER
 * voter set could be GRANTED a pre-vote — so a departed member churns
 * pre-vote rounds against a group it no longer belongs to for the life
 * of its process.
 *
 * The refusal below is the survivors' NAMED answer to that campaign:
 * "you are not one of my voters".  It is authored ONLY from a BASELINE
 * configuration (no joint window open), because a responder mid-round
 * legitimately does not yet name a node the round is ADDING, and
 * refusing that node would be a false accusation.
 *
 * The refusal changes NOTHING about the responder's configuration: a
 * configuration change comes from a log entry and from nowhere else.
 * It is delivered as a distinct reply command CARRYING THE EVIDENCE:
 * `excludingEpoch`, the (term, index) of the responder's COMMITTED
 * configuration entry that does not name the requester ((0, 0) when
 * that entry is not yet committed at the responder, or the responder is
 * a SEAT, whose bound attests nothing).  A committed configuration entry
 * is a durable fact — Leader Completeness carries it into every future
 * leader's log — so ONE such refusal whose epoch is newer than the
 * requester's own configuration epoch, or one the requester's log does
 * not hold, or an older one under a committed term above the term of
 * the requester's own (no configuration of an older term commits once
 * the lineage holds a newer one), is the whole
 * proof the requester's embedder needs to stop presenting itself as a
 * voter, and so is one whose epoch EQUALS it when the refusal states the
 * requester's own chain digest there: its own END, committed
 * (kraftStateExcludedByRefusal).  The named refusal states that entry
 * as its one log position, (previousIndex, previousTerm) = the epoch,
 * with the refuser's recorded digest there (previousDigest), and the
 * refuser's committed term, riding `leaderCommit`.
 *
 * THE NAME RIDES EVERY REFUSAL.  Each receiver's arms decide a verdict
 * in order; the name is decided once, by membership alone.  A requester
 * this state's baseline does not name is answered NOT_A_MEMBER with the
 * evidence, whichever arm refused it: membership, the pause, the §9.6
 * dampers, the term, the vote binding or the log.  A member's refusal
 * is the plain denial, and a grant is never named.  The verdict is
 * counted by its arm, the name where it is received.
 *
 * Wire values continue kraftRpcCmd's numbering.  kraftRpcCmdName is
 * bounded and reports them as out-of-protocol on a peer built before
 * they existed, which is the correct reading of a reply command that
 * peer does not implement. */
enum {
    KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER = 22,
    KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER = 23,
    /* THE INVITATION'S RETURN LEG (§3.10 leadership transfer).
     *
     * `KRAFT_RPC_TIMEOUT_NOW` is ONE-WAY, and it is the only traffic on
     * this path.  So a target that accepts the invitation and then does
     * not campaign has no way to say so, and the transferring leader —
     * which has already frozen its writes — learns nothing until an
     * election timeout expires.  Worse, it cannot tell WHICH thing
     * happened: "the target declined", "the frame never arrived" and
     * "the target is slow" all present as the same silence, and that
     * silence was measured at 7264 ms.
     *
     * Inferring the decline from the target's UNCHANGED term does not
     * separate those three either — it is the same silence, read later.
     * Giving the invitation a return leg is the minimal change that
     * puts the fact in front of the party paying for its absence.
     *
     * IT IS NOT A REMOTE DEPOSITION PRIMITIVE.  The frame rides the
     * same keyed envelope and the same self-declared-sender check as
     * every other kraft RPC, and the leader honours it ONLY for the
     * target of its OWN in-flight transfer, at THAT invitation's term,
     * while the transfer is READY.  A frame failing any of those is
     * dropped onto the refusal rails that already exist. */
    KRAFT_RPC_TIMEOUT_NOW_DECLINED = 24,

    /* THE INSTALL'S EXTENT REPLY: a receiver's answer to ONE CHUNK of an
     * install (kraftRpcInstallChunkReceive, rpc.h), naming the install in
     * assembly there and how far it reaches (`installId`, `installExtent`,
     * as every frame states them).  One-way and REPLACEABLE: a lost one is
     * covered by the next chunk's, or by the extent the peer's next
     * AppendEntries reply states.  It answers no AppendEntries send, so
     * its send stamp is 0, and it carries the receiver's term. */
    KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT = 25,

    /* A REFUSED INSTALL'S ANSWER (rpcInstallReplyRefused_, rpc.c): sent
     * once by a receiver whose install did not complete, in the install
     * frame's term, echoing the install's covered pair in `previousIndex`
     * and `previousTerm` — whatever that pair's term: the founding entry's
     * is 0 — and naming its floor in `leaderCommit` (0: the receiver
     * re-hosts).  Its own command, as INSTALL_OK is, so the leader reads
     * it by its command and never by a field (rpcLeader.c,
     * leaderInstallRefused_).  It answers no send, so its stamp is 0. */
    KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED = 26,
};

/* Is `rpc`'s requester outside BOTH voter sets of a state whose own
 * configuration is BASELINE?  The one predicate behind every refusal's
 * name, exported so an embedder and its tests can assert it directly.
 *
 * Conservative by construction — every arm that cannot PROVE
 * non-membership answers false:
 *   - a state holding an OPEN joint window (either phase) never
 *     accuses: its NEW set may not yet name a legitimately joining
 *     node, and its OLD set may already have been superseded;
 *   - a state with an EMPTY baseline never accuses (an unattached or
 *     not-yet-seeded group knows nothing about anybody);
 *   - a requester is identifiable by its source or either id, and
 *     matched by source or node id: one matched by node POINTER, the
 *     frame's node id or the source's node id in either vec is a member
 *     — an embedder may hand us a peer object owned by a sibling state,
 *     so pointer identity alone is not the question; a learner is a
 *     member of the vec that names it, never a stranger.
 * Only a BASELINE configuration is a committed answer: both receivers
 * read it once per request; it names every refusal, and decides one
 * only where the requester's advertised last entry is not newer than
 * this state's configuration epoch (a requester whose log runs past it
 * may hold a configuration this state has not seen, and is judged by
 * the later arms).  The predicate itself reads no log. */
bool kraftRpcRequesterIsNonMemberAtBaseline(kraftState *state,
                                            const kraftRpc *rpc);

/* THE REQUESTER'S READING of a NOT_A_MEMBER refusal: does it prove this
 * state is not a member of a committed configuration it holds or must
 * reach?  `excluding` is the refusal's `excludingEpoch`,
 * `excludingDigest` its `previousDigest` (the refuser's recorded digest
 * at that entry), `committedTerm` its `leaderCommit` read as a term
 * (`(kraftTerm)rpc->leaderCommit`: the refuser's committed term, kraft.h's
 * per-command list on that field).  Pass named locals: the digest and
 * the term are both 64-bit, so a swapped call compiles.
 *
 * Yes when the refusal's epoch is newer than this state's own.  Newer
 * is Raft's own order on log entries (§5.4.1): the higher term, or at
 * an equal term the higher index.  Or when it is OLDER and this state's
 * own log does not hold it: it lies above everything committed here or
 * under a bound, and the published chain names no entry at its index,
 * or one of another term.  Every configuration this state holds above
 * an entry it lacks is one no leader can commit, so the exclusion
 * outranks them; newer is the same fact, proved by the order alone.
 * Or when it is OLDER under a committed term above the term of this
 * state's own epoch (INV-A-NEWER-COMMITTED-TERM-DECIDES): a
 * configuration newer than the refuser's view with a term below the
 * refuser's committed term never commits, since a log holding it holds
 * no entry of that term below it, and the refuser's committed prefix
 * holds no configuration above its view.  Strict: a pending own reads
 * at most its own term from every refuser, so an equal term decides
 * nothing.
 * Like the newer branch, these rest on Leader Completeness; under a
 * force quorum they can retire a forced member on a name from the
 * lineage the operator declared gone.
 *
 * Or when it equals it, the refuser attests that entry committed and
 * states its chain digest there, the digest is this state's own, and
 * the configuration that entry installs here does not name self.  The
 * second is this state's own END, committed: what a lost farewell would
 * have told it (rpc.c, the END's farewell).  "The configuration that
 * entry installs" is C_new while that entry's END phase is open here,
 * the baseline otherwise; an open START decides nothing.
 *
 * False on (0, 0) either side (a refuser whose configuration entry was
 * not committed there; a joiner whose admitting round has not reached
 * it, which the survivors refuse legitimately until it does), on an
 * older epoch this state holds under no newer committed term (a refuser
 * lagging a round that re-admitted this node), or one an unfolded chain
 * cannot place under no newer committed term, and on
 * an equal one the digest does not prove (0 on either side, or two
 * digests at one pair, which only a force quorum produces).  A refusal
 * from a SEAT never carries an epoch: its bound is a vote floor, and a
 * seat whose configuration still names the requester answers on log
 * currency (rpc.c's evidence asserts it).  Called on the state's owner: the
 * equal branch reads the owner's epoch record and runs.  NULL-safe
 * (false). */
bool kraftStateExcludedByRefusal(kraftState *state,
                                 kraftViewConfigEpoch excluding,
                                 uint64_t excludingDigest,
                                 kraftTerm committedTerm);

/* The order the predicate above applies, exported so an embedder that
 * keeps the newest of several reported epochs keeps it by the same
 * order: `a` newer than `b` — the higher term, or at an equal term the
 * higher index.  (0, 0) is older than every named entry. */
bool kraftViewConfigEpochNewer(kraftViewConfigEpoch a, kraftViewConfigEpoch b);

/* Refusal tallies.  The two `Refused` counters are RESPONDER-side and
 * count the refusals membership DECIDED (a survivor whose configuration
 * is provably current answering a stranger's campaign); a stranger
 * whose log runs past that configuration is refused, if at all, by the
 * arm that decides, and counted on that arm's counter where it has one
 * (the term arms count nothing), though its reply is still named.
 * `Observed`
 * is REQUESTER-side — NOT_A_MEMBER replies this process has RECEIVED,
 * whichever arm decided them, which is the raw material of an
 * embedder's self-retire level. */
void kraftNotePreVoteRefusedNonMember(void);
void kraftNoteVoteRefusedNonMember(void);
void kraftNoteNonMemberRefusalObserved(void);
uint64_t kraftPreVoteRefusedNonMemberTotal(void);
uint64_t kraftVoteRefusedNonMemberTotal(void);
uint64_t kraftNonMemberRefusalsObservedTotal(void);

/* LEARNER VOTE REFUSALS (kraftRpcRequesterIsLearnerMember): a member
 * whose role is LEARNER in every run that names it asked for a vote or
 * a pre-vote, and the role decided the refusal (this configuration is
 * provably current: the requester's last entry is not newer than its
 * epoch).  Responder-side, informational. */
void kraftNotePreVoteRefusedLearner(void);
void kraftNoteVoteRefusedLearner(void);
uint64_t kraftPreVoteRefusedLearnerTotal(void);
uint64_t kraftVoteRefusedLearnerTotal(void);
/* THE LEARNER ARM'S PREDICATE: the requester resolves to a node that
 * is in at least one run and is a VOTER in none of the runs it is in.
 * A member being promoted (learner in C_old, voter in C_new) is a
 * voter of C_new and is NOT a learner member.  Read inside the
 * membership section. */
bool kraftRpcRequesterIsLearnerMember(kraftState *state,
                                      const struct kraftRpc *rpc);
/* CONFIGURATION ENTRIES THIS STATE COULD NOT FOLD WHOLE, counted at
 * the fold: a payload that is not whole member records, an unbound
 * identity derivation, a record that derives no id, or a seat that
 * failed, so the entry seated nothing and decides nothing here; and
 * every configuration entry refused by name over a stopped window (an
 * END, a later START).  Never partially seated. */
uint64_t kraftConfigPayloadRefusedTotal(void);

#endif /* KRAFT_H */
