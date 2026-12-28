#ifndef KRAFT_RPC_H
#define KRAFT_RPC_H

#include "kraft.h"

/* THE role accessors.  `consensus.role` is read from every thread
 * class in the process and written by one, so these two inlines are
 * the single place the load's order is decided: ACQUIRE for a test,
 * pairing with BECOME's release below, so a reader that sees the new
 * role also sees everything the transition published before it — the
 * term above all.  Every role TEST in kraft and in the embedder goes
 * through the four predicates; a bare `->consensus.role ==` comparison
 * is a site that escaped this contract.  Rendering the role into a log
 * line or a STATS row is the one exception and takes the relaxed
 * form, because a gauge needs a recent value and no edge. */
static inline kraftRole kraftNodeRoleAcquire(const kraftNode *node) {
    kraftNode *n = (kraftNode *)node;
    return atomic_load_explicit(&n->consensus.role, memory_order_acquire);
}

static inline kraftRole kraftNodeRoleRelaxed(const kraftNode *node) {
    kraftNode *n = (kraftNode *)node;
    return atomic_load_explicit(&n->consensus.role, memory_order_relaxed);
}

#define IS_FOLLOWER(node) (kraftNodeRoleAcquire(node) == KRAFT_FOLLOWER)
#define IS_CANDIDATE(node) (kraftNodeRoleAcquire(node) == KRAFT_CANDIDATE)
#define IS_LEADER(node) (kraftNodeRoleAcquire(node) == KRAFT_LEADER)
#define IS_PRE_CANDIDATE(node)                                                 \
    (kraftNodeRoleAcquire(node) == KRAFT_PRE_CANDIDATE)

/* ROLE becomes KRAFT_[ROLE] due to the '##' concatentation operator.
 *
 * THE ONLY WRITER of `consensus.role`, and the store is RELEASE and is
 * the LAST act of whatever transition reaches it: the term adoption,
 * the leader NULLing and the timer moves all precede it, so a reader's
 * acquire of the new role publishes them.  A transition that also
 * changes the term must therefore store the term BEFORE calling this,
 * never after — the reverse order lets a reader pair a new role with a
 * term the node no longer holds, which is the one pairing
 * kraftConsensusSnapshot exists to make impossible. */
#define BECOME(ROLE, node)                                                     \
    do {                                                                       \
        assert(KRAFT_##ROLE != kraftNodeRoleRelaxed(node));                    \
        D("\tCONVERTING from %s to %s",                                        \
          kraftRoles[kraftNodeRoleRelaxed(node)], #ROLE);                      \
        atomic_store_explicit(&(node)->consensus.role, KRAFT_##ROLE,           \
                              memory_order_release);                           \
    } while (0)

#define MIN(X, Y) ((X) < (Y) ? (X) : (Y))
#define MAJORITY(X) (((X) / 2) + 1)

#define kraftErrorReply(code) kraftErrorReplyFloor((code), 0)

/* A log-match refusal naming an INSTALL FLOOR (kraftRpcReplyError): the
 * covered index the refuser's repair needs, because entries cannot make
 * it a serving member again — a SEAT's bound, or a committed conflict's
 * divergence index.  Every other refusal names 0. */
#define kraftErrorReplyFloor(code, installFloor)                               \
    do {                                                                       \
        D("REPLYING ERROR");                                                   \
        *(status) = (code);                                                    \
        kraftRpcReplyError(state, (code), rpc, (installFloor));                \
        return false;                                                          \
    } while (0)

#define kraftOK()                                                              \
    do {                                                                       \
        *(status) = KRAFT_RPC_STATUS_OK;                                       \
        return true;                                                           \
    } while (0)

#define kraftOKReply(cmd)                                                      \
    do {                                                                       \
        *(status) = KRAFT_RPC_STATUS_OK;                                       \
        D("Sending ok reply...");                                              \
        kraftRpcReplyNoBody(state, (cmd), rpc);                                \
        return true;                                                           \
    } while (0)

/* THE ONE non-blocking acquire of `state->logReadLock` — the one kraft
 * state mutex left, held by the committed-entry readers off the owner.
 *
 * The three outcomes of pthread_mutex_trylock are three DIFFERENT facts,
 * and collapsing them would let an unconstructed state (zero-filled
 * mutex, EINVAL on every acquire) present as an eternally busy one:
 *
 *   TAKEN       — rc == 0; the caller holds the lock and must unlock.
 *   WOULD_BLOCK — rc == EBUSY; another thread holds it RIGHT NOW.
 *                 The caller's own deadline policy applies.
 *   INVALID     — any other rc; the mutex is not usable at all.  The
 *                 helper logs [KRAFT-INTEGRITY] and notes NO submit
 *                 refusal class — nothing on the log-read path is a
 *                 submit; the caller maps it to a refusal of its OWN,
 *                 never to WOULD_BLOCK, and must not retry.
 *
 * `out_errno` (may be NULL) receives the raw trylock return.
 *
 * PRECONDITION: none.  A NULL state answers INVALID with errno EINVAL. */
typedef enum kraftLogReadLockTryResult {
    KRAFT_LOG_READ_LOCK_TAKEN = 0,
    KRAFT_LOG_READ_LOCK_WOULD_BLOCK,
    KRAFT_LOG_READ_LOCK_INVALID,
} kraftLogReadLockTryResult;

kraftLogReadLockTryResult kraftLogReadLockTry(kraftState *state,
                                              int *out_errno);

/* THE REPLICATION SET FAMILY — AppendEntries fan-out and catch-up: the
 * UNION of the sets returned, which stays C_old u C_new until a
 * JOINT_CONSENSUS_END commits so a departing member still receives it.
 * Writes NULL into the unused slot and returns the live slot count.  Its
 * consumers run on the leader's own send path.
 *
 * THERE IS NO LIVE-CONTAINER QUORUM FAMILY ANY MORE.  Every quorum
 * question — commit counting, readIndex confirmation, the reachability
 * survey, the self-retire cover, the sole-voter self-commit — reads
 * `kraftQuorumViewSets` over a HELD published view, so the phase, the
 * denominators and the rows a numerator is folded over come from ONE
 * object built at ONE instant. */
uint32_t kraftReplicationNodeSets(kraftState *state, kraftNodes *out[2]);

/* One visit per peer of the replication sets (rpc.c, the walk the
 * broadcast and the commit notice share).  `inOld` / `inNew` name the
 * sets that hold the peer; a role is read only in a run the peer is in.
 * Self is visited too; a peer walk skips it in its visitor.  The caller
 * holds the node readers (KRAFT_NODE_READERS_HOLD) once around the walk,
 * whatever thread it runs on (the contract at the definition). */
typedef void (*kraftReplicationNodeVisit)(kraftState *state, kraftNode *node,
                                          bool inOld, bool inNew, void *ctx);
void kraftReplicationForEachNode(kraftState *state,
                                 kraftReplicationNodeVisit visit, void *ctx);

/* THE BOUNDED LOG'S LIVE-MEMBER FENCE: the lowest index a live member
 * this leader is feeding still needs, so the embedder's cut keeps it: a
 * cut at or below the fence never passes a fed member's match, hence
 * never the batch in flight shipped from it.  Over the replication sets (C_old
 * u C_new until a JOINT_CONSENSUS_END commits, learners included — the drain's
 * walk), for every peer m:
 *   - m is excluded unless LIVE: heard within the followers' election
 *     lower bound (kraftElectionTimeoutMinMs), the one silence judgement
 *     check-quorum and the in-flight backstop already read, taken from
 *     the walked node's own stamp with kraftNodeSilenceMs's arithmetic;
 *     a peer never heard from is silent.  ONE PEER IS NOT ASKED: one
 *     whose slot holds a SHIPPING or ARMED install.  Its payload is on the link
 * and a peer answers no frame while a long transfer's chunks drain ahead of the
 * heartbeats queued behind them, so its silence there says nothing about it; it
 * is held until its slot retires (its own answer, its loss on the link, its
 * record's reset) or the sets drop it;
 *   - p(m) = installMinCovered while its slot holds an install, RESERVED
 *     or ARMED: the producer covers at least that floor, and an ARMED
 *     payload is fixed at a covered index at or above it, so a cut at or
 *     below it keeps every entry the installed member is fed next and
 *     its INSTALL_OK credits a position this log holds.  A RESERVED
 *     install is held as a SHIPPING or ARMED one is: a cut between the
 * production's read of its floor and its READY answer would pass the covered
 * index and owe the member another install for as long as a production takes.
 * A RESERVED fence is released by its producer's answer
 *     (kraftLeaderInstallAnswered), its record's reset or its peer's
 *     silence: the silence reads the PEER, never the producer, so a
 *     producer that never answers holds the fence while its peer is
 *     heard;
 *   - otherwise m is excluded when it is OWED an install
 *     (kraftSnapshotNodeNeedsSnapshot: a reported floor, or a next index
 *     at or below this log's bound) — entries cannot feed it, so holding
 *     the log for it buys nothing;
 *   - otherwise p(m) = matchIndex.
 * Answers min p(m), or KRAFT_LEADER_CUT_FENCE_NONE when no peer
 * qualifies or the state does not lead.  0 is a legitimate fence — a live
 * peer at match 0 (a fresh stint, an observed restart, a learner before
 * its first OK) holds the cut at nothing — which is why none is not 0.
 * UNCAPPED: the embedder bounds what it retains for the fence.  It MUST
 * when it parks productions or ships installs to peers that can stop: an
 * install holder (a RESERVED one whose producer never answers, an ARMED
 * one whose peer never answers) holds the fence at its covered floor with
 * no bound of this library's own.
 *
 * THE MODE.  KRAFT_LEADER_CUT_FENCE_LIVE is the rule above, the data
 * groups' fence, which excludes a peer never heard from as silent.
 * KRAFT_LEADER_CUT_FENCE_ALL_MEMBERS drops the SILENCE test: every voter
 * of the replication sets counts heard or not, and a learner counts once
 * this leader has heard from it.  A voter was fed to be promoted, or
 * seated by genesis, so it may hold entries this leader's record cannot
 * see: a stopped voter holds the fence at its match whichever process
 * leads, and is fed on return.  A learner never heard from holds no
 * fence: its last-contact stamp is written only by a frame it sent, and
 * when it first answers its mismatch walks `nextIndex` back,
 * `kraftSnapshotNodeNeedsSnapshot` turns true, and the embedder's install
 * door covers it.  This walk EXCLUDES a RESERVED install, as it does an
 * owed one: an embedder may raise from it the very floor a parked
 * production waits on, and a RESERVED install counted at its covered
 * floor would hold that floor below the production's need.  The
 * owed-install exclusion and the ARMED covered floor stand — the fence
 * for a group whose members are fed, never re-hosted, while they stay
 * in the sets.
 *
 * ON THE GROUP'S OWNER ONLY.  The slot's four words
 * (catchupInFlightSinceMs, installMinCovered, installRequest, shipId — read
 * through kraftLeaderSlotStateOf) and installFloor are plain owner
 * fields, written by the drive, by the producer's answer
 * (kraftLeaderInstallAnswered) and by the reply arms, all of which run
 * in the owner's program order (the transport loop
 * routes every inbound frame to its group's owner and processes none);
 * matchIndex is loaded ACQUIRE.  The entry is checked
 * (kraftStateOwnerNoteEntry): an off-owner caller is counted on
 * kraftOffOwnerEntryTotal (MUST STAY ZERO) and asserted in a build with
 * assertions.  The walk holds the node readers itself. */
#define KRAFT_LEADER_CUT_FENCE_NONE UINT64_MAX
typedef enum kraftLeaderCutFenceMode {
    KRAFT_LEADER_CUT_FENCE_LIVE = 0,
    KRAFT_LEADER_CUT_FENCE_ALL_MEMBERS,
} kraftLeaderCutFenceMode;
/* `out_holder` (may be NULL) receives the node id of the peer the fence
 * is read at — the member that holds it — or 0 when none qualifies. */
uint64_t kraftLeaderCutFenceIndex(kraftState *state,
                                  kraftLeaderCutFenceMode mode,
                                  kraftNodeId *out_holder);

/* WHICH SETS QUORUM READS, asked of a PUBLISHED VIEW instead of a live
 * state — the same three-phase rule, in the same file, so there is no
 * second place where "which sets must agree" is written down.
 *
 * A reader that needs the sets as VALUES (an off-thread fold over the
 * configuration: the membership-view digest, a render, a predicate)
 * cannot call `kraftQuorumNodeSets` — that hands back `kraftNodes *`
 * interior pointers into the live containers, and reading the phase
 * from one instant and the containers from another is precisely the
 * straddle the view exists to remove.  This answers the phase question
 * from the SAME view object the rows come from.
 *
 * Rows in a view are the C_old run (`oldCount` of them) followed by the
 * C_new run (`newCount`), so the shape below selects runs by index and
 * needs no membership test. */
typedef enum kraftQuorumViewShape {
    KRAFT_QUORUM_VIEW_BASELINE = 0, /* one set: the C_old run */
    KRAFT_QUORUM_VIEW_JOINT,        /* two sets: C_old AND C_new */
    KRAFT_QUORUM_VIEW_NEW,          /* one set: the C_new run */
} kraftQuorumViewShape;

kraftQuorumViewShape
kraftQuorumViewShapeOf(const struct kraftMembershipView *view);

/* ONE RUN OF A HELD VIEW: the rows a quorum fold counts over, and the
 * count that is their denominator, from ONE object.  `rows` points
 * into the held view's `members[]`, so a run is valid exactly as long
 * as the hold that produced it.  A fold that needs the LIVE node behind
 * a row (its matchIndex, its contact stamp, its echoed send stamp)
 * resolves it through `kraftMembershipRowNode` under the same hold —
 * rows stay values, nothing escapes, and a row whose node has left the
 * live sets resolves to NULL, which every fold counts as "not". */
typedef struct kraftQuorumViewRun {
    const struct kraftMembershipMember *rows;
    uint32_t count;
} kraftQuorumViewRun;

/* WHICH RUNS QUORUM READS, and their rows, from ONE held view —
 * `kraftQuorumViewShapeOf` with the rows attached.  Every run returned
 * must independently hold a majority.  Writes an empty run into unused
 * slots and returns the live slot count.
 *
 * A JOINT view is TWO runs, always.  A configuration entry's members are
 * seated in the one section that opens its window, so no view is ever
 * published with C_new partly seated; a JOINT view whose NEW run is
 * empty is a START this state could not name (the fold's refusal), and
 * an empty run approves nothing.  A NULL view — a state that has
 * published nothing — is one EMPTY run, so a fold over it approves
 * nothing. */
uint32_t kraftQuorumViewSets(const struct kraftMembershipView *view,
                             kraftQuorumViewRun out[2]);

/* WHICH RUNS THE EVERY-VOTER RULE READS, from the same held view: the
 * voter prefixes of every configuration the latest COMMITTED entry may
 * still be.  JOINT and NEW are both runs, OLD first: the END's swap rides
 * its commit, so until it runs the committed configuration is still the
 * joint one and a voter the round removes is a voter of it.  BASELINE is
 * OLD alone.  The empty-run and NULL-view answers are
 * kraftQuorumViewSets' own. */
uint32_t kraftEveryVoterViewSets(const struct kraftMembershipView *view,
                                 kraftQuorumViewRun out[2]);

/* IS THIS NODE THE WHOLE QUORUM: every run the published view names holds
 * exactly one voter, and that voter is this node.  The predicate behind
 * the leader's inline self-commit — a run with more than one voter never
 * self-commits; runs that are each this node alone (one run, or the two
 * voter prefixes of a learner-only round on a sole voter) always may
 * (proof at the definition, rpc.c).  Opens and closes its own hold. */
bool kraftQuorumViewSoleVoter(kraftState *state);

/* Node Change Manipulation APIs */

/* Apply the configuration transition an entry carries, if it carries
 * one.  `idx` and `entryTerm` are THAT ENTRY'S OWN (index, term) — the
 * pair every caller already holds, and the pair the state records as
 * its configuration epoch (see kraftViewConfigEpoch in kraft.h).
 *
 * entryTerm is the term the entry was APPENDED UNDER, never the
 * receiver's current term: the epoch names a log entry so that two
 * nodes holding the same entry declare the same epoch, and a receiver's
 * live term is a property of the receiver, not of the entry.  On the
 * leader that is the append term (which one-writer-per-term pins to the
 * leader's own stint), on a follower the term carried in the
 * AppendEntries batch, and at boot the term the log row itself holds.
 *
 * THE FOLD READS BEFORE IT MUTATES.  Every store read an arm makes (the
 * END arm's START probe and END-range probe, the START arm's orphan
 * probe) runs before that arm's first mutation, so KVIDX_OK means the
 * fold ran whole and any other code means the read FAILED and the
 * configuration, the window indices and the undo journal stand exactly
 * as before the entry: no revert, no transition, no widow count.  The
 * caller then takes its own refusal arm for the entry (the follower's
 * append-failure arm, the leader's aborted bracket, the boot's named
 * refusal).  A digest read whose vouch failed answers 0, "not stated",
 * and is no failure here. */
[[nodiscard]] kvidxError
kraftRpcJointConsensusFold(kraftState *state, kraftRpcUniqueIndex idx,
                           kraftTerm entryTerm, kraftStorageCmd cmd,
                           uint8_t *entry, uint32_t entryLen);
/* SEAT A CONFIGURATION ENTRY'S MEMBERS into NODES_NEW, whole or not at
 * all, in one membership section (THE ENTRY IS THE ELECTORATE, rpc.c),
 * then call the embedder's connectOutbound once per record.  The arms
 * of kraftRpcJointConsensusFold seat inside their own section;
 * this is the same seat for a caller holding none.  True when every
 * member is seated; false when the entry was refused by name and
 * counted (kraftConfigPayloadRefusedTotal), NODES_NEW left empty. */
bool kraftRpcJointConsensusBegin(kraftState *state, uint8_t *entry,
                                 uint32_t entryLen);

/* Perform the OLD+NEW -> NEW step's FIELD half: swap NODES_NEW into
 * NODES_OLD as the new baseline, promote self voter-eligibility when the
 * baseline names self, and clear both joint indices.  Returns false when
 * the structural empty-NODES_NEW refusal fired (nothing was mutated).
 *
 * TWO CALLERS, both in rpc.c: the open END phase's take-and-swap
 * section (reached from kraftRpcConfigUndoDiscardCommitted at the END's
 * commit, from the next round's START, from the boot reconstruction's
 * tail and from the self-removed fold), and the transition of an END
 * already committed at its fold.  Both halves of the END — this swap and the
 * irrevocable effects (peer GOAWAY, notify_self_removed, the removed
 * leader's step-down and its timer stops) — run there, in that order,
 * for EVERY role: Ongaro §4.2.2 places the removed leader's step-down
 * after C_new commits, and the swap is what narrows the AppendEntries
 * fan-out, which must not happen while a departing member still needs
 * the END and its commit.  Between the END's append and
 * its commit the majority rule already reads C_new — jointConsensus-
 * EndIndex names that phase — so deferring the swap changes no quorum,
 * only who still receives frames. */
bool kraftRpcJointConsensusFinalize(kraftState *state);

/* Is the log entry at `idx` a JOINT_CONSENSUS_START?  The
 * discriminator that separates a joint window orphaned by a log
 * removal from a genuine two-rounds-open corruption, and the
 * physical-presence half of the END re-emit's idempotency proof.
 * KVIDX_OK when it is, KVIDX_ERROR_NOT_FOUND when the log holds no START
 * there (no row, or another command), else the read's failure class:
 * a failed read is never "no START", and its caller refuses this
 * attempt.  Takes logReadLock internally — never call it holding that
 * lock. */
[[nodiscard]] kvidxError
kraftLogReadHoldsConfigStartAt(kraftState *state, kraftRpcUniqueIndex idx);

/* Does a JOINT_CONSENSUS_END sit anywhere in (afterIdx, throughIdx]?
 * `throughIdx` 0 means "through the log's max index".  Two callers, one
 * scan: the joint-END producer's durable uniqueness probe (unbounded —
 * "does this round already have an END") and the END apply arm's
 * duplicate discriminator (bounded by the arriving entry's own index —
 * "was this round already ended below me").  `outFoundIdx` (may be
 * NULL) receives the LOWEST such END's index, so both callers' own
 * diagnostics NAME the entry they found rather than assert that one
 * exists.  Written 0 whenever the answer is not KVIDX_OK.  KVIDX_OK when
 * an END sits there, KVIDX_ERROR_NOT_FOUND when every row of the range
 * was read and none is an END, else the failure class of the first read
 * that failed: a failed row is never "no END".  Takes logReadLock
 * internally — never call it holding that lock. */
[[nodiscard]] kvidxError kraftLogReadHoldsJointEndInRange(
    kraftState *state, kraftRpcUniqueIndex afterIdx,
    kraftRpcUniqueIndex throughIdx, kraftRpcUniqueIndex *outFoundIdx);

/* Does the range [fromIndex, max] hold a configuration row whose
 * transition the undo journal cannot take back — a WHOLE entry
 * (CONFIG_GENESIS, CONFIG_FORCED), which keeps no record by design, or a
 * round row (START, END) with no record, whose effect came from a
 * re-fold, was superseded by a forced override, or was completed
 * without its commit in the log (configUndoCompleteOpenEndPhase, which
 * releases the record with the swap)?  Asked by a
 * log-removal site BEFORE it removes the range; when true, the site
 * re-folds the prefix that remains (kraftRpcConfigRefoldReadFrom).
 * KVIDX_OK with `*owed` the answer when every row of the range was read;
 * else the read's failure class with `*owed` untouched: a failed row is
 * never "no refold owed", and the removal is refused.  Takes logReadLock
 * and the membership read section internally, one at a time — never
 * call it holding either. */
[[nodiscard]] kvidxError
kraftLogReadRemovalNeedsRefold(kraftState *state, kraftRpcUniqueIndex fromIndex,
                               bool *owed);

/* THE PREFIX RE-FOLD after a removal took a configuration row the
 * journal does not hold.  Called at the removal site AFTER the undo journal's
 * rollback and AFTER the rows at or above `fromIndex` are gone, BEFORE
 * any replacement entry is re-appended, so the replacement's own fold
 * lands on the configuration of the log that remains.  Establishes the
 * same invariant the rollback does for a round: after the removal, the
 * in-memory membership is the fold of the surviving log.  Runs no
 * irrevocable effect (no GOAWAY, no self-removal notice): it reads the
 * configuration the surviving prefix ends on and folds it whole; when no
 * configuration row survives above the snapshot bound, the base is the
 * bound's recorded configuration (the seat's own fold), then the rows
 * above it.
 *
 * KVIDX_OK when the configuration is the fold of the surviving log;
 * otherwise the failed read's code (or KVIDX_ERROR_CORRUPT for a log
 * fact a whole log never shows: an END naming a START the log lacks, a
 * START over a START), with the configuration left as the removal found
 * it.  Its callers latch the state on a failure
 * (`configRefoldOwedFrom`, kraft.h). */
[[nodiscard]] kvidxError
kraftRpcConfigRefoldReadFrom(kraftState *state, kraftRpcUniqueIndex fromIndex);

/* THE CONFIGURATION LATCH (kraft.h, `configRefoldOwedFrom`;
 * INV-EACH-LATCH-RELEASED-BY-ITS-OWN-DERIVATION).  All on the owner.
 *
 * Owe — the one raise: the configuration is owed a re-derivation from
 *   `from` (the lowest is kept), named once on the integrity channel with
 *   the failed read's class.
 * FoldJournaled — did the fold of the configuration row at `idx` leave a
 *   journal record the undo can take back?  False for a whole entry
 *   (GENESIS, FORCED) and a round row with no record; true otherwise.  A
 *   memory read: the follower's batch computes its refold-owed local from
 *   it, reading no store.
 * ForwardRefoldReadFrom — fold every configuration row the store holds in
 *   [from, tail], read back in index order, through the append path's
 *   fold, on the configuration the caller's rollback left: what restores
 *   the fold of a suffix an abort brought back.
 * RederiveReadFrom — the three statements: the rollback from `from`, the
 *   prefix refold when `refold`, the forward re-fold; KVIDX_OK when every
 *   read answered, else the first failure's code.
 * RefoldDrive — the drivers' body (a refused AppendEntries, both campaign
 *   entries): only while f > 0, the re-derivation from f with the refold;
 *   on KVIDX_OK f is stored 0 (released) and true is answered; on a
 *   failure f stands and false is answered.  True too when no
 *   configuration latch stands.  It never touches `logChain.lost`. */
void kraftStateConfigRefoldOwe(kraftState *state, kraftRpcUniqueIndex from,
                               kvidxError why);
bool kraftRpcConfigFoldJournaled(kraftState *state, kraftRpcUniqueIndex idx,
                                 kraftStorageCmd cmd);
[[nodiscard]] kvidxError
kraftRpcConfigForwardRefoldReadFrom(kraftState *state,
                                    kraftRpcUniqueIndex from);
[[nodiscard]] kvidxError
kraftStateConfigRederiveReadFrom(kraftState *state, kraftRpcUniqueIndex from,
                                 bool refold);
bool kraftStateConfigRefoldDrive(kraftState *state);

/* Undo journal for applied-but-uncommitted config transitions (the
 * kraftConfigUndo contract in kraft.h).
 *
 * RollbackFrom: called at a log-removal site with the lowest index the
 * removal will delete, BEFORE the replacement entry is re-appended.
 * Pops every record at or above that index in DESCENDING order and
 * applies its inverse, so the live membership becomes the fold over the
 * post-truncation log.  Every journaled record inverts a transition
 * whose swap has not run; a removed row with no record is the prefix
 * re-fold's (kraftLogReadRemovalNeedsRefold).
 *
 * DiscardCommitted: called from the commit funnel.  Records at or below
 * commitIndex describe transitions that can never be truncated (every
 * removed index is strictly above commitIndex), so the committed START
 * records are dropped in ASCENDING order; then, when commitIndex has
 * reached the open phase's END, the phase is completed: the OLD<-NEW
 * swap and the take of the END's record in one section, then its
 * irrevocable effects.  A swap that is refused takes nothing.
 *
 * Free: teardown release; runs no deferred effects. */
void kraftRpcConfigUndoRollbackFrom(kraftState *state,
                                    kraftRpcUniqueIndex fromIndex);
void kraftRpcConfigUndoDiscardCommitted(kraftState *state);

/* UNIT-RUNNER SEAM: called once per completed END phase, after the
 * section that swaps and takes the END's record and before the
 * departures, inside the reader hold that spans both.  It fires on
 * EVERY producer of a completion (the END's commit, the next round's
 * START, the boot reconstruction's tail, the self-removed fold), with
 * the taken record or a synthetic one when none was journaled.  NULL
 * (the default) calls nothing.  Exists so the runner can retire a
 * survivor in exactly the gap the hold protects. */
typedef void (*kraftConfigUndoAfterTakeSeam)(kraftState *state,
                                             const kraftConfigUndo *rec);
void kraftRpcConfigUndoAfterTakeSeamSet(kraftConfigUndoAfterTakeSeam seam);

/* UNIT-RUNNER SEAM, the capture side's twin of the one above: called once
 * per END arm that captured a C_old list, immediately after the section
 * that captured it CLOSES — the first instant another mutator can act —
 * and before a due commit transition runs, inside the reader hold the arm
 * entered before the capture.  `dueNow` names the arm: true when the END
 * was already committed and the record is the arm's local, false when the
 * journal owns it (or the push failed).  The record itself is never
 * handed over, because on the journaled arm it is the journal's.  NULL
 * (the default) calls nothing. */
typedef void (*kraftConfigUndoAfterCaptureSeam)(kraftState *state,
                                                kraftRpcUniqueIndex endIndex,
                                                bool dueNow);
void kraftRpcConfigUndoAfterCaptureSeamSet(
    kraftConfigUndoAfterCaptureSeam seam);

/* CLOSE AN OPEN END PHASE THAT REMOVES SELF, on evidence from OUTSIDE
 * the log.
 *
 * The END's commit transition is the ONE producer of a removed member's
 * retirement, and it fires on that member's OWN commit of the END — a
 * fact carried to it by exactly one frame, the leader's farewell.  When
 * that frame never arrives (the member was down for the round, the leg
 * died, or the leader's own log could not anchor a frame for it), the
 * member keeps the END appended and uncommitted for the life of the
 * process: its baseline still names itself, `replica_count` stays at the
 * pre-round number, the joint phase never closes and its view stays
 * NON-CANONICAL.  An embedder-level backstop that only stops the node
 * CAMPAIGNING leaves exactly that half-state standing.
 *
 * This is the other half.  Call it with independent proof that the
 * configuration excluding self is COMMITTED — e.g. ONE voter's
 * NOT_A_MEMBER answer carrying the epoch of its own committed
 * configuration entry, newer than this state's epoch, or older and
 * absent from this state's log, or older under a committed term above
 * this state's own epoch's term, or equal to it with this state's own
 * digest there (kraftStateExcludedByRefusal) — and the state performs
 * the SAME transition a delivered commit would: the
 * OLD<-NEW swap, the departing-member effects, notify_self_removed, the
 * step-down and the timer stops.  There is no half state and no second
 * code path, which is the point: a retirement reached two ways must
 * leave one membership.
 *
 * REFUSES, changing nothing, when there is no open END phase, or when
 * the open round's C_new still names self — there the caller's evidence
 * and this node's log disagree and the log's own re-drive is the right
 * resolver.  The END's undo record is RELEASED with the swap, as at
 * every completion (the commit is proved outside the log): a later
 * removal of that entry re-folds the surviving log.  Returns true iff
 * the swap ran.
 *
 * Thread discipline: same as every other caller of the commit funnel —
 * the transition's irrevocable half must not run under the membership
 * section, and this function takes none of its own. */
bool kraftRpcCompleteOpenEndPhaseSelfRemoved(kraftState *state);
void kraftRpcConfigUndoFree(kraftState *state);

/* Scrub `node` out of every journal record that names it.  Called from
 * the node-detach funnel so a record's copied C_old list can never
 * outlive a node another path retired — otherwise the END's commit
 * transition would address a freed node. */
void kraftRpcConfigUndoForgetNode(kraftState *state, kraftNode *node);

/* Boot membership reconstruction.  The joint-consensus membership state
 * (jointConsensusStartIndex, NODES_OLD/NEW) is in-memory only; a restart
 * loses it and the append-time transition handler never re-fires on a
 * log re-populated from disk.  Walk this state's whole persisted log
 * (snapshot boundary → max index) and re-run every JOINT_CONSENSUS_
 * {START,END} transition in index order, so the node comes up with the
 * membership its committed log ordered — finalized when the log ends on
 * a complete pair, or INSIDE the joint window (round resumes) when the
 * log ends between a START and its END.  Call once per kraftState during
 * boot, on the embedder's persist-init thread with the apply gate still
 * closed (the fold seats in-memory kraftNodes itself, and the embedder's
 * connectOutbound hook only re-arms its transport, so there is no
 * loop-thread race), AFTER the applied and commit seeds: an entry at or
 * below the seeded commit folds as committed (no undo record; an END's
 * transition runs at its position), so a fold run before them journals
 * committed rounds as revertible.  Called by kraftStateBoot; an
 * embedder calls kraftStateBoot.  A log with no config entries is a
 * clean no-op (singleton / genesis membership).  KVIDX_OK when the fold
 * ran over every row; else the code of the first read that failed (the
 * max, a row, a fold's probe, or on a standalone state a row missing
 * inside the range) or NOMEM for a configuration copy, the fold stopped
 * there: the boot refuses by name, never boots with a
 * configuration folded past a row it could not read. */
[[nodiscard]] kvidxError
kraftReconstructMembershipReadFromLog(kraftState *state);

/* THE CONFIGURATION PAYLOAD PARSER (kraft.h, kraftMemberRecord, states
 * the layout).  Validates the WHOLE payload — N >= 1 member records,
 * then zero or one trailing unsigned — and only then visits each
 * record in order through `visit` (NULL to validate alone; a visitor
 * returning false stops the walk).  Returns false, having visited
 * nothing, when the payload is not whole records.  `outMembers`,
 * `outHasTrailer` and `outTrailer` (each optional) report the shape. */
typedef bool (*kraftConfigMemberVisit)(void *ud,
                                       const kraftMemberRecord *record);
bool kraftConfigPayloadParse(const uint8_t *bytes, size_t len,
                             size_t *outMembers, bool *outHasTrailer,
                             uint64_t *outTrailer, kraftConfigMemberVisit visit,
                             void *ud);

/* A JOINT_CONSENSUS_START payload: the records in the order given, no
 * trailer.  Caller frees with flexFree; NULL on allocation failure or
 * when `count` is 0. */
flex *kraftConfigPayloadBuild(const kraftMemberRecord *members, size_t count);

/* THE FORCED ROW — the body of a KRAFT_STORAGE_CMD_CONFIG_FORCED entry
 * (contract at THE FORCED CONFIGURATION ENTRY below).  ONE flex:
 *
 *   [bytes CONFIGURATION]  the forced configuration, member records
 *                          exactly as kraftConfigPayloadBuild writes
 *                          them, no trailer, carried as one element;
 *   then zero or more LEFT-OUT triples, one per member of the forcer's
 *   baseline that CONFIGURATION does not name:
 *   [unsigned node id][bytes address][unsigned port].
 *
 * The entry states BOTH halves of the operator's act — who stays and who
 * was put out — so every log that holds it reads one left-out set,
 * whatever baseline each node held when it appended the entry (a node
 * that saw a round's END commit before the entry holds another baseline
 * than one that did not).  The address is the left-out member's seated
 * client address ("" when its seat carries none) and the port its seated
 * port; the id is nonzero.
 *
 * kraftForcedRowBuild answers NULL on an allocation failure, an empty
 * CONFIGURATION or a triple with id 0; the caller frees with flexFree.
 * kraftForcedRowRead validates the WHOLE row before reporting anything —
 * a CONFIGURATION that does not parse as whole member records with no
 * trailer, a tail that is not whole triples, an id of 0 or a port above
 * 65535 refuses the row, and so does a body of bare member records (the
 * shape before the row carried its left-out set) — then reports the
 * borrowed CONFIGURATION bytes and visits each triple in order (a
 * visitor returning false stops the walk; the row still reads true). */
typedef struct kraftForcedLeftOut {
    uint64_t nodeId;
    char address[KRAFT_INET6_ADDRSTRLEN];
    uint16_t port;
} kraftForcedLeftOut;
typedef bool (*kraftForcedLeftOutVisit)(void *ud,
                                        const kraftForcedLeftOut *leftOut);
flex *kraftForcedRowBuild(const uint8_t *configuration, size_t configurationLen,
                          const kraftForcedLeftOut *leftOut, size_t count);
bool kraftForcedRowRead(const uint8_t *row, size_t len,
                        const uint8_t **outConfiguration,
                        size_t *outConfigurationLen, size_t *outLeftOut,
                        kraftForcedLeftOutVisit visit, void *ud);

/* ════════════════════════════════════════════════════════════════════
 * THE SNAPSHOT BOUND — ONE DURABLE RECORD, SEAT OR CUT (kraft.h,
 * kraftSnapshotBound and kraftSnapshotBoundShape)
 *
 * A state may delete its log's prefix — a removed member its whole copy
 * of the group (a SEAT), a member its prefix behind its own durable store
 * floor (a CUT) — but never the facts a quorum computation rests on (Raft
 * Figure 2: currentTerm, votedFor, log[]).  The bound keeps them: the
 * (index, term) the prefix reached and the configuration in effect
 * there.  These calls are its captures, its seat, its durable write, its
 * restore, the truncation that writes it and the readers of "the entry
 * before" and "the last entry", which read the bound where the body
 * stops.
 * ==================================================================== */

/* READ the SEAT bound a removed member's own log supports, as a value
 * (`out->config` zmalloc'd; release with kraftSnapshotBoundRelease;
 * `out->shape` SEAT):
 *   - the cut is the commit index, raised to the END the state's closed
 *     view names when that END lies above it (a removal fold taken on a
 *     NOT_A_MEMBER refusal's committed excluding epoch,
 *     kraftRpcCompleteOpenEndPhaseSelfRemoved), a SEAT that attests
 *     nothing;
 *   - the term is the log row's at the cut;
 *   - the configuration is the last configuration row at or below the
 *     cut and above the standing bound — a whole row's own members at its
 *     epoch, an END's round's START members at the END's epoch — or the
 *     standing bound's own record when the body holds none there;
 *   - the epoch's digest comes with it: the published chain at that row,
 *     or the standing record's `epochDigest`.
 * NEVER REGRESSES: a state whose standing bound (either shape) is at or
 * above the cut answers that bound from its own record, as a SEAT.
 * False — nothing allocated — when nothing is committed, when the cut
 * lies inside an open round (a START is the configuration row in effect
 * there), or when a row cannot be read.  A pure read: call it on a state
 * that no longer appends or commits (the embedder's frozen,
 * detached-from-routing state). */
bool kraftStateBoundCapture(kraftState *state, kraftSnapshotBound *out);

/* READ the SEAT bound a CURRENT MEMBER may drop its log and store to, as
 * a value (`out->config` zmalloc'd; release with
 * kraftSnapshotBoundRelease; `out->shape` SEAT): the LOG'S LAST ENTRY as
 * the Election Restriction reads it (kraftStateReadLastLogEntry) and the
 * configuration in effect there.  Not the commit index: a member's
 * entries above its own commit index may be ones its acknowledgement
 * made committed, and a seat below them would grant a vote the log would
 * have refused — a seat AT the tail advertises the (index, term) the log
 * did, so its votes are the log's.  NEVER REGRESSES: a standing bound at
 * or above the tail answers from its own record.  False — nothing
 * allocated — on an empty log, inside an open joint round, or when the
 * configuration at the tail cannot be named.  A pure read: call it on a
 * frozen state (no append, no commit advance reaches it). */
bool kraftStateBoundCaptureAtTail(kraftState *state, kraftSnapshotBound *out);

/* READ the CUT bound a truncation at `cut` would write, as a value
 * (`out->shape` CUT).  NO RAISE of any kind: REFUSED — nothing
 * allocated — unless `cut <= min(commitIndex, lastApplied)`; when `cut`
 * is at or below the standing bound (the bound never regresses); when an
 * open joint round starts at or below `cut` (one configuration is not the
 * membership inside a round — the cut waits for the round to close); or
 * when the configuration at `cut` cannot be named. */
bool kraftStateCutCapture(kraftState *state, kraftRpcUniqueIndex cut,
                          kraftSnapshotBound *out);

/* THE ADMISSIBLE CUT FLOOR AT OR BELOW `hi`: the greatest x in
 * (bound, hi] that a CUT may name — outside every joint round, OPEN
 * (nothing at or above its START) or CLOSED (nothing in [START, END):
 * the configuration in effect there is the joint pair, which no bound
 * carries) — or the standing bound when there is none.  What a floor
 * producer asks BEFORE it publishes an index a later CUT or install must
 * capture at: the control floor A (the control image's covered index is
 * A(W); a capture at it must succeed on every leader, and a floor inside
 * a round would be re-driven at the same refused position for ever) and
 * the truncation's cut.  The positions a closed round covers are a
 * function of committed log content, so an x admissible on one leader is
 * admissible on every leader whose log holds it, and a START appended
 * after the reading sits above it.  Read on the state's owner. */
kraftRpcUniqueIndex kraftStateCutFloorAtOrBelow(kraftState *state,
                                                kraftRpcUniqueIndex hi);

/* SEAT a state at a SEAT-shaped `b`: the bound's (index, term, shape)
 * into the snapshot fields, then the bound's configuration through the
 * one whole fold at the bound's epoch — the named members replace the
 * baseline, the view epoch becomes `b->epoch`, and the state keeps its own
 * copy of the configuration.  RAISES NO applied, commit or materialized
 * index (the SEAT is kraft.h's one named exception to
 * `lastIncludedIndex <= lastApplied`).  REFUSED, nothing moved, for a
 * CUT-shaped value (the boot restore seats those), when the log body
 * already reaches `b->index` (the boot restore never calls it over a
 * body that holds index 1, and removes one that does not before it
 * calls it), when a round is open, or
 * when the whole fold refuses the configuration (one this state cannot
 * name whole).  Call on the thread the bootstrap runs on,
 * after the connect callback is installed and before any timer arms (the
 * fold calls connectOutbound). */
bool kraftStateSeatAtBound(kraftState *state, const kraftSnapshotBound *b);

/* WRITE `b` (either shape) through internals.persistState.saveSnapshotBound
 * — the embedder's durable home, power-loss durable on true.  False when
 * the value is malformed, no home is wired or the write failed; a caller
 * about to delete the body the bound covers must then keep it. */
bool kraftStatePersistSnapshotBound(kraftState *state,
                                    const kraftSnapshotBound *b);

/* RESTORE at boot, BEFORE the log tail is read and before any founding
 * entry is written: load through internals.persistState.loadSnapshotBound
 * and seat it by its shape.  `storeFloor` is the caller's ATTESTATION of
 * the floor its store holds the fold through (for a CUT record the store
 * must cover the bound; a SEAT has no store and ignores it).  A seated
 * bound makes kraftStateBootstrapGenesis answer ALREADY_PRESENT, so a
 * removed founder never writes a second genesis.  `seen` (optional)
 * receives the record read, which the caller releases.  Called by
 * kraftStateBoot (its BOUND step); an embedder calls kraftStateBoot. */
typedef enum kraftBoundRestore {
    /* No hook is wired, or no record was ever written: nothing moved. */
    KRAFT_BOUND_RESTORE_ABSENT = 0,
    /* A SEAT record was read and the state is seated at it, over an empty
     * body: a body beside it that held rows and not index 1 (the stop of
     * a writer that writes the record before it removes the body) was
     * removed here first. */
    KRAFT_BOUND_RESTORE_SEATED,
    /* A SEAT record was read beside a body that holds index 1, a log that
     * stands without the record: nothing moved; the boot fold reads the
     * body, wherever it ends. */
    KRAFT_BOUND_RESTORE_LOG_WINS,
    /* The record was read and could not be seated: a SEAT whose body
     * without index 1 could not be removed, or whose seat refused (a round
     * open, or a configuration that seats no member); a CUT with a hole —
     * a store floor below the bound, rows below the bound but not the
     * bound, or a body that begins above `index + 1` — or whose
     * interrupted install's body could not be removed, or under an open
     * round.  A floor this node recorded and cannot keep; the boot stops
     * by name. */
    KRAFT_BOUND_RESTORE_NOT_SEATED,
    /* The loader failed: the record is present and unreadable (its shape
     * included), or the store errored.  A floor this node recorded and
     * cannot read. */
    KRAFT_BOUND_RESTORE_UNREADABLE,
    /* A CUT record was read and the state is seated at it: the log starts
     * at `index + 1`, its membership folds from the record's
     * configuration, and nothing is raised (the applied seed follows).
     * A body still holding the prefix (the truncation's crash window) had
     * that prefix removed here. */
    KRAFT_BOUND_RESTORE_CUT_SEATED,
} kraftBoundRestore;

kraftBoundRestore kraftStateRestoreSnapshotBound(kraftState *state,
                                                 kraftRpcUniqueIndex storeFloor,
                                                 kraftSnapshotBound *seen);

/* THE CHAIN'S BOOT FOLD (kraft.h, `logChain`): rebuild the per-index
 * vector from the rows ABOVE the standing bound — `WHERE index > bound
 * ORDER BY index` through persistState.loadPayloadHashes, or the library's
 * own walk when that slot is NULL — seeded at the bound's stated digest
 * (KRAFT_LOG_CHAIN_SEED with no bound), the first row the bound's
 * successor and each next its predecessor plus one, and PUBLISH it whole
 * in one hold of `logReadLock`.  False on a hole or a read error, each
 * named on the integrity channel; the vector is then left unfolded and
 * the caller stops the boot by name (a chain with a hole is a chain no
 * peer holds).  A SEAT seeds nothing and folds nothing.  Call after the
 * bound restore and the founding entry, before the log tail is read and
 * before any timer arms, on the thread the bootstrap runs on.  Called by
 * kraftStateBoot (its CHAIN step); an embedder calls kraftStateBoot. */
bool kraftStateLogChainRestore(kraftState *state);

/* THE CHAIN'S ACCESSOR: the published (term, digest) at `index` — the CUT
 * bound's own pair and digest at the bound, the vector's entry above it.
 * KVIDX_OK when this log names `index` (the vector, or while it is
 * unfolded the store's pair with digest 0); KVIDX_ERROR_NOT_FOUND (both
 * out-parameters 0) when it names none: below or beyond it, on a SEAT;
 * else, unfolded, the store read's failure class.  Takes `logReadLock`;
 * any thread. */
[[nodiscard]] kvidxError
kraftStateReadLogChainPositionAt(kraftState *state, kraftRpcUniqueIndex index,
                                 kraftTerm *term, uint64_t *digest);

/* Release a bound value's configuration and zero it.  NULL-safe. */
void kraftSnapshotBoundRelease(kraftSnapshotBound *bound);

/* The standing bound's (index, term, shape), copied from its published
 * record (kraftState.snapshotBoundRecord) with no lock taken: one
 * writer's whole bound, the last one published before the copy or a
 * later one.  Any thread; never waits on `logReadLock` or any writer.
 * Any out-pointer may be NULL; a state with no bound reads (0, 0, NONE). */
void kraftStateSnapshotBoundRead(kraftState *state, kraftRpcUniqueIndex *index,
                                 kraftTerm *term,
                                 kraftSnapshotBoundShape *shape);

/* PUBLISH the bound's three fields as they stand, as one record.  Called by
 * EVERY writer of `snapshot.lastIncludedIndex`, `lastIncludedTerm` and
 * `boundShape`, inside the `logReadLock` hold that moved them, after they
 * moved (or, at the state's init, before any thread can reach it). */
void kraftStateSnapshotBoundPublish(kraftState *state);

/* The standing bound WHOLE, as a value: its (index, term, shape), the
 * configuration epoch in effect at it with its digest, and a COPY of that
 * configuration's
 * member records (`out->config` zmalloc'd; release with
 * kraftSnapshotBoundRelease), all read under ONE hold of `logReadLock`,
 * the lock every writer of the record takes.  False — `*out` zeroed,
 * nothing allocated — when the state has no bound, the record keeps no
 * configuration, or the copy cannot be allocated.  The embedder's
 * install producer reads the configuration a cut AT the standing bound
 * ships through this, never through the fields. */
bool kraftStateSnapshotBoundConfigRead(kraftState *state,
                                       kraftSnapshotBound *out);

/* THE TRUNCATION: cut this state's log prefix through `cut` behind the
 * store floor its caller attests.  In order, each step only after the
 * one before it succeeded:
 *   1. `cut` at or below the standing bound              → NOOP;
 *   2. `cut` above `storeFloor`                          → REFUSED_FLOOR
 *      (kraftLogCutAboveFloorTotal, MUST STAY ZERO);
 *   3. no `internals.snapshot.ship_install`              → REFUSED_NO_INSTALL
 *      (a cut nothing can install past strands every member below it);
 *   4. kraftStateCutCapture(cut)                         → REFUSED_CAPTURE;
 *   5. the CUT bound recorded, ahead of every row it
 *      covers in the device's order (orderSnapshotBound;
 *      saveSnapshotBound where the embedder gives none)  → REFUSED_PERSIST;
 *   6. the bound in memory, under `logReadLock`;
 *   7. the prefix removed from the derived first index
 *      (`standing + 1`) through `cut`, in batches of
 *      `batchEntries` rows (0: one batch)                → DONE.
 * A delete that fails at step 7 leaves covered rows no reader consults
 * (DONE still: the bound stands), and the next cut's first batch removes
 * them.  Call on the state's owner (kraft.h, `ownerId`); it does not
 * block on any kraft processing lock beyond the delete itself. */
typedef enum kraftTruncateOutcome {
    KRAFT_TRUNCATE_DONE = 0,
    KRAFT_TRUNCATE_NOOP,
    KRAFT_TRUNCATE_REFUSED_FLOOR,
    KRAFT_TRUNCATE_REFUSED_NO_INSTALL,
    KRAFT_TRUNCATE_REFUSED_CAPTURE,
    KRAFT_TRUNCATE_REFUSED_PERSIST,
} kraftTruncateOutcome;

kraftTruncateOutcome kraftStateTruncateBefore(kraftState *state,
                                              kraftRpcUniqueIndex cut,
                                              kraftRpcUniqueIndex storeFloor,
                                              uint64_t batchEntries);

/* THE LOG'S LAST INDEX: the body's max, or the snapshot bound when the
 * body does not pass it (an empty body answers the bound, 0 with none).
 * What every leader MINT reads (the next index is this + 1) and what
 * every durable-max re-sync restates, so a leader whose body is empty
 * above a cut mints `bound + 1`, never 1.  KVIDX_OK with `*out` set;
 * else the body read's failure class with `*out` untouched: a failed
 * read is never the bound, so a mint refuses and a re-sync leaves the
 * tail.  CALLER HOLDS `logReadLock`. */
[[nodiscard]] kvidxError kraftLogReadMaxIndexLocked(kraftState *state,
                                                    kraftRpcUniqueIndex *out);

/* THE ENTRY IMMEDIATELY BEFORE `idx` on this log: the body's, or the CUT
 * bound when the body holds nothing between the bound and `idx` (Raft
 * §7: the bound is the log's entry at its index), WITH ITS CHAIN DIGEST
 * (`*prevDigest`, the position every AppendEntries producer states as
 * kraftRpc.previousDigest; 0 — not stated — while the chain is unfolded).
 * A memory read of the published chain vector (kraft.h, `logChain`), the
 * store only while the vector is unfolded.  False when neither names one
 * — `idx` at or below the bound, or no entry below `idx` on a log with no
 * CUT bound.  A SEAT bound is never answered: it is no match point.
 * KVIDX_OK when one is named, KVIDX_ERROR_NOT_FOUND when none is, else
 * the store read's failure class (unfolded only): a failed read is never
 * "no previous entry".  CALLER HOLDS `logReadLock`. */
[[nodiscard]] kvidxError
kraftLogReadEntryBeforeLocked(kraftState *state, kraftRpcUniqueIndex idx,
                              kraftRpcUniqueIndex *prevIndex,
                              kraftTerm *prevTerm, uint64_t *prevDigest);

/* THE PUBLISHED POSITION AT `idx`: (term, digest) of the body's entry, or
 * the CUT bound's own at the bound.  KVIDX_OK when this log names one;
 * KVIDX_ERROR_NOT_FOUND when it names no position there (below the
 * bound, beyond the tail, on a SEAT); else, unfolded, the store read's
 * failure class, never "not held".  `*digest` is 0 while the chain is
 * unfolded.  CALLER HOLDS `logReadLock`. */
[[nodiscard]] kvidxError kraftLogReadPositionAtLocked(kraftState *state,
                                                      kraftRpcUniqueIndex idx,
                                                      kraftTerm *term,
                                                      uint64_t *digest);

/* THE POSITION PREDICATE (INV-A-LOG-POSITION-IS-ITS-PREFIX): does this log
 * hold the position (idx, term, digest) — an equal pair AND an equal
 * chain digest, so an identical prefix through `idx`?
 *   HELD            the pair is held and both digests are stated and
 *                   equal: an identical prefix through `idx`;
 *   PAIR_ONLY       the pair is held and either side states no digest
 *                   (0: a chain unfolded, a bound recorded before its
 *                   digest, a caller that asks by the pair alone): the
 *                   pair names the entry and nothing below it.  A reader
 *                   that credits, keeps or answers reads it as HELD; a
 *                   reader that must prove a prefix reads it as unproved;
 *   DIGEST_DIFFERS  the pair is held and both digests are stated and
 *                   differ: the two logs hold one (index, term) over
 *                   different prefixes — a same-term content divergence,
 *                   which only two leaders of one term produce;
 *   COVERED         `idx` lies strictly below this log's CUT bound:
 *                   committed and folded, and no digest is held there;
 *   UNREAD          the store read of the position FAILED: nothing is
 *                   known, so every caller declines its frame or capture
 *                   with no state change (never NOT_HELD's arm);
 *   OTHER_TERM      this log names `idx` at another term: its body entry
 *                   or its CUT bound states another term there, or `idx`
 *                   lies below its CUT bound at a term ABOVE the bound's,
 *                   which no entry below a committed bound can carry
 *                   (terms never fall as indices rise along one log);
 *   NOT_HELD        this log names no entry at `idx`: a hole, beyond the
 *                   tail, or a SEAT.
 * The predicate of the install check, of the leader's INSTALL_OK and
 * AppendEntries OK credit, of the follower's two CUT arms, of the boot's
 * RESUME, of the embedder's admission of a follower's read against a
 * leader's read certificate, and of an embedder's proof that its state's
 * position is this log's.  CALLER HOLDS `logReadLock`. */
typedef enum kraftLogPositionVerdict {
    KRAFT_LOG_POSITION_NOT_HELD = 0,
    KRAFT_LOG_POSITION_HELD,
    KRAFT_LOG_POSITION_DIGEST_DIFFERS,
    KRAFT_LOG_POSITION_COVERED,
    KRAFT_LOG_POSITION_UNREAD,
    KRAFT_LOG_POSITION_OTHER_TERM,
    KRAFT_LOG_POSITION_PAIR_ONLY,
} kraftLogPositionVerdict;

/* THE BOUND'S ARM, pure: the verdict on a position (idx, term, digest) at
 * or below a CUT bound (boundIdx, boundTerm, boundDigest), read from the
 * bound alone.  At the bound: another term is OTHER_TERM; a digest
 * unstated on either side is PAIR_ONLY; both stated and different is
 * DIGEST_DIFFERS; else HELD.  Below it: a term above the bound's is
 * OTHER_TERM (the bound is committed, every later leader's log holds it,
 * and terms never fall as indices rise along one log), else COVERED.  One
 * ladder for kraftLogPositionLocked's CUT branch and the follower's two
 * CUT arms (the §5.3 gate's and the decode loop's covered branch). */
static inline kraftLogPositionVerdict
kraftLogPositionAtBound(const kraftRpcUniqueIndex boundIdx,
                        const kraftTerm boundTerm, const uint64_t boundDigest,
                        const kraftRpcUniqueIndex idx, const kraftTerm term,
                        const uint64_t digest) {
    if (idx == boundIdx) {
        if (term != boundTerm) {
            return KRAFT_LOG_POSITION_OTHER_TERM;
        }
        if (digest == 0 || boundDigest == 0) {
            return KRAFT_LOG_POSITION_PAIR_ONLY;
        }
        if (digest != boundDigest) {
            return KRAFT_LOG_POSITION_DIGEST_DIFFERS;
        }
        return KRAFT_LOG_POSITION_HELD;
    }
    return term > boundTerm ? KRAFT_LOG_POSITION_OTHER_TERM
                            : KRAFT_LOG_POSITION_COVERED;
}

kraftLogPositionVerdict kraftLogPositionLocked(kraftState *state,
                                               kraftRpcUniqueIndex idx,
                                               kraftTerm term, uint64_t digest);

/* THE PAIR PREDICATE, kept by name for the readers whose question is a
 * pair: does this log state the committed pair (idx, term)?  It holds
 * the pair (its body entry or its CUT bound names `term` at `idx`,
 * kraftLogReadPositionAtLocked), or `idx` lies strictly below its
 * CUT bound, where every index is committed and folded into the store.
 * An applied index is NOT enough: after a durability lie a member can have
 * applied a different entry at `idx` than the group committed there, and
 * only the pair names which one.  ITS READERS AND THEIR WINDOWS: the
 * embedder's lag-statement seat (a SEAT, which takes no entry and states
 * no digest), the founder probes, the requester's reading of an older
 * excluding epoch under a folded chain (kraftStateExcludedByRefusal) and
 * the simulator's settle, which asks whether a removed node holds the
 * final configuration entry.  A position — the install check, the
 * leader's credit, an embedder's admission of a follower's read against
 * a leader's read certificate (served below a CUT bound only on the
 * index this term's leader verified, kraftStateLeaderVerifiedRead) —
 * reads kraftLogPositionLocked instead.  KVIDX_OK when the pair is stated,
 * KVIDX_ERROR_NOT_FOUND when it is not, else the store read's failure
 * class: a failed read states nothing either way, and each reader
 * re-asks.  CALLER HOLDS `logReadLock`. */
[[nodiscard]] kvidxError kraftLogReadStatesPairLocked(kraftState *state,
                                                      kraftRpcUniqueIndex idx,
                                                      kraftTerm term);

/* THE CONFIGURATION COMMANDS: GENESIS, FORCED, START and END, the four
 * commands whose append changes the membership (a learner add, a
 * promotion and a removal are START and END rounds).  The one spelling
 * every reader of "is this a configuration row" asks. */
bool kraftStorageCmdIsConfiguration(uint64_t cmd);

/* THE ONE TRUNCATION FROM `idx` (every row at or above it), for the
 * library's three in-bracket removals and the door's REMOVE_FROM: the
 * store's kvidxRemoveAfterNInclusive with the chain vector's matching
 * trim, staged in the open bracket (kraft.h, `logChain`).  Returns the
 * store's result. */
bool kraftLogTrimFrom(kraftState *state, kraftRpcUniqueIndex idx);

/* THE CHAIN'S OWNER VIEW inside an open bracket: the staged position at
 * `idx`, else the published one (`logReadLock` NOT held: the owner reads
 * the vector it alone writes).  False when the view names no entry at
 * `idx` above the base; the base itself is answered by
 * kraftLogChainViewDigestAt. */
bool kraftLogChainViewAt(kraftState *state, kraftRpcUniqueIndex idx,
                         kraftLogChainPosition *pos);
/* The view's digest at `idx`: the base's seed at the base, the view's
 * entry above it; 0 when the view states none (unfolded, a SEAT, or an
 * index it does not name). */
uint64_t kraftLogChainViewDigestAt(kraftState *state, kraftRpcUniqueIndex idx);
/* Is the chain vector the chain of the body (folded and vouched)?  The ONE
 * predicate every vector reader asks: the owner unlocked, any other
 * reader under `logReadLock`. */
bool kraftLogChainFolded(const kraftState *state);

/* THE CHAIN'S BRACKET EDGES (kraft.h, `logChain`): raised when
 * one of the library's three log transactions — the follower's, the
 * leader's, the door's — has opened on this state's log, and closed at
 * its terminal: `committed` publishes the staged changes into the vector
 * under `logReadLock`, false drops them, and either is what `answered`
 * reads until the log is next asked.  A close that leaves no bracket
 * over a lost derivation stands a leader down (kraft.h, `logChain.lost`;
 * INV-A-LOST-CHAIN-NEVER-LEADS), and so may fire `notify_stepped_down`
 * before the caller's own terminal steps after the close run; a notify
 * that only wakes its waiters, which re-read the role, is unaffected by
 * that order.  Owner-only. */
void kraftLogChainBracketOpen(kraftState *state);
void kraftLogChainBracketClose(kraftState *state, bool committed);

/* FOLD rows the library did not write — the standalone writer's
 * (kraftRpcLeaderPersistCustomV2Ex) — FROM `from` THROUGH `through` into
 * the vector, through persistState.loadPayloadHashes's range form (or the
 * library's own walk), published at once: the writer committed them
 * before it returned.  A range that does not continue the vector, a hole
 * or a read error leaves the vector unfolded, named.  Owner-only. */
void kraftLogChainFoldAppended(kraftState *state, kraftRpcUniqueIndex from,
                               kraftRpcUniqueIndex through);

/* RESTATE the vector from the rows the store holds at or above `from`, a
 * bracket's first index, after that bracket ended with its commit answered
 * false: rows the commit landed are named, rows the abort took back are
 * not, and rows it restored are named again.  A store that cannot be read
 * leaves the vector as it stood.  Owner-only, no bracket open. */
void kraftLogChainRestateFrom(kraftState *state, kraftRpcUniqueIndex from);

/* THE LAST ENTRY THIS LOG HOLDS, as the Election Restriction (§5.4.1)
 * compares it: the body's tail, or the snapshot bound when the body does
 * not pass it (either shape); (0, 0) for an empty log with no bound.  The
 * voter's side (the vote-currency check) and the candidate's side (the
 * advertisement) read this one function.  KVIDX_OK with both outputs
 * set; else the failure class of the tail read (the max, or the row at
 * it), outputs untouched: a failed read is never (0, 0) and never the
 * bound, so a voter denies and a candidate skips this timeout.  Takes
 * `logReadLock`. */
[[nodiscard]] kvidxError
kraftStateReadLastLogEntry(kraftState *state, kraftRpcUniqueIndex *outIndex,
                           kraftTerm *outTerm);

/* ════════════════════════════════════════════════════════════════════
 * THE INSTALL (Raft §7) — the receiver's completion and the leader's
 * count.  The whole receiver state machine is rpc.c's install section;
 * its contract is at `internals.snapshot` in kraft.h.
 * ==================================================================== */

/* COMPLETE the receiver's pending install, on the state's owner (kraft.h,
 * `ownerId`), after the embedder's hook answered PENDING and its
 * store work finished.  `installed` false (or a `result` that does not
 * restate the frame's covered pair with a configuration at a nameable
 * epoch) lowers the level, raises nothing, and ANSWERS the frame's leader
 * once with the refusal echoing the covered pair — floor 0 when
 * `installed` is false and `result->shape` is SEAT (the embedder re-hosts
 * this member), the covered index otherwise.  Otherwise: the CUT bound
 * durable FIRST (refused → nothing raised), the body discarded, the
 * configuration folded whole at its epoch, commit / applied /
 * materialized / visible raised to the covered index, the tail restated,
 * notify_applied and notify_materialized fired once at it, the level
 * lowered, INSTALL_OK sent to the frame's leader.  Takes ownership of
 * `result->config`.  True iff the install completed.  A call with no
 * install pending is refused. */
bool kraftStateInstallComplete(kraftState *state, bool installed,
                               kraftSnapshotBound *result);

/* THE INSTALL_DONE POST'S HANDLING, on the state's owner.  The embedder's
 * install hook, answering PENDING, reads
 * kraftStateInstallPendingGeneration (inside the hook, on the owner: the
 * install that just rose) and carries it with the store work; when that
 * work ends, the embedder posts INSTALL_DONE (generation, installed,
 * result) to the owner, which calls this.  A generation that is not the
 * pending install's — the level was lowered meanwhile (its one lowering,
 * rpcInstallLower_; a newer term's install frame meeting the level does
 * not lower it, it is dropped) or a later install rose — is REFUSED: the
 * result released, nothing raised, counted on kraftInstallDoneStaleTotal
 * and named on a stamped `[KRAFT-INSTALL]` line with its arm
 * (`none_pending` / `stale_generation`).  Otherwise exactly
 * kraftStateInstallComplete.  Takes ownership of `result->config` on
 * every arm. */
bool kraftStateInstallDone(kraftState *state, uint64_t generation,
                           bool installed, kraftSnapshotBound *result);
/* The pending install's generation, 0 when none is pending.  Owner-only. */
uint64_t kraftStateInstallPendingGeneration(const kraftState *state);
/* INFORMATIONAL: completions refused as not naming the pending install.
 * A completion racing a lowered level is expected under leader churn. */
uint64_t kraftInstallDoneStaleTotal(void);

/* One install PRODUCED for a peer (counted at the embedder's READY answer,
 * never at the take: a taken request may still be declined). */
void kraftNoteInstallShipped(void);

/* THE EMBEDDER'S ANSWER TO ONE TAKEN INSTALL REQUEST, on the state's owner
 * (kraft.h, `ownerId`: the thread that processes the peer's replies, so an
 * answer and a reply are serialized — whichever lands first, the slot ends
 * correct).  The answers are kraftInstallAnswer's (kraft.h); the hooks
 * that ask are `internals.snapshot.ship_install` and `ship_chunks`; the
 * slot's states are at `installRequest` and `shipId` in kraft.h.
 *
 *   READY    — answers a RESERVED request: the slot is SHIPPING, the ship
 *              is counted, and the first range is asked in this call.
 *              Nothing is stamped: nothing is on the wire.
 *   RANGE    — answers the range last asked of a SHIPPING request: sent
 *              rises to `through`, and the range stamp is this state's
 *              send-stamp sequence at this call.  No clock judges the
 *              range: the peer's extent replies acknowledge it, and its
 *              unflagged answer to a frame sent after this call names
 *              what was lost of it.
 *   DECLINED — answers a RESERVED request, or the range last asked of a
 *              SHIPPING one when its payload can no longer be sent (never
 *              for a transient failure to enqueue, which answers RANGE at
 *              the range's start): the slot is retired, a ship ended,
 *              and the peer's INSTALL AWAIT records what the repair waits
 *              on (INDEX — when this leader has already applied through
 *              it, the peer is driven at once, in this call; STORE; or
 *              BEAT, re-asked by the drain).
 *
 * Applied only while this state leads, `peer` resolves, and the peer's
 * record still holds `request` in the state the answer names; otherwise
 * the answer is to a slot that moved on (a reply retired it, the record
 * was reset, this state stepped down between) and is dropped — false,
 * nothing touched.  A READY naming no payload is taken as the transient
 * class and answers false. */
bool kraftLeaderInstallAnswered(kraftState *state, kraftNodeId peer,
                                uint64_t request,
                                const kraftInstallAnswer *answer);

/* THE STORE EDGE for the install awaits: the embedder states that this
 * group's store completed a pass.  Every peer whose install await is STORE
 * is released (cause `store`) and driven at once, on the owner.  A no-op
 * on a state that does not lead. */
void kraftLeaderInstallStoreEdge(kraftState *state);

/* THE INSTALL'S END for one peer, and for every peer of this state: a
 * slot holding an install (reserved, shipping or armed) is retired, and
 * internals.snapshot.ship_end is called once for a ship it held.  The
 * one-peer form is called at the three doors a member's record leaves by
 * (its retirement, the known-peers table's adoption and its immediate
 * free, kraft.c); the every-peer form is the step-down's and the
 * destruct's.  A peer or a state holding no ship
 * pays one read. */
void kraftLeaderShipEndNode(kraftState *state, kraftNode *node);
void kraftLeaderShipsEndAll(kraftState *state);

/* THE LEADER'S APPLY EDGE for the install awaits: every peer whose INDEX
 * await names an index at or below this leader's min(commit,
 * materializedIndex) — the ceiling its install producer cuts under — is
 * released and driven (leaderCatchupDriveOne_).  Called at the one exit
 * of every apply pass (rpc.c, kraftApplyCommitted), on the state's owner, which
 * is also the thread that writes the awaits, so no release is lost and none
 * needs a flag.  One load and a return when no INDEX await may stand
 * (`installAwaitIndexMin`); a no-op on a state that does not lead. */
void kraftLeaderInstallAwaitApplyEdge(kraftState *state);

/* THE RE-HOSTED SEAT'S ANNOUNCEMENT: the SEAT gate's own refusal — the
 * IDX_TERM_MISMATCH frame naming this seat's bound as its install floor,
 * no pair echoed — sent once, unasked, to `leaderId` when the seat
 * publishes, so the leader whose install the old store refused (it
 * answered floor 0 and awaits this peer) re-drives at once rather than
 * on its next heartbeat's refusal.  Sent only while this state is a SEAT
 * at the term `term` the refused install carried: a leader of another
 * term no longer leads it, and its successor's first frame meets the
 * gate.  It answers no send, so it carries send stamp 0 and is never
 * read as the answer to a later frame.  True iff the transport took the
 * frame.  The state's owner. */
bool kraftStateSeatAnnounceFloor(kraftState *state, kraftNodeId leaderId,
                                 kraftTerm term);

/* THE SLOT STATE MACHINE AS A PURE FUNCTION of the four words that
 * define it, and its one name table (KRAFT_LEADER_SLOT_STATES, kraft.h,
 * where the owner's published peer columns carry the state). */
kraftLeaderSlotState kraftLeaderSlotStateOf(uint64_t sinceMs,
                                            uint64_t installMinCovered,
                                            uint64_t installRequest,
                                            uint64_t shipId);
const char *kraftLeaderSlotStateName(kraftLeaderSlotState slot);

/* THE MISMATCH WALK, as a pure rule.  A follower's IDX_TERM_MISMATCH names
 * the previous index P of the frame it refused: it does not hold P.  The
 * record's next index then moves to P when P lies BELOW it — in ONE step,
 * however far below — and never moves UP: a refusal of a probe at or above
 * the record's next index answers a frame sent before the record moved
 * down (a heartbeat anchored at the old position, overtaken by a catch-up
 * batch the drive anchored at the log's start), it carries nothing the
 * record does not already state, and raising the record on it undid the
 * batch's descent — the observed failure: a joiner walked down one index
 * per heartbeat from the leader's tail to its bound (199 walk-backs, 42 s)
 * while each batch's own refusal was discarded as stale.
 *
 * The descent is whole because the record RIDES AHEAD of the peer
 * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES, kraft.h at `nextIndex`):
 * a sent frame advances it to the frame's end, so the first honest
 * refusal of a pipeline names a position far below it, and a one-step
 * walk would be that same slow descent from the other side.  The former
 * "stale below the last step" arm is gone: per queue the answers arrive in
 * send order, so every frame sent before a walk is anchored at or above
 * the walked position and its refusal is dropped by never-up; a refusal
 * from the OLD stream of a canonical-stream switch (rpcLeader.c, the
 * reorder it documents) descends conservatively at worst — one batch
 * re-sends entries the peer holds and its exactly-once append absorbs
 * them.  A refusal sent BEFORE an outstanding batch is gated by its stamp
 * at the caller (the slot's own earlier-stamp rule), not here.
 *
 * Returns true when the record walks, with `*out_next` the new next index;
 * false (out untouched) when the reply names a probe at or above the
 * record. */
bool kraftLeaderMismatchWalkOf(uint64_t currentNextIndex,
                               uint64_t replyPreviousIndex, uint64_t *out_next);

/* THE CATCH-UP DRIVE'S ADMISSION, as a pure table over the slot and the
 * peer's need.  An install in the slot (RESERVED or ARMED) is never
 * superseded: its own answer retires it, or, ARMED, the peer's answer to a
 * later frame that proves its answer lost.  An entries BATCH to a peer that
 * needs an install can never be appended — its next index lies at or below
 * this log's bound, so the batch's anchor is a pair the peer does not hold,
 * or the peer is a SEAT that refuses every frame — so the drive retires it
 * and takes the install at once instead of declining until the batch's
 * refusal comes back.  A batch to a peer entries can feed is waited on. */
typedef enum kraftLeaderCatchupAdmission {
    KRAFT_LEADER_CATCHUP_DRIVE = 0,         /* nothing outstanding        */
    KRAFT_LEADER_CATCHUP_DECLINE,           /* the slot's own answer owed */
    KRAFT_LEADER_CATCHUP_RETIRE_AND_INSTALL /* a batch that cannot land   */
} kraftLeaderCatchupAdmission;
kraftLeaderCatchupAdmission
kraftLeaderCatchupAdmissionOf(kraftLeaderSlotState slot, bool needsSnapshot);

/* THE GENESIS CONFIGURATION ENTRY (KRAFT_STORAGE_CMD_CONFIG_GENESIS).
 *
 * Payload: the founding members as member records in ascending
 * (host, port) order, followed by ONE trailing unsigned element, the
 * cluster id.  Sorting makes the bytes a function of the member set
 * and the cluster id alone: every founder given the same inputs writes
 * the same entry.  At least one founder is a voter.
 *
 * kraftGenesisPayloadBuild returns a flex the caller frees with
 * flexFree, or NULL on allocation failure or when `count` is 0. */
flex *kraftGenesisPayloadBuild(kraftClusterId clusterId,
                               const kraftMemberRecord *members, size_t count);

typedef enum kraftGenesisOutcome {
    /* The entry was written at index 1 with term 0 and folded. */
    KRAFT_GENESIS_WRITTEN = 0,
    /* The log already holds an entry (or a snapshot boundary); nothing
     * was written. */
    KRAFT_GENESIS_ALREADY_PRESENT,
    /* The payload is not a valid genesis payload (not whole member
     * records with the cluster-id trailer, no voter, a record this
     * state's identity derivation cannot name, or no derivation bound),
     * or the write failed; nothing was folded. */
    KRAFT_GENESIS_FAILED,
} kraftGenesisOutcome;

/* Write the genesis entry as the first entry of an EMPTY log, restate
 * the log tail (so the first leader mints index 2), and fold it.  Call
 * at boot, after the state's log is open and its connectOutbound
 * callback is installed, before any election timer is armed.  Called by
 * kraftStateBoot (its FOUNDING step, from the embedder's `founding`
 * source); an embedder calls kraftStateBoot. */
kraftGenesisOutcome kraftStateBootstrapGenesis(kraftState *state,
                                               const uint8_t *payload,
                                               size_t len);

/* ════════════════════════════════════════════════════════════════════
 * THE BOOT — ONE SEQUENCE, RUN BY THE LIBRARY THAT DEFINES ITS FIELDS
 *
 * A state's bound, chain, tail, term and vote, applied and commit
 * indices, conflict latch and configuration are re-derived from durable
 * state by kraftStateBoot and by nothing else: an embedder hands it its
 * durable sources and receives the state ready to publish, or the name
 * of the step that refused.  No embedder calls a step and no embedder
 * orders them; each step function stays declared for its component
 * tests and is called, in the product, by kraftStateBoot alone.
 * ==================================================================== */

/* The steps, in the order kraftStateBoot runs them.  Each step's place
 * is forced by what it reads:
 *   FRESH          the state is the constructor's: every later step
 *                  assumes the constructor's values;
 *   BOUND          the recorded bound (kraftStateRestoreSnapshotBound),
 *                  before anything reads the log's max or writes index 1;
 *   FOUNDING       the founding entry, only into a log holding no entry
 *                  and no bound (kraftStateBootstrapGenesis);
 *   CHAIN          the chain fold from the bound's digest
 *                  (kraftStateLogChainRestore);
 *   TAIL           the log's last entry (kraftStateRefreshLogTail);
 *   TERM_VOTE      the persistent term and vote over the tail's term
 *                  (kraftStateRestorePersistentTermVote);
 *   APPLIED        the embedder's durable applied proof, clamped
 *                  (kraftStateApplySeedFromDurable);
 *   COMMIT         the embedder's durable commit proof above it, which
 *                  arms the re-drive (kraftStateCommitSeedFromDurable);
 *   CONFLICT       the committed-conflict record against the bound,
 *                  chain, tail and seeded commit
 *                  (kraftStateRestorePersistentCommittedConflict), before
 *                  the fold, whose GOAWAY populate reads the latch;
 *   CONFIGURATION  the membership fold above the bound
 *                  (kraftReconstructMembershipReadFromLog), after the
 *                  seeds: an entry at or below the seeded commit folds as
 *                  committed, so its undo disposition reads that commit.
 * NONE names a boot that completed. */
typedef enum kraftBootStep {
    KRAFT_BOOT_NONE = 0,
    KRAFT_BOOT_FRESH,
    KRAFT_BOOT_BOUND,
    KRAFT_BOOT_FOUNDING,
    KRAFT_BOOT_CHAIN,
    KRAFT_BOOT_TAIL,
    KRAFT_BOOT_TERM_VOTE,
    KRAFT_BOOT_APPLIED,
    KRAFT_BOOT_COMMIT,
    KRAFT_BOOT_CONFLICT,
    KRAFT_BOOT_CONFIGURATION,
    /* RESUME runs after CHAIN; appended here so no earlier value moves. */
    KRAFT_BOOT_RESUME,
    KRAFT_BOOT__COUNT
} kraftBootStep;

/* The one spelling of a step for every line that prints one; "?" outside
 * the enum. */
const char *kraftBootStepName(kraftBootStep step);

/* THE LOG'S DURABILITY CLASS, the one input that decides whether RESUME
 * may move a log at all (kraftStateResumeAtAttested).
 *   DURABLE      every entry this log appends is durable before this node
 *                acknowledges it or counts it toward a commit: the log
 *                never ends below, and never names at another term, a
 *                position its store applied;
 *   NOT_DURABLE  an acknowledgement may precede the entry's durability,
 *                so a power loss can take a suffix the store applied.
 * 0 is DURABLE: an embedder that states nothing gets its refusals. */
typedef enum kraftLogDurability {
    KRAFT_LOG_DURABLE = 0,
    KRAFT_LOG_NOT_DURABLE,
} kraftLogDurability;

/* The embedder's durable sources, every slot optional (a NULL source
 * seeds or founds nothing).  Each source runs on the boot's thread with
 * the state unreachable and answers a kvidxError: KVIDX_OK with its
 * value, else the class of the read it could not make, which refuses its
 * step by that class. */
typedef struct kraftBootSources {
    /* The floor the embedder's store attests it holds the fold through
     * (kraftStateRestoreSnapshotBound's `storeFloor`). */
    kraftRpcUniqueIndex storeFloor;
    /* THE ATTESTED POSITION: the term and chain digest of the entry at
     * `storeFloor` whose effect the embedder's store durably holds.  Both
     * 0 (or either): the attestation is an index alone, the floor meaning
     * at every index (BOUND's floor check only).  Both stated, on a log
     * `logDurability` names NOT_DURABLE: RESUME seats this log at
     * (storeFloor, storeTerm, storeDigest) when its extent lies below it,
     * or when its body names that index at another term; on a DURABLE log
     * either refuses by name (kraftStateResumeAtAttested). */
    kraftTerm storeTerm;
    uint64_t storeDigest;
    /* THE LOG'S DURABILITY CLASS (kraftLogDurability above); 0 is DURABLE. */
    kraftLogDurability logDurability;
    /* The founding entry, asked only while the log holds no entry and no
     * bound.  KVIDX_OK with `*payload` NULL founds nothing; the payload
     * is the source's, alive until kraftStateBoot returns. */
    kvidxError (*founding)(kraftState *state, void *ctx,
                           const uint8_t **payload, size_t *len);
    /* The highest index the durable state machine proves applied here,
     * asked after TERM_VOTE with the bound seated; a source that cannot
     * prove an index answers lower, never higher. */
    kvidxError (*applied)(kraftState *state, void *ctx,
                          kraftRpcUniqueIndex *index);
    /* An index the durable state machine proves took effect here, which
     * may lie above the applied seed (kraftStateCommitSeedFromDurable). */
    kvidxError (*committed)(kraftState *state, void *ctx,
                            kraftRpcUniqueIndex *index);
    void *ctx;
} kraftBootSources;

/* RESUME's verdict (kraftStateResumeAtAttested).  NONE: the log is kept
 * (an index-only attestation, a position the log names, or one below its
 * bound).  ABOVE, on a NOT_DURABLE log: the attested position lay above
 * the log's extent and the log now starts there.  OTHER_TERM, on a
 * NOT_DURABLE log: the log's body named the attested index at another
 * term (a truncation it lost: every entry from there on is uncommitted)
 * and now starts there.  Every later value refuses the step by name,
 * nothing seated; DURABLE_BELOW and DURABLE_OTHER_TERM are those two
 * shapes on a DURABLE log, which only a log or a store from another
 * history makes. */
typedef enum kraftBootResume {
    KRAFT_BOOT_RESUME_NONE = 0,
    KRAFT_BOOT_RESUME_ABOVE,
    KRAFT_BOOT_RESUME_OTHER_TERM,
    KRAFT_BOOT_RESUME_CONTRADICTS,        /* the log names it otherwise */
    KRAFT_BOOT_RESUME_UNREADABLE,         /* a read of the log failed */
    KRAFT_BOOT_RESUME_NO_CONFIGURATION,   /* a round spans the extent, or no
                                           * configuration names it */
    KRAFT_BOOT_RESUME_NOT_WRITTEN,        /* the record's durable write */
    KRAFT_BOOT_RESUME_NOT_SEATED,         /* the bound's seat refused (the
                                           * body's removal among its causes);
                                           * the record stands for BOUND */
    KRAFT_BOOT_RESUME_DURABLE_BELOW,      /* a durable log ends below the
                                           * attested index */
    KRAFT_BOOT_RESUME_DURABLE_OTHER_TERM, /* a durable log names the
                                           * attested index at another
                                           * term, higher or lower */
} kraftBootResume;

static inline bool kraftBootResumeRefused(const kraftBootResume v) {
    return v > KRAFT_BOOT_RESUME_OTHER_TERM;
}

/* What the boot did, step by step, for the embedder's lines. */
typedef struct kraftBootReport {
    /* The step that refused (NONE: booted) and the class of the read it
     * could not make (KVIDX_OK for a step that reports none: FRESH,
     * BOUND, a founding entry that could not be written, CHAIN, TAIL,
     * CONFLICT). */
    kraftBootStep refused;
    kvidxError code;
    /* BOUND's verdict and the record it read; the caller releases `seen`
     * with kraftSnapshotBoundRelease on every return. */
    kraftBoundRestore bound;
    kraftSnapshotBound seen;
    /* FOUNDING: true when the log was empty and the source was asked;
     * the genesis outcome when a payload was written, ALREADY_PRESENT
     * otherwise. */
    bool foundingAsked;
    kraftGenesisOutcome founding;
    /* Each seed as its source answered it, and the source's own code;
     * a seed whose clamp read failed refuses with `code` and leaves its
     * source's code KVIDX_OK. */
    kraftRpcUniqueIndex applied;
    kvidxError appliedSource;
    kraftRpcUniqueIndex committed;
    kvidxError committedSource;
    /* CONFLICT's verdict. */
    kraftCommittedConflictRestore conflict;
    /* A START this node could not name, above the bound: the fold left
     * its window open over an empty NEW (the stopped state) and the boot
     * completed; 0 when the group is not stopped. */
    kraftRpcUniqueIndex stoppedStart;
    /* RESUME's verdict and the log's extent it judged against. */
    kraftBootResume resume;
    kraftRpcUniqueIndex resumedFrom;
} kraftBootReport;

/* THE BOOT.  Runs FRESH, BOUND, FOUNDING, CHAIN, RESUME, TAIL, TERM_VOTE,
 * APPLIED, COMMIT, CONFLICT, CONFIGURATION in that order, each through
 * its step function; the first refusal returns its step and runs
 * nothing after it.  FRESH refuses a state restored in part — a seated
 * bound, a folded or unfolded chain, a lost derivation, a nonzero term,
 * vote, applied or commit, a judged conflict record — since every later
 * step assumes the constructor's values.  A standalone state runs every
 * step: those it has no slot for (the bound, the term and vote, the
 * conflict record) answer absent, and its chain unfolds silently.  The
 * caller holds the state unreachable for the call (no frame, no timer,
 * no other thread), after the log is open and the connect callback
 * installed: the founding entry and the folds call connectOutbound.  It
 * arms no timer and publishes nothing; the caller arms the
 * leader-contact timer after publication.  Returns `out->refused`. */
kraftBootStep kraftStateBoot(kraftState *state, const kraftBootSources *sources,
                             kraftBootReport *out);

/* RESUME (a step of kraftStateBoot, after CHAIN): seat this log at the
 * position (index, term, digest) the embedder's durable state machine
 * attests.  IT APPLIES ONLY to a log whose acknowledgements are not
 * durable (`durability` NOT_DURABLE), and only when both term and digest
 * are stated: then, where the log's extent (its body's last index, or its
 * CUT bound) lies below the position or its body names that index at
 * another term, the record is a CUT at the position carrying the
 * configuration this log folds to at min(index, extent), written durable
 * BEFORE the body is removed and then seated by BOUND's own CUT arm, so a
 * stop between the two is the install's crash shape the next boot's
 * BOUND completes the same way.  Sound because every configuration entry
 * and every removal of one this log held is durable before anything later
 * applies (the round's and the configuration's durable brackets), so no
 * configuration entry lies in (extent, index].  On a DURABLE log the same
 * two shapes refuse by name (DURABLE_BELOW, DURABLE_OTHER_TERM) and
 * nothing moves: the store applied only what the log held durably first,
 * so either shape is a log or a store from another history.
 * `*outExtent`: the extent judged. */
kraftBootResume kraftStateResumeAtAttested(kraftState *state,
                                           kraftRpcUniqueIndex index,
                                           kraftTerm term, uint64_t digest,
                                           kraftLogDurability durability,
                                           kraftRpcUniqueIndex *outExtent);

/* THE FORCED CONFIGURATION ENTRY (KRAFT_STORAGE_CMD_CONFIG_FORCED).
 *
 * ONE PREMISE FOR EVERY ENTRY: an entry at term T is appended only by
 * the node that won T's election, every vote judged by §5.4.1 over the
 * voter's and the candidate's REAL logs.  A FORCE changes the
 * ELECTORATE that election is counted over — the forced configuration's
 * voters — and nothing else.  An operator, asserting that the members
 * it leaves out are gone for good, has a surviving member campaign under
 * a whole configuration without them; the member that wins writes it as
 * the first entry of its leadership.  The ENTRY'S BODY is THE FORCED ROW
 * (above): that configuration, then the members of the winner's
 * baseline it leaves out, so the entry names both who stays and who was
 * put out, and an embedder reads the left-out set at the entry's apply
 * (internals.data.apply_forced).  The act's payload (the configuration
 * the forcer campaigns under): member records exactly as
 * kraftConfigPayloadBuild writes them, NO trailer, at least one voter,
 * every member IDENTIFIABLE (a nonzero id through
 * `config.nodeIdForEndpoint`: the electorate is counted by identity,
 * and every fold seats an entry whole or not at all),
 * and THIS state's own member named as a VOTER.
 *
 * The act, in order: refuse a malformed payload, an unidentifiable
 * voter, a payload that does not name self as a voter, or a self that
 * is not an eligible voter of the configuration it would campaign
 * under; step down if leading or campaigning; ARM the forced electorate
 * (kraftVote.forcedIntent) — when one is already armed the new one is
 * the INTERSECTION of the two by member identity (stacked evictions
 * compose), refused SELF_NOT_VOTER if that drops self; then campaign
 * through kraftRpcRequestVote, which binds term + 1 and the self-vote
 * as every campaign does.  NOTHING IS WRITTEN before a win.
 *
 * While armed every round this state runs — the campaign, the probe and
 * its conversion — is approved by a majority of the forced electorate
 * alone, in any joint phase.  On PROMOTION the leader's FIRST append is
 * the CONFIG_FORCED entry at (tail + 1, the won term), through the one
 * door (kraftLogAppendDurable), folded at once: a round open in EITHER
 * phase is overridden — unwound by the END and START reverts a
 * truncation applies, its undo records consumed — and the named members
 * replace the baseline.  It is the current-term entry §5.4.2 needs, so
 * no no-op follows it; survivors receive it as ordinary replication and
 * fold it at append.  A refused append steps the winner down: FAILED,
 * nothing written, the won term burnt.  An AppendEntries accepted from
 * another leader SUPERSEDES the intent: that leader's log stands and
 * nothing of the force is written.  A RequestVote adoption does not:
 * the forcer votes by §5.4.1 as any node does and keeps its electorate.
 *
 * SAFETY FOR ONE EVICTION (C_new = C_old less one member): every
 * majority of C_old and every majority of C_new meet inside C_new
 * (⌊n/2⌋ + ⌊(n−1)/2⌋ + 1 = n > n − 1), whatever the evicted member
 * does.  So one leader per term (a shared voter binds one vote per
 * term), and every committed entry is held by some granter whose log the
 * winner's is at least as up-to-date as — the winner's tail lies above
 * every commit and its entry collides with no other leader's.  A force
 * from a member BEHIND a majority of the forced electorate is refused by
 * those voters on log currency and writes nothing.  For a COMPOSED
 * electorate (two or more evicted) and for an open round whose C_new is
 * not C_old, the overlap is the operator's assertion — the members left
 * out hold no majority that could commit — not something this call can
 * check: entries committed by quorums of the dead may be lost.  A
 * returning excluded member is refused NOT_A_MEMBER by a configuration
 * that no longer names it.
 *
 * Call on the state's owner: the campaign arms timers and the promotion
 * folds (connectOutbound). */
typedef enum kraftForcedOutcome {
    /* This node won inside the call (a sole-voter electorate) and
     * appended the entry at (tail + 1, the won term), folded. */
    KRAFT_FORCED_WRITTEN = 0,
    /* The payload is not whole member records without a trailer naming
     * at least one voter, or names a voter with no identity; nothing was
     * armed. */
    KRAFT_FORCED_REFUSED_PAYLOAD,
    /* The payload (or its intersection with the armed electorate) does
     * not name this state's own member as a VOTER, the state declares no
     * identity derivation, or self is not an eligible voter of the
     * configuration it would campaign under; nothing was armed (an armed
     * electorate is left as it stood). */
    KRAFT_FORCED_REFUSED_SELF_NOT_VOTER,
    /* This node won inside the call and the promotion's append was
     * refused — the store refused the row, its commit failed, or the
     * log's EXCLUSIVE Begin was refused because another thread holds a
     * transaction on it (refused, never waited for, never joined).  It
     * stood down; nothing was written; the won term stays burnt. */
    KRAFT_FORCED_FAILED,
    /* The electorate is armed and the campaign under it started (or
     * re-arms through the election backoff); the entry is written when a
     * campaign wins.  kraftStateForcedOutcomeRead follows it. */
    KRAFT_FORCED_CAMPAIGNING,
} kraftForcedOutcome;

kraftForcedOutcome kraftStateForceConfiguration(kraftState *state,
                                                const uint8_t *payload,
                                                size_t len);

/* WHAT BECAME OF A FORCED ELECTORATE (kraftVote.forcedOutcome). */
typedef enum kraftForcedStanding {
    KRAFT_FORCED_STANDING_NONE = 0,
    /* armed, no campaign won yet */
    KRAFT_FORCED_STANDING_CAMPAIGNING,
    /* this node won and appended the entry at (index, term) */
    KRAFT_FORCED_STANDING_WRITTEN,
    /* this node won and the append was refused: nothing written */
    KRAFT_FORCED_STANDING_FAILED,
    /* another leader's AppendEntries was accepted: nothing written */
    KRAFT_FORCED_STANDING_SUPERSEDED,
} kraftForcedStanding;

/* The last forced outcome of `state`, read under `logReadLock` from any
 * thread: the standing, the term the electorate was armed at (one per
 * fresh arm: a later fresh arm is at a strictly higher term, a composed
 * one keeps it), and when WRITTEN the entry's (index, term), else 0. */
kraftForcedStanding kraftStateForcedOutcomeRead(kraftState *state,
                                                kraftTerm *outArmedTerm,
                                                kraftRpcUniqueIndex *outIndex,
                                                kraftTerm *outTerm);

/* THE OWNER'S FORCED-ELECTORATE ACTS, for the election and receive paths
 * (contract at kraftVote.forcedIntent):
 *   NamesVoter       — is `id` a voter of the armed electorate (false
 *                      when none is armed);
 *   AppendAtPromotion — the winner's first append: NOT_ARMED (nothing to
 *                      do), WRITTEN, or FAILED (the caller stands down);
 *   Supersede        — another leader was installed: clear the intent;
 *   NoteDenied       — a vote denial from the electorate whose carried
 *                      entry beats this node's last entry: the REPORT. */
typedef enum kraftForcedPromotion {
    KRAFT_FORCED_PROMOTION_NOT_ARMED = 0,
    KRAFT_FORCED_PROMOTION_WRITTEN,
    KRAFT_FORCED_PROMOTION_FAILED,
} kraftForcedPromotion;
bool kraftForcedIntentNamesVoter(const kraftState *state, kraftNodeId id);
kraftForcedPromotion kraftForcedIntentAppendAtPromotion(kraftState *state);
void kraftForcedIntentSupersede(kraftState *state);
void kraftForcedIntentNoteDenied(kraftState *state, const kraftRpc *rpc);

/* PER-ARM MEMBERSHIP-ROLLBACK TALLIES (rationale at the definition
 * site in rpc.c).  `kraftConfigTransitionsRolledBackTotal` (kraft.h)
 * stays as the fused count; these split it, because the two arms carry
 * opposite prognoses:
 *
 *   start_total — a JOINT_CONSENSUS_START was undone together with the
 *     log entry that carried it.  The round never began, the admission
 *     is gone, and nothing INSIDE kraft re-drives it (the commit-
 *     advance END auto-emit needs a COMMITTED START).  Non-zero means
 *     the embedder's admission reconciler is the only thing standing
 *     between an accepted admission and a permanently un-admitted peer.
 *   end_total — a JOINT_CONSENSUS_END was undone; the round is open
 *     again and the leader's END re-emit level closes it.
 *
 * start_total + end_total == kraftConfigTransitionsRolledBackTotal(). */
uint64_t kraftConfigTransitionsRolledBackStartTotal(void);
uint64_t kraftConfigTransitionsRolledBackEndTotal(void);

/* Public API to server event loop callbacks */
bool kraftRpcProcess(kraftState *state, kraftRpc *rpc, kraftRpcStatus *status);

/* WHAT A FRAME NEEDS OF ITS SENDER: its run record (a credited reply), an
 * address (a request kraft answers), or nothing.  A RECORD or an ADDRESS
 * frame is never dispatched with `rpc->src` NULL: an embedder drops a
 * RECORD reply from a sender the receiving state cannot resolve, and
 * adopts an object for such a sender of an ADDRESS frame at the handoff;
 * a NOTHING frame from it is dispatched with `rpc->src` NULL (contract at
 * the definition, rpc.c). */
typedef enum kraftRpcSenderNeed {
    KRAFT_RPC_SENDER_NEEDS_RECORD = 1,
    KRAFT_RPC_SENDER_NEEDS_ADDRESS,
    KRAFT_RPC_SENDER_NEEDS_NOTHING,
} kraftRpcSenderNeed;
kraftRpcSenderNeed kraftRpcCmdSenderNeed(uint64_t cmd);
/* THE DIRECT CAMPAIGN: increment the term, vote for self, solicit.  For
 * the entries that by design skip the probe — TimeoutNow (§3.10), the
 * forced configuration entry, an embedder that disabled pre-vote — and
 * for kraft's own runners. */
bool kraftRpcRequestVote(kraftState *state);
/* THE CONVERSION of a pre-vote round a majority granted into the real
 * election.  The fold's verdict is taken outside the vote binding, and
 * the transport may adopt a higher term, step this node down, or bind
 * its vote to a rival before the conversion binds; so the conversion
 * re-tests the round's premise IN the act that binds, where none
 * of those can interleave: the role is still PRE_CANDIDATE, the term is
 * still `preVoteTerm`, and `votedFor` is still `preVoteVotedFor` — and,
 * when that vote is bound to ANOTHER candidate, the grant that bound it
 * is at least one minimum election timeout old (kraftVoteGrantOwesTimeout:
 * Figure 2's restart on granting, which the embedder's slot fire is not
 * ordered against).  A premise that moved, or a timeout
 * still owed, DECLINES the conversion — no term is burnt, it is
 * counted (kraftElectionConversionDeclinedTotal) and logged, and a node
 * still probing has its backoff re-armed so the probe runs again from
 * the state it is now in.  Returns what kraftRpcRequestVote returns
 * when the premise holds. */
bool kraftRpcRequestVoteFromProbe(kraftState *state);
/* Figure 2's restart on granting a vote, read as a level: true while this
 * node's vote at its current term is bound to ANOTHER candidate by a grant
 * younger than one minimum election timeout.  The caller is the state's
 * owner (the stamp and `votedFor` are one pair).  `outAgeMs`
 * receives the grant's age, UINT64_MAX when no grant is judged. */
bool kraftVoteGrantOwesTimeout(const kraftState *state, uint64_t *outAgeMs);
/* THE ELECTION ENTRY for an expired election or backoff timer, in every
 * role: every election a server starts is preceded by the §9.6 probe,
 * including the one after a timed-out candidacy, which stands down to
 * PRE_CANDIDATE at the term it holds.  Only a probe a majority granted
 * burns a term.  Falls back to kraftRpcRequestVote when pre-vote is
 * disabled. */
bool kraftRpcRequestPreVote(kraftState *state);
void kraftRpcSendHeartbeat(kraftState *state);

/* THE HEARTBEAT TIMER'S EXPIRY — what an embedder's heartbeat-timer
 * callback calls, in place of `kraftRpcSendHeartbeat` directly.  It
 * counts ONE cadence beat on this state (`kraftState::cadenceBeats`,
 * the clock the catch-up backstop measures periods on) and then sends
 * the broadcast.  A leadership transfer's authority beat and the
 * promotion's first heartbeat call `kraftRpcSendHeartbeat` and count no
 * beat, because no deadline was met.  A readIndex round's confirming
 * broadcast is no heartbeat at all (kraftReadIndexConfirmArmed): it
 * evaluates no check-quorum and moves no slot. */
void kraftRpcHeartbeatTimerFired(kraftState *state);

/* ONE CHUNK OF AN INSTALL, RECEIVED (Raft §7).  The embedder's receive
 * path hands EVERY chunk of an INSTALL_SNAPSHOT here and nothing else: it
 * never calls the assembly (snapshot.h) itself.
 *
 * `rpc` is the chunk's frame as decoded (cmd INSTALL_SNAPSHOT, the
 * leader's term, the covered pair and digest, `src` resolved as for
 * kraftRpcProcess); `meta` and `chunk` are the chunk's own header; `sink`
 * is where a NEW assembly writes its bytes (kraftSnapshotSink) — the
 * library's from this call on every outcome, kept only if this chunk
 * starts an assembly, and NULL for a chunk that can only continue one.
 *
 * A chunk of a term below this node's touches no assembly and is answered
 * with this term.  Every other chunk is answered by ONE
 * KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT reply naming the install in assembly
 * here and its extent.  The last chunk, taken at the payload's full
 * extent, proves the digest and hands the ONE INSTALL_SNAPSHOT frame to
 * kraftRpcProcess: the return value and `*status` are then that call's.
 * Otherwise true means the chunk was taken (written, or a retransmit of
 * bytes already held).
 *
 * Threading: the state's owner, inside the reader bracket the embedder
 * holds for an inbound frame, exactly as kraftRpcProcess is called. */
bool kraftRpcInstallChunkReceive(kraftState *state, kraftRpc *rpc,
                                 const struct kraftSnapshotMeta *meta,
                                 const struct kraftSnapshotChunk *chunk,
                                 const struct kraftSnapshotSink *sink,
                                 kraftRpcStatus *status);

/* Private API for RPC Sending.  Returns the SEND OUTCOME: true when the
 * embedder's transport took the frame (or the addressee is this node),
 * false when it never left — no wire, an encode refusal, or the
 * transport's own refusal.  A request sender that parks a reply waiter
 * reads it; a sender the protocol's own resend covers ignores it. */
bool kraftRpcSendSingle(kraftState *state, kraftRpc *rpc, kraftNode *node);

/* THE AWAITED CLASS: is a frame of this command one whose loss leaves a
 * parked waiter — on EITHER end — to its budget?  A request's sender
 * parks on its reply; a reply's requester parks on it.  Every other
 * frame is REPLACEABLE: the protocol re-sends it (the next heartbeat,
 * the next election, the leader's catch-up pacing).  One switch over
 * every wire command with no default arm, pinned by the kraft runner. */
bool kraftRpcCmdIsAwaited(uint64_t cmd);

/* Awaited frames whose send was refused (rpc.c, encodeAndSend).  A
 * reading: each one is a waiter left to its own budget. */
void kraftNoteAwaitedSendRefused(void);
uint64_t kraftAwaitedSendRefusedTotal(void);

/* THE SEND THAT ASKS NO ANSWER: an entry-less AppendEntries whose whole
 * cargo is `leaderCommit`.  It takes no send stamp, and a follower sends
 * no OK for an entry-less frame that carries none (rpcFollower.c), so
 * nothing here is counted as a send or recorded as a heartbeat.  A
 * follower that cannot take it still REFUSES it aloud.  Without a stamp
 * it may also leave from the act that commits a JOINT_CONSENSUS_END (a
 * stamp is minted by the state's owner's send path alone).
 *
 * Three populations, and why nothing waits for an answer from any:
 *
 *   - THE COMMIT NOTICE to a member that stays: its anchor is a position
 *     the member already confirmed, so its OK could move no record, and
 *     contact, read confirmation, repair and the visible record each have
 *     a stamped frame or a report of their own;
 *   - the farewell to a DEPARTING member (outside both runs): no quorum
 *     walk reads its echo, so no readIndex arm can be matched against it;
 *   - the farewell to a member of C_new from a leader the round REMOVES
 *     (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT): that
 *     leader retires every readIndex round in the SAME transition, right
 *     after this frame and before any echo can return, so no arm of it
 *     survives to compare.
 *
 * A farewell cannot be handed to the owner instead: the frame must leave
 * before the transition's step-down, and an owner's drain after the
 * step-down sends nothing as a leader.  The per-peer send bookkeeping
 * (appendSendTotal, the real-append stamp) counts frames that ask an
 * answer and is left untouched. */
void kraftRpcSendUnasked(kraftState *state, kraftRpc *rpc, kraftNode *node);
void kraftRpcSendBroadcast(kraftState *state, kraftRpc *rpc);

/* THE PROBE ASKS EVERY PEER THIS STATE HOLDS: its configuration's runs,
 * then its known-peers table.  A pre-vote moves nothing at its receiver,
 * and a known peer's reply credits no ballot (the fold walks the runs).
 * So the one effect of asking a known peer is its answer; a removed node
 * reaches the leader its embedder names and is told it left
 * (kraftStateExcludedByRefusal).  `rpc` is a REQUEST_PREVOTE. */
void kraftRpcSendProbe(kraftState *state, kraftRpc *rpc);

/* ── THE STATE'S OWNER (contract at `ownerId` in kraftState, kraft.h) ──
 *
 *   OwnerThreadBind  — the owner thread names ITSELF (a thread-local;
 *     0 unbinds).  Never "the spawner records the child's name".
 *   OwnerThreadSelf  — the calling thread's bound name, 0 when none.
 *   StateOwnerSet    — hand a state to the owner `owner` names (0 hands
 *     it back to "no owner registered").  Release store, so the owner's
 *     first acquire of the name sees everything the embedder wrote
 *     before it.  Refused (false) on a NULL or unconstructed state.
 *   StateOwner       — the registered name, 0 when none.
 *   StateOnOwner     — may THIS thread act for the state?  True on its
 *     owner, and true for every caller while no owner is registered.
 *   StateOwnerNoteEntry — the entry check every mutating library entry
 *     makes: false (and counted, named once per state, asserted in a
 *     build with assertions) when an owner is registered and the caller
 *     is not it.  It never refuses the entry; callers proceed.
 *   OffOwnerEntryTotal — the count, process-wide.  MUST STAY ZERO; the
 *     embedder renders it as its owners' rail.
 *   OffOwnerAbortSet — whether an off-owner entry ASSERTS in a build
 *     with assertions (default true); a runner that drives the counted
 *     arm on purpose lowers it and restores it. */
void kraftOwnerThreadBind(kraftOwnerId owner);
kraftOwnerId kraftOwnerThreadSelf(void);
bool kraftStateOwnerSet(kraftState *state, kraftOwnerId owner);
kraftOwnerId kraftStateOwner(const kraftState *state);
bool kraftStateOnOwner(const kraftState *state);
bool kraftStateOwnerNoteEntry(kraftState *state, const char *site);
uint64_t kraftOffOwnerEntryTotal(void);
void kraftOffOwnerAbortSet(bool abortOnEntry);

/* THE OWNER OF A SLOT in a pool of `poolSize` owners: the name
 * `(slot % poolSize) + 1`, or 0 ("no owner") for an empty pool.  An
 * embedder numbers its groups into slots once for the process (e.g.
 * the control group is slot 0, data shard s is slot s + 1) and hashes
 * slots — never raw group ids — onto its owners, so the map is a pure
 * function fixed for the process and no group ever has two owners.
 * Names are nonzero by construction; owner index k binds name k + 1. */
kraftOwnerId kraftOwnerNameOfSlot(uint64_t slot, uint32_t poolSize);
/* The pool size an embedder asks for, CLAMPED to what its slots can use:
 * at least one owner, at most `slotCount` (an owner with no slot would
 * idle).  `wanted` 0 asks for one. */
uint32_t kraftOwnerPoolClamp(uint32_t wanted, uint64_t slotCount);

/* THE ONE AppendEntries send-stamp increment.  Every AE send site goes
 * through this, so "which sites stamp" is a property of one function
 * rather than of a list that a new send path can silently fall off.
 * Every send runs on the state's owner (the checked entries that enclose
 * it), so the sequence has one writer and one reader, that owner. */
uint64_t kraftLeaderSendStampNext(kraftState *state);

/* Ship the tail to every peer this leader knows is behind: at most one
 * bounded batch per peer per call, from that peer's own matchIndex
 * (always a safe prefix start).  The pass the heartbeat runs after its
 * broadcast, for every member of either run: kraftRpcLeaderDriveCatchupOne
 * per peer. */
void kraftRpcLeaderDrainDeferredCatchup(kraftState *state);

/* THE CATCH-UP DRIVE FOR ONE PEER — INV-BEHIND-REPAIRED-BY-ITS-ACT.
 *
 * The same admission the drain runs per peer (the apply-window refusal,
 * the one-outstanding slot and its backstop, the install, the declined-
 * batch hold, the frontier memory, the ship), callable for ONE peer by
 * the act that has just learned it is behind: an entry broadcast's skip
 * arm (eventLoopSendOneNode), so a peer that lost an ack race is shipped
 * its repair by the write that left it out — one batch outstanding, the
 * next shipped on the peer's own answer — and never waits for the beat.
 * A peer this log cannot feed by entries (it needs an install) is driven
 * the same way: one request occupies its slot, and a declined request
 * leaves an INSTALL AWAIT that declines every later drive in O(1) until
 * its own release re-drives the peer (kraftInstallAwait, kraft.h), so a
 * write stream re-asks nothing.
 *
 * O(1) when it ships nothing (a batch is out, or the peer's last answer
 * took nothing and it has not answered since): two acquire loads, one
 * exchange, a clock read, the slot's fields, two uncontended bound reads
 * (the guard's install-need read and the drive's own), one relaxed
 * counter add.  No line is written for a decline.
 *
 * Threading: the state's owner, inside the act that writes the peer's
 * record (the mint's broadcast, the heartbeat's drain). */
void kraftRpcLeaderDriveCatchupOne(kraftState *state, kraftNode *node);

/* Private API for log appending: the STORE ONLY, inside a transaction
 * its caller holds open (the leader's and the follower's brackets).
 * KVIDX_OK, KVIDX_ERROR_DUPLICATE_KEY for an occupied index (the leader
 * names it INDEX_OCCUPIED), else the insert's failure class (LOCKED is
 * STORE_BUSY, anything else STORE_FAILED). */
[[nodiscard]] kvidxError kraftLogAppendRow(kraftState *state,
                                           kraftRpcUniqueIndex index,
                                           kraftTerm term, kraftStorageCmd cmd,
                                           const void *data, uint64_t len);

/* THE ONE DOOR for a consensus-log mutation that owns its whole
 * transaction — an append (the forced configuration entry at promotion,
 * the standalone submit, the genesis entry) or a delete
 * (kraftLogRemoveDurable below: the truncation's prefix, the install's
 * body, the boot's completion of an interrupted cut).
 *
 * ONE RULE, THREE SHAPES: a consensus-log row is inserted or deleted
 * only inside an EXCLUSIVE bracket the mutating thread opened on that
 * log.
 *   - this door, for a mutation that owns a single-statement
 *     transaction;
 *   - the leader's and the follower's brackets (leaderLogTxnOpen,
 *     the follower's Begin in processAppendEntries), around
 *     kraftLogAppendRow for a batch and around their conflict removals;
 *   - the standalone writer's own bracket: the embedder's writer handed
 *     the log by kraftRpcLeaderPersistCustomV2Ex's standalone arm opens
 *     it before its first row, and where it cannot refuse its batch a
 *     refused Begin is its fail-stop, taken before any row.
 * A refused Begin writes nothing; nothing waits for another holder.
 *
 * Begin, append, Commit; on a failed append or commit the transaction
 * is Aborted; the terminal is published (kraftLogTxnWakePublish) after
 * it completes.  Returns true only when the row is COMMITTED by a
 * transaction this thread opened, so it can never ride another thread's
 * transaction and no rollback it does not own can take it back.
 *
 * `*out_why` (may be NULL) names a false in the submit vocabulary:
 * BEGIN_FOREIGN (the exclusive Begin was refused — a transaction or a
 * claim stands on the connection; nothing was opened, nothing waits),
 * INDEX_OCCUPIED (the store refused the row), TXN_COMMIT_FAILED.  The
 * log tail is NOT restated here: the caller restates it after a true
 * return (INV-LOG-TAIL-DURABLE). */
bool kraftLogAppendDurable(kraftState *state, kraftRpcUniqueIndex index,
                           kraftTerm term, kraftStorageCmd cmd,
                           const void *data, uint64_t len,
                           kraftSubmitRefusal *out_why);

/* THE DOOR'S DELETE: the rows THROUGH `n` (index <= n) or FROM `n`
 * (index >= n) removed in a transaction this call opens, over the same
 * body as kraftLogAppendDurable.  True only when the removal is
 * COMMITTED by that transaction (an empty range is a committed no-op);
 * false removed NOTHING — the Begin was refused (BEGIN_FOREIGN: a
 * transaction or a claim stands on the connection, so the delete can
 * never ride it and no holder's commit or rollback decides it), or the
 * statement (OTHER) or the commit (TXN_COMMIT_FAILED) failed and was
 * aborted.  "Nothing" is what kraft can read: a failed commit's removal
 * can still take effect after a crash on a store whose commit can fail
 * after its record is durable (kraft.h, TXN_COMMIT_FAILED).  Nothing
 * waits for another holder.
 *
 * DURABLE ONLY INSIDE A ROUND: the removal's bracket commits through
 * kvidxBeginTxnDurable while a membership round is open, and outside one
 * as the log was opened.  So a caller that removes a configuration row
 * (GENESIS, FORCED, or a round's START or END) outside a round writes a
 * bound record FIRST, one a later boot completes the removal from, and
 * removes after it: a REMOVE_THROUGH follows a CUT record the device
 * takes before it (kraft.h, orderSnapshotBound); a REMOVE_FROM follows
 * the install's or the boot's durable record, the resume's among them
 * (kraftStatePersistSnapshotBound, boundSeatCut_). */
typedef enum kraftLogRemoveRange {
    KRAFT_LOG_REMOVE_THROUGH = 0,
    KRAFT_LOG_REMOVE_FROM,
} kraftLogRemoveRange;
bool kraftLogRemoveDurable(kraftState *state, kraftLogRemoveRange range,
                           kraftRpcUniqueIndex n, kraftSubmitRefusal *out_why);

/* Private API for updating record of majority-replicated index points
 * as well as applying properly replicated index points to local state machine.
 */
void kraftUpdateCommitIndex(kraftState *state, kraftRpcUniqueIndex N);

/* ITS TWO HALVES, for a leader, which tells its followers of the commit
 * between them (rpcLeader.c, commitAdvanceGuarded).
 *
 * Advance: store the commit index, note the term's first commit, finish a
 * committed configuration change.  Applies nothing.  True iff the commit
 * index moved.  N is not 0.
 *
 * Apply: one bounded pass over what is committed and not applied.  Or, the
 * pass handed to the state's owner (kraft.h, `ownerId`), for the ONE caller
 * that cannot apply on its own thread: a sole-voter submit whose submitting
 * thread is inside the durable store's write section (see
 * kraftInternals.apply.inline_unsafe).  The entries are committed all the
 * same, this node being the quorum, and the re-drive clock is armed due NOW,
 * so the owning thread applies on its next pass. */
bool kraftCommitIndexAdvance(kraftState *state, kraftRpcUniqueIndex N);
void kraftApplyCommitted(kraftState *state);
void kraftApplyCommittedDefer(kraftState *state);

/* THE per-index apply body, shared by kraftApplyCommitted (rpc.c) and the
 * standalone commit advance (kraftStandaloneCommitThrough).  Precondition:
 * commitIndex > lastApplied.  Advances lastApplied by one and either
 * COMPLETES that index (read + copy + command dispatch + notify +
 * materialisation store — every index, none skipped) and returns true, or
 * HOLDS it (kvidx miss, copy allocation failure, embedder apply-false):
 * lastApplied rolled back, re-drive clock armed, returns false — the
 * caller must stop walking, entries are ordered.  Same-thread-only
 * with every other writer of commitIndex/lastApplied. */
bool kraftApplyNextCommittedIndex(kraftState *state);

/* THE STANDALONE COMMIT ADVANCE.  A single voter is its own quorum, so on
 * a STANDALONE state every index its owner mints is committed in the act
 * that mints it, and applied there unless an index below it is held.
 * Standalone commitIndex advances only here, called by the two standalone
 * mint arms on the owner (kraftSubmit's, and the embedder writer's in
 * kraftRpcLeaderPersistCustomV2Ex), and in the embedder's boot drain; the
 * owner is the state's one commit-advance driver, so the single-writer
 * contract of kraftApplyNextCommittedIndex holds.  The caller tests the
 * mode: neither form reads it.  The live backlog is a held index plus
 * every writer range minted behind it, and it is walked UNBUDGETED when
 * the hold clears: a standalone state has no heartbeat for a pass budget
 * to protect and no other thread to resume on, and a second driver would
 * be the exact single-writer race the contract forbids.  Neither form
 * latches F(term): its readers are a raft leader's and the readIndex
 * awaits, which a standalone state never runs.
 *
 * kraftStandaloneCommitThrough: commitIndex raised (never lowered) to
 * `through`, the config-undo funnel, then the per-index body until
 * applied reaches commit or an index is HELD, which the next mint's
 * advance re-probes first.
 *
 * kraftStandaloneCommitWriterRange: the embedder writer's rows
 * [`from`, `through`], minted at `term` (consensus.currentTerm, read once
 * by the arm before its writer ran).  On a STANDALONE state they are
 * LOCAL_INDEX rows with no body (kraft.h, kraftStandaloneWriter), each
 * written after the data it indexes, so there is nothing to read back or
 * apply.  With applied at `from - 1` (nothing held, nothing waiting below
 * the range) the range is committed and the per-index body's LOCAL_INDEX
 * effects run ONCE at `through`, in the body's order: one applied and one
 * materialized edge for the whole range, as an install reports its
 * covered prefix.  Otherwise it is kraftStandaloneCommitThrough, so a held
 * index below the range is re-probed first and never skipped.  An empty
 * range does nothing.  Debug builds read every row of the range and
 * assert LOCAL_INDEX; release builds read none. */
void kraftStandaloneCommitThrough(kraftState *state,
                                  kraftRpcUniqueIndex through);
void kraftStandaloneCommitWriterRange(kraftState *state,
                                      kraftRpcUniqueIndex from,
                                      kraftRpcUniqueIndex through,
                                      kraftTerm term);

/* Private API to other Kraft RPC Types */
void kraftRpcReplyError(kraftState *state, kraftRpcStatus status, kraftRpc *rpc,
                        kraftRpcUniqueIndex installFloor);
void kraftRpcReplyNoBody(kraftState *state, kraftRpcCmd cmd, kraftRpc *rpc);
/* The OK names the match point as a POSITION: `matchDigest` is this log's
 * chain digest at (matchIndex, matchTerm), carried as previousDigest. */
void kraftRpcReplyAppendEntriesOK(kraftState *state, kraftRpc *rpc,
                                  kraftRpcUniqueIndex matchIndex,
                                  kraftTerm matchTerm, uint64_t matchDigest);
bool kraftRpcPopulate(kraftState *state, kraftRpc *rpc);

#endif /* KRAFT_RPC_H */
