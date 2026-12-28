#ifndef KRAFT_MULTI_RAFT_H
#define KRAFT_MULTI_RAFT_H

#include <stdatomic.h> /* lock-free group-registry publication */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "leadershipTransfer.h" /* kraftTransferStatus return type */

/* Kraft Multi-Raft Groups
 * =====================================
 * Manage multiple independent Raft consensus groups within a single process.
 * Essential for distributed databases that partition data across Raft groups.
 *
 * What it provides:
 * 1. Group Registry - lock-free lookup of each group's attached state
 * 2. Group-scoped submission and leadership transfer
 * 3. Load Balancing - a rebalance pass the embedder calls, optionally
 *    delegating placement to the embedder's hook
 *
 * Architecture:
 * - MultiRaft acts as a container for multiple kraftState instances
 * - Each group has a unique groupId (typically a range/partition ID)
 * - The embedder routes frames by (nodeId, groupId) and drives each
 *   state's timers itself; the manager ticks nothing and sends nothing
 */

/* Forward declarations */
struct kraftState;
struct kraftNode;

/* =========================================================================
 * Multi-Raft Types
 * ========================================================================= */

/* Group identifier (e.g., range ID, partition ID) */
typedef uint64_t kraftGroupId;

/* Replica identifier within a group */
typedef uint64_t kraftReplicaId;

/* Group state */
typedef enum kraftGroupState {
    KRAFT_GROUP_CREATING = 0, /* Being initialized */
    KRAFT_GROUP_ACTIVE        /* Registered and findable */
} kraftGroupState;

/* Group descriptor - metadata about a Raft group */
typedef struct kraftGroupDescriptor {
    kraftGroupId groupId;  /* Unique group identifier */
    kraftGroupState state; /* Current group state */
    uint64_t epoch;        /* Descriptor epoch: 1 at creation */

    /* Membership */
    kraftReplicaId *replicas; /* Array of replica IDs in this group */
    uint32_t replicaCount;    /* Number of replicas */
    /* The group's leader is not a descriptor field: it is the live
     * raft's leader pointer, read through kraftMultiRaftGetLeader. */
} kraftGroupDescriptor;

/* Per-group handle */
typedef struct kraftGroup {
    kraftGroupDescriptor descriptor;
    /* Underlying Raft state machine.  _Atomic because an embedder may
     * SWAP it at runtime (kraftMultiRaftSwapGroupRaft) while transport,
     * tick and STATS threads read it lock-free.  Read it through
     * kraftGroupRaft — ONE acquire load per use, decided on the local:
     * a reader that loads twice may hold a gate on one state and walk
     * another. */
    _Atomic(struct kraftState *) raft;
    void *appData; /* Application-specific data */
    bool active;   /* Is this group slot active */
} kraftGroup;

/* =========================================================================
 * Configuration
 * ========================================================================= */

/* Multi-Raft configuration */
typedef struct kraftMultiRaftConfig {
    /* Capacity limits */
    uint32_t maxGroups;       /* Maximum number of groups */
    uint32_t initialCapacity; /* Initial group array capacity */

    /* Load balancing */
    /* Enable the rebalance pass (it runs only when the embedder calls
     * kraftMultiRaftRebalance). */
    bool enableLoadBalancing;
    /* Target leaders per node (0 = equal) — read ONLY by the descriptor
     * pass (no hook installed); a hooked pass computes no share. */
    uint32_t targetLeadersPerNode;
} kraftMultiRaftConfig;

/* Default configuration values */
#define KRAFT_MULTI_DEFAULT_MAX_GROUPS 1024
#define KRAFT_MULTI_DEFAULT_INITIAL_CAPACITY 16

/* =========================================================================
 * Multi-Raft Manager
 * ========================================================================= */

/* THE LEADERSHIP PLACEMENT DELEGATION.
 *
 * The rebalance pass owns WHEN it is asked (its caller) and the walk
 * over the groups this node leads.  WHICH NODE SHOULD LEAD a group is
 * not a kraft quantity: it is a PLACEMENT statement, and the only view
 * that can answer it lives in the embedder.  So with a hook installed
 * the hook is the decision for every led group, and the pass computes
 * no share beside it — a share and a placement are two answers to one
 * question, and they can disagree.  The pass used to answer it anyway, from
 * `group->descriptor.replicas[]` — an array written ONCE at
 * kraftMultiRaftCreateGroup from the creating node's boot roster and
 * never rewritten by anything, in this library or above it.  So the
 * shed seated leadership on a boot-order replica, the embedder's own
 * placement predicate judged that replica wrong, and the leadership was
 * handed straight back: two forced elections (term+1 each, no pre-vote
 * damping) and two write-freeze windows per shed group, indefinitely.
 * A node admitted after boot is in no incumbent's descriptor at all, so
 * the pass could never name it — the one case the shed exists for.
 *
 * `leadershipTargetCb` answers "which replica should lead this group":
 * it returns true with `*out_target` written when it PLACES one — this
 * manager's own `localNodeId` when this node is the group's placed
 * leader (charged to the verdict's `groupsPlaced`; nothing moves),
 * another replica to move the group to — and false when nobody
 * qualifies (charged to `groupsNoTarget`, never a silent zero).
 *
 * ABSENCE IS ITS OWN VALUE HERE, NEVER A MAGIC ID, and that is a proof
 * rather than a preference.  The first shape of this hook returned a
 * `kraftReplicaId` and spelled "nobody" as 0 — but 0 IS A LEGAL REPLICA
 * ID in this library: the simulator numbers its nodes from 0, so a node
 * whose id is 0 is an ordinary peer that can be elected, transferred to
 * and named by an embedder's placement view.  A hook that honestly
 * placed replica 0 was therefore read by the rebalance loop as "nobody
 * qualifies": nothing was armed and the group was charged to
 * `groupsNoTarget` — a real placement discarded because its id happened
 * to equal the sentinel, and a shed that could never hand leadership to
 * that node at all.  Once a sentinel shares a value with a legal answer
 * no caller can tell the two apart, so the placement and its PRESENCE
 * travel on separate channels: the bool says whether there is an
 * answer, the out-param carries it, and `*out_target` is meaningful
 * only when the call returned true.
 *
 * `leadershipTargetResultCb` carries the Begin's
 * status back, so the embedder's own handoff accounting site sees this
 * funnel exactly as it sees every other one.
 *
 * IN THE STRUCT, never a file static: a process holding two managers
 * would otherwise have one manager's hook read by the other's pass, and
 * the unit runner builds several managers in one process.
 *
 * NULL IS THE FAST PATH and preserves the descriptor walk exactly, so
 * an embedder that installs nothing — this library's own unit arms
 * included — behaves byte for byte as before.
 *
 * EVERY PASS RUNS ONLY WHEN ITS EMBEDDER CALLS IT.  Nothing here
 * rebalances on a timer: a pass that moves every group the embedder
 * names would otherwise be a transfer controller on a timer. */
typedef bool (*kraftMultiRaftLeadershipTargetCb)(void *ctx,
                                                 kraftGroupId groupId,
                                                 kraftReplicaId *out_target);
typedef void (*kraftMultiRaftLeadershipTargetResultCb)(
    void *ctx, kraftGroupId groupId, kraftReplicaId target,
    kraftTransferStatus status);

/* THE BEGIN IS THE EMBEDDER'S WHEN IT HANDS ITS GROUPS TO OWNERS.
 *
 * The rebalance pass DECIDES on its caller's thread — a count over the
 * groups' roles and the placement function's answer — but a Begin is an
 * act on the group's state, and an embedder that gives each state one
 * owning thread cannot let the pass's thread make it.  When this leg is
 * installed the pass hands the Begin to it instead of calling
 * kraftMultiRaftTransferLeadershipTry: the embedder carries it to the
 * state's owner and answers OK when the hand-off was TAKEN (the owner's
 * own Begin then resolves the dedupe and the refusals where the state
 * is) or KRAFT_TRANSFER_STATUS_NOT_ASKED when it
 * was refused, which arms nothing.  Completion was always observed only by the
 * next pass's recount, so a taken hand-off is the same "initiated" it always
 * was.
 *
 * NULL keeps the inline Try, for single-threaded embedders and this
 * library's own runner. */
typedef kraftTransferStatus (*kraftMultiRaftLeadershipBeginCb)(
    void *ctx, kraftGroupId groupId, kraftReplicaId target);

typedef struct kraftMultiRaft {
    kraftMultiRaftConfig config; /* Configuration */

    /* Group registry.
     *
     * OFF-THREAD READER CONTRACT (the kraftLeaderSnapshot doctrine's
     * array sibling): groups are created by ONE writer at a time — the
     * embedder's boot thread, and afterwards ONE node thread of the
     * embedder's (the one that starts hosting; the registry insert is
     * shared by every group, so it is no group's owner act) — while
     * transport/inter-node callbacks and STATS walkers read the
     * registry LOCK-FREE from other threads.  A group's `raft` SLOT, once
     * the group exists, is its state's: written by the state's owner
     * (kraft.h, `ownerId`) through kraftMultiRaftSetGroupRaft /
     * kraftMultiRaftSwapGroupRaft.  Publication therefore
     * follows the pointer+count co-publication rule:
     *
     *   - `groups` is allocated ONCE at Init sized to
     *     config.maxGroups and NEVER relocated afterwards (an
     *     element-count publish is not a publication protocol for a
     *     relocatable base pointer — the freeing-regrow arm was the
     *     boot-window UAF class).
     *   - THREE RELEASE STORES, IN ORDER, after the group is fully
     *     initialised: the INDEX entry (its fields, then the bucket head),
     *     then the `_Atomic` SLOT, then `groupCount` by a RELEASE RMW.
     *     Every reader ACQUIRES — the index lookup acquires the bucket
     *     head and the entry's group pointer, and a walker's plain reads
     *     of the `_Atomic` count and slot are seq_cst loads, acquire or
     *     stronger — so a reader that sees a count of n sees slots
     *     0..n-1 stored, a reader that sees a non-NULL slot sees the
     *     group initialised behind it, and because the index store
     *     precedes the slot store, EVERY ID A WALK NAMES IS FINDABLE BY
     *     LOOKUP (the walker's later head load reads the insert's store
     *     or a newer one, and the chain only grows at its head).  The
     *     slot-first order broke exactly that last property (a
     *     walked id whose lookup answered no group).  A lookup may find a
     *     group no walk names yet; no reader needs the converse.  The one
     *     cross-variable pair a reader relies on beyond this chain (the
     *     embedder's forget ticket — an in-flight count raised before the
     *     live state is re-read, against the state swap below) is seq_cst,
     *     and the swap stays seq_cst for it.
     *   - a group, once inserted, is NEVER moved or freed before
     *     kraftMultiRaftFree: so an insert at runtime is as safe as one
     *     at boot, and a reader holding a group pointer holds a live
     *     group for the life of the manager.
     *
     * UNHOSTING IS A SWAP, NEVER A REMOVAL.  An embedder that stops
     * hosting a group swaps its state to NULL
     * (kraftMultiRaftSwapGroupRaft) and keeps the group's registry
     * entry for the life of the process; starting again attaches a new
     * state to the same entry.  The cost is one small struct per group
     * ever hosted, bounded by the embedder's group space.  No group is
     * removed before kraftMultiRaftFree. */
    _Atomic(kraftGroup *) *groups; /* Slot array, immutable base */
    _Atomic uint32_t groupCount;   /* Number of active groups */
    uint32_t groupCapacity;        /* == config.maxGroups after Init */

    /* Group lookup by ID */
    void *groupIndex; /* Hash table: groupId -> kraftGroup* */

    /* Local node identity */
    uint64_t localNodeId; /* This node's ID */

    /* Statistics */
    uint64_t totalGroups;  /* Total groups ever created */
    uint64_t activeGroups; /* Currently active groups */
    /* Groups this node leads, COUNTED FROM THE LIVE ROLES by the pass
     * that needs the number — kraftMultiRaftRebalance derives it in its
     * own walk and publishes it here.  A PUBLISHED READING, never an
     * input: no decision is taken by loading this field, because whoever
     * must decide has already recounted. */
    uint64_t groupsAsLeader;
    /* Leadership transfers INITIATED by kraftMultiRaftRebalance
     * (Begin accepted; completion is asynchronous and is observed the
     * only way it can be — by the NEXT pass's recount of the live
     * roles, never here).  Initiation and completion are different
     * facts and get different counters. */
    uint64_t rebalanceTransfersInitiated;

    /* THE EMBEDDER'S LEADERSHIP PLACEMENT FUNCTION, and its result leg.
     * See the typedefs above the struct for why they live here rather
     * than in a file-scope global, and why NULL is the descriptor
     * walk. */
    kraftMultiRaftLeadershipTargetCb leadershipTargetCb;
    kraftMultiRaftLeadershipTargetResultCb leadershipTargetResultCb;
    kraftMultiRaftLeadershipBeginCb leadershipBeginCb;
    void *leadershipTargetCtx;
} kraftMultiRaft;

/* =========================================================================
 * Configuration Functions
 * ========================================================================= */

/* Get default configuration */
kraftMultiRaftConfig kraftMultiRaftConfigDefault(void);

/* =========================================================================
 * Initialization & Lifecycle
 * ========================================================================= */

/* Initialize Multi-Raft manager */
bool kraftMultiRaftInit(kraftMultiRaft *mr, const kraftMultiRaftConfig *config,
                        uint64_t localNodeId);

/* Free Multi-Raft manager and all groups */
void kraftMultiRaftFree(kraftMultiRaft *mr);

/* =========================================================================
 * Group Management
 * ========================================================================= */

/* Create a new Raft group.
 * Returns the group handle or NULL on failure. */
kraftGroup *kraftMultiRaftCreateGroup(kraftMultiRaft *mr, kraftGroupId groupId,
                                      const kraftReplicaId *replicas,
                                      uint32_t replicaCount);

/* Get existing group by ID */
kraftGroup *kraftMultiRaftGetGroup(kraftMultiRaft *mr, kraftGroupId groupId);

/* Attach a `kraftState` to an existing group.
 *
 * `kraftMultiRaftCreateGroup` registers a group with its
 * descriptor (groupId, replicas) but leaves
 * `group->raft == NULL`.  This API attaches the per-group Raft
 * state machine the embedder allocated + initialised
 * (typically via `kraftStateInitRaft`).  Embedders are responsible
 * for installing `internals.*` callbacks on the attached state
 * BEFORE this call returns control to kraft's tick path.
 *
 * Returns false if no group exists for `groupId`, or if a state
 * is already attached (single-attach semantics — a caller that
 * must replace the state swaps via `kraftMultiRaftSwapGroupRaft`).  The kraft
 * library does NOT take ownership of `raft`; the embedder retains
 * lifetime control and must `kraftStateFree` it only after the state
 * is swapped out (or the manager freed) and every thread that could
 * have loaded it is joined.
 *
 * Use case: multi-group embedders that allocate per-group state
 * with its own kvidx-backed log, peer list, and snapshot manager.
 * The `testCluster` harness in kraftTest.c reaches into
 * `group->raft` directly; production embedders should use this
 * public API. */
bool kraftMultiRaftSetGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                struct kraftState *raft);

/* THE RUNTIME ATTACH CHANGE: one atomic exchange of `group->raft`.  It
 * is also how an embedder STOPS hosting a group: a swap to NULL, the
 * group's registry entry kept, and a later SetGroupRaft (or swap)
 * attaches a new state that every lookup then routes to.
 *
 * Stores `next` (NULL allowed) and writes the state it replaced through
 * `prev` (when non-NULL).  Touches neither the slot array nor the group
 * index, so every lock-free reader stays valid: it reads the old state
 * or the new one, never a torn pointer and never a freed group.
 *
 * The embedder owns BOTH states.  `*prev` may still be held by a thread
 * that loaded it before the exchange, so it may be released only under
 * kraftStateFree's precondition — every thread that could reach it
 * JOINED — or under the embedder's own reader protocol, whose release
 * follows the exchange and a count of its readers that the exchange
 * orders against.
 *
 * Sequentially consistent, so an embedder's own seq_cst admission count
 * read after the exchange orders against a reader's increment-then-load.
 * Returns false (and leaves `*prev` untouched) for an unknown group. */
bool kraftMultiRaftSwapGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                 struct kraftState *next,
                                 struct kraftState **prev);

/* ONE acquire load of a group's attached state (NULL-safe on the
 * group).  The only sanctioned read of `group->raft`. */
static inline struct kraftState *kraftGroupRaft(const kraftGroup *group) {
    return group ? atomic_load_explicit(&group->raft, memory_order_acquire)
                 : NULL;
}

/* =========================================================================
 * Message Routing
 * ========================================================================= */

/* Routing an incoming frame to its group is the EMBEDDER's: it reads the
 * frame's group id, looks the group up (kraftMultiRaftGetGroup), and
 * delivers the frame to that state on the state's owner (kraft.h,
 * `ownerId`).  Sending is each state's own, through its hooks; the
 * manager batches nothing and ticks nothing. */

/* =========================================================================
 * Command Submission
 * ========================================================================= */

/* Submit a command to a specific group and expose the kraft-
 * assigned index range via out-params.  Mirrors the singleton
 * `kraftRpcLeaderPersistCustomV2` contract: out-params are
 * written iff the function returns true.  Out_state captures
 * the group's per-group `kraftState *` so callers can arm a
 * `kraftCommitAwaitHandle` against the correct state pointer
 * without re-resolving the group.  Any of the out params may
 * be NULL — only non-NULL slots are written.  Refuses unless the
 * group exists, has a state attached, and that state leads. */
bool kraftMultiRaftSubmitCommandV2(kraftMultiRaft *mr, kraftGroupId groupId,
                                   const void *command, size_t commandLen,
                                   struct kraftState **out_state,
                                   uint64_t *out_first_index,
                                   uint64_t *out_last_index);

/* THE SAME SUBMIT with two extra out-params: the term the entry was
 * MINTED under (read in the mint's own act, so it is the entry's own)
 * and the refusal class, which names NOT_LEADER, TRANSFER_BLOCKED and
 * the storage classes apart — and the caller's term fence:
 * `expected_term` non-zero mints only while the group's leader term
 * equals it, refusing TERM_FENCED with nothing appended otherwise (0 is
 * unfenced).  An act of the group state's owner. */
bool kraftMultiRaftSubmitCommandV2Ex(
    kraftMultiRaft *mr, kraftGroupId groupId, const void *command,
    size_t commandLen, struct kraftState **out_state, uint64_t *out_first_index,
    uint64_t *out_last_index, uint64_t *out_minted_term, uint64_t expected_term,
    kraftSubmitRefusal *out_why);

/* One command of a range submit: bytes the caller keeps until the call
 * returns. */
typedef struct kraftMultiRaftCommand {
    const void *command;
    size_t commandLen;
} kraftMultiRaftCommand;

/* THE SAME SUBMIT for `count` commands as ONE act: one log transaction,
 * one frame a peer, and the indices first..last in the array's order.  The
 * range is minted whole or not at all: one term fence and one refusal
 * class stand for every command of it, and no command, or a NULL or empty
 * one among them, refuses it with nothing appended.  The two forms above
 * are this one for a single command. */
bool kraftMultiRaftSubmitCommands(kraftMultiRaft *mr, kraftGroupId groupId,
                                  const kraftMultiRaftCommand *commands,
                                  size_t count, struct kraftState **out_state,
                                  uint64_t *out_first_index,
                                  uint64_t *out_last_index,
                                  uint64_t *out_minted_term,
                                  uint64_t expected_term,
                                  kraftSubmitRefusal *out_why);

/* =========================================================================
 * Leadership
 * ========================================================================= */

/* Check if we are leader for a group */
bool kraftMultiRaftIsLeader(kraftMultiRaft *mr, kraftGroupId groupId);

/* Get leader for a group (0 if unknown): the live leader pointer's value.
 * A reader that needs the leader TOGETHER with the term it leads reads
 * the group's published record (kraftMembershipView `group`: leaderId and
 * the raft term from one owner take), never this beside a second read. */
kraftReplicaId kraftMultiRaftGetLeader(kraftMultiRaft *mr,
                                       kraftGroupId groupId);

/* Trigger leadership transfer for a group.
 *
 * Returns a cause-specific kraftTransferStatus (leadershipTransfer.h)
 * instead of a collapsed boolean, so callers can report the exact
 * rejection: KRAFT_TRANSFER_STATUS_NO_GROUP (groupId not hosted or no
 * raft attached), _TARGET_NOT_IN_GROUP (replica id absent from the
 * group descriptor), _TARGET_UNRESOLVABLE (in the descriptor but no
 * matching kraftNode in the group state's NODES vecs), or the
 * pass-through status from kraftTransferLeadershipBegin (_OK,
 * _NOT_LEADER, _TARGET_NOT_FOUND, _ALREADY_IN_PROGRESS).
 * "Transfer in motion" = _OK or _ALREADY_IN_PROGRESS. */
kraftTransferStatus
kraftMultiRaftTransferLeadership(kraftMultiRaft *mr, kraftGroupId groupId,
                                 kraftReplicaId targetReplica);

/* THE GROUP-SCOPED EPISODE HANDLE.
 *
 * A plain VALUE wrapping kraft's own handle, for the same reason that
 * one is a value: it owns no allocation and no registry entry, so a
 * caller that dies holding one strands nothing, and the episode it
 * names is driven and retired by the tick regardless of who holds it.
 *
 * WHY IT WRAPS RATHER THAN EXTENDS.  kraftTransferHandle names the
 * episode by `state` + `seq`, which is complete for a singleton but
 * not for a manager: the same manager hosts many states, and a caller
 * that took a handle from group G must be able to ask its question
 * THROUGH the manager without re-deriving which group it meant.  The
 * group id therefore lives HERE, in multiRaft's own wrapper, rather
 * than in kraft's handle — a group is a multi-raft concept and the
 * singleton API has no use for the field. */
typedef struct kraftMultiRaftTransferHandle {
    kraftTransferHandle transfer; /* the episode, verbatim */
    kraftGroupId groupId;         /* WHICH group's raft it belongs to */
    kraftReplicaId targetReplica; /* the id the caller asked for */
} kraftMultiRaftTransferHandle;

/* THE group-scoped transfer WITH ITS HANDLE.
 *
 * IDENTICAL to kraftMultiRaftTransferLeadership in the two things it
 * does itself — the group resolve and the live-voter target walk, both
 * shared verbatim between the forms — and delegating to
 * kraftTransferLeadershipBegin with the episode handle.
 * An act of the group state's owner.
 *
 * `out` (may be NULL) receives the group-scoped handle, ACTIVE only on
 * the two arming statuses (_OK and _REDRIVEN) and carrying the group id
 * so a later Poll routes back to the same state through the manager. */
kraftTransferStatus
kraftMultiRaftTransferLeadershipTry(kraftMultiRaft *mr, kraftGroupId groupId,
                                    kraftReplicaId targetReplica,
                                    kraftMultiRaftTransferHandle *out);

/* Probe an episode named by a group-scoped handle.
 *
 * Routes by the handle's GROUP: the group is re-resolved through the
 * manager and its attached raft is checked against the state the
 * episode was armed on, THEN kraftTransferLeadershipPoll answers.  The
 * check is not ceremony — a handle can outlive the pass that resolved
 * the group, and a group whose raft was detached or re-attached names
 * an episode nobody will ever report on.  That reads _NO_GROUP (the
 * handle is released, because no later poll can do better) and never
 * _IN_PROGRESS, which would park the caller forever.
 *
 * Everything else is kraft's answer verbatim, including the read-only
 * obligation: a lock this poll could not take is _IN_PROGRESS and not a
 * verdict, an expired deadline is REPORTED and never retired here, and
 * a handle naming no episode is a counted no-op answering
 * _SUPERSEDED. */
kraftTransferStatus
kraftMultiRaftTransferLeadershipPoll(kraftMultiRaft *mr,
                                     kraftMultiRaftTransferHandle *h);

/* Drop a group-scoped handle without consuming its outcome.
 * Idempotent, safe on an inactive or NULL handle, frees nothing, and
 * costs the episode nothing. */
void kraftMultiRaftTransferLeadershipAbandon(kraftMultiRaftTransferHandle *h);

/* =========================================================================
 * Load Balancing
 * ========================================================================= */

/* Rebalance pass verdict — what the pass actually saw and did, so a
 * caller can tell the readings of a pass apart: "load balancing
 * disabled" (nothing ran) from, on the HOOK path, the four things a led
 * group can come to — PLACED (`groupsPlaced`: the embedder names this
 * node), MOVED (`transfersInitiated`), OFFERED NO TARGET
 * (`groupsNoTarget`) and NOT ASKED (`groupsNotAsked`).  A verb must pick
 * its retry class from the CAUSE, and only this verdict carries it.
 *
 * THE HOOK PATH'S PARTITION.  With an embedder's begin leg installed
 * (whose Begin answers OK or NOT_ASKED only),
 *
 *   groupsPlaced + groupsNoTarget + transfersInitiated + groupsNotAsked
 *       == groupsLed
 *
 * exactly, every led group counted once at the instant the walk read
 * its role.  With the inline Try (no leg), a Begin status other than OK
 * (REDRIVEN, ALREADY_IN_PROGRESS, a named refusal) is charged to no
 * bucket, so the sum is at most `groupsLed`.
 *
 * `uniqueNodes` and `targetPerNode` are the DESCRIPTOR pass's (no hook)
 * share arithmetic only; on the hook path no share exists and they read
 * 0, which is not a reading. */
typedef struct kraftRebalanceVerdict {
    bool loadBalancingEnabled;
    uint32_t groupsExamined;
    uint32_t uniqueNodes;        /* descriptor pass: distinct replica ids */
    uint64_t transfersInitiated; /* by THIS pass */

    /* GROUPS this pass did not ASK: the Begin never read the group's
     * state — the embedder's begin leg refused the hand-off to the
     * state's owner, or (the inline Try) the state declined to queue.
     *
     * PER GROUP, NOT PER CANDIDATE.  The refusal is about the group's
     * state, so a declined Begin against replica j says nothing about
     * replica j+1 of the same group, and the pass charges the group once
     * and moves on.
     *
     * NOT A FAILURE, AND NOT "already balanced": these groups were
     * skipped, so a pass reporting transfersInitiated == 0 with this
     * non-zero has shed nothing and has NOT proved the node balanced.
     * They are re-visited on the next pass with no state to unwind,
     * because a declined Begin arms nothing. */
    uint32_t groupsNotAsked;

    /* `groupsLed` — the groups this pass found led by this node, from
     * the live roles through the one predicate, on BOTH paths: the hook
     * path's partition total (counted inside its walk), and the
     * descriptor pass's admission count.  Published to
     * `groupsAsLeader` either way.
     *
     * `targetPerNode` — THE DESCRIPTOR PASS'S SHARE ONLY: the share it
     * compared `groupsLed` against (`config.targetLeadersPerNode`, or
     * the derived ceil(groups / distinct replicas) when that is 0).
     * That pass sheds only while `groupsLed > targetPerNode + 1`, so
     *
     *   groupsLed <= targetPerNode + 1   the gate NEVER OPENED — no
     *                                    group was asked, and zero
     *                                    transfers means "this node is
     *                                    within its share", not
     *                                    "nothing was eligible";
     *   groupsLed >  targetPerNode + 1   the gate opened and every led
     *                                    group was walked, so the
     *                                    zeros beside it are readings
     *                                    of the GROUPS.
     *
     * Both are stated whenever the descriptor arithmetic was done, gate
     * open or shut.  On the hook path there is no gate and no share:
     * `targetPerNode` reads 0, and every led group is asked. */
    uint32_t groupsLed;
    uint32_t targetPerNode;

    /* GROUPS THIS PASS ASKED ABOUT AND FOR WHICH THE EMBEDDER'S
     * LEADERSHIP PLACEMENT FUNCTION NAMED NOBODY.
     *
     * The group WAS led by this node, and the placement function
     * answered false: no node it would move the group to is fit to
     * lead it.
     *
     * One reading of `transfersInitiated == 0`, beside the placed
     * reading (`groupsPlaced`) and the not-asked reading
     * (`groupsNotAsked`).  Without it a pass that was OFFERED NO
     * TARGET is indistinguishable from a balanced node.
     *
     * NOT A FAILURE: an honest producer exists (a group whose other
     * authorised members are quiet), and the group is re-visited on the
     * next pass with nothing to unwind, because the pass asked and
     * armed nothing.  Zero whenever no hook is installed: the
     * descriptor walk names a target or exhausts the list, and neither
     * is this reading. */
    uint32_t groupsNoTarget;

    /* GROUPS THIS PASS ASKED ABOUT AND FOR WHICH THE EMBEDDER'S
     * PLACEMENT FUNCTION NAMED THIS NODE: the group is led where the
     * embedder places it, and nothing moves.  Counted apart from
     * `groupsNoTarget` because "placed" and "offered nobody" are
     * opposite answers that both initiate nothing — folded together a
     * balanced node would read as one whose groups have no fit voter.
     * Zero whenever no hook is installed. */
    uint32_t groupsPlaced;
} kraftRebalanceVerdict;

/* Trigger leadership rebalancing across all groups.  `out_verdict` is
 * optional.  The pass runs only when its embedder calls it: nothing in
 * this library rebalances on a timer.
 *
 * WITH A HOOK INSTALLED the pass asks the hook once for EVERY group this
 * node leads and acts on each answer (placed, a target, nobody); with
 * none it runs the descriptor pass's share gate and budget.
 *
 * THE DECISION RUNS ON THE CALLER'S THREAD; THE BEGIN IS THE STATE'S.
 * The pass reads roles and the placement function's answer here, and
 * hands each Begin to the embedder's begin leg when one is installed
 * (kraftMultiRaftLeadershipBeginCb — the leg that carries it to the
 * state's owner), else to kraftMultiRaftTransferLeadershipTry inline,
 * which is correct only where the caller IS every state's owner.  A
 * group whose Begin was not asked is skipped and counted
 * (`groupsNotAsked`), never waited on. */
void kraftMultiRaftRebalance(kraftMultiRaft *mr,
                             kraftRebalanceVerdict *out_verdict);

/* =========================================================================
 * Query Functions
 * ========================================================================= */

/* Get total group count */
uint32_t kraftMultiRaftGroupCount(const kraftMultiRaft *mr);

/* Get all group IDs */
uint32_t kraftMultiRaftGetGroupIds(const kraftMultiRaft *mr,
                                   kraftGroupId *groupIds, uint32_t maxGroups);

/* =========================================================================
 * Callbacks
 * ========================================================================= */

/* Install the leadership PLACEMENT delegation on THIS manager (both
 * halves and their shared ctx; any of them may be NULL, and all-NULL
 * restores the descriptor walk exactly).  Stored in the struct, so two
 * managers in one process never read each other's — see the typedefs
 * beside the struct for why that matters.
 *
 * Install it BEFORE any group is created.  A rebalance pass is the only
 * reader and it runs on the caller's own thread, so there is no
 * publication protocol here beyond "set it while nothing is
 * rebalancing". */
void kraftMultiRaftSetLeadershipTargetHook(
    kraftMultiRaft *mr, kraftMultiRaftLeadershipTargetCb target,
    kraftMultiRaftLeadershipTargetResultCb result,
    kraftMultiRaftLeadershipBeginCb begin, void *ctx);

#endif /* KRAFT_MULTI_RAFT_H */
