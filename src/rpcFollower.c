#include "rpcFollower.h"
#include "kraftLogTxnWake.h"
#include "rpc.h"
#include <inttypes.h>
#include <stdio.h>

/* Compile-time debug toggle for follower-side AppendEntries
 * processing.  Flip 0 → 1 locally to trace incoming RPC fields,
 * decoded entries, and OK reply matchIndex.  Saved from `#450`
 * deep-dive (decoder pre-advance bug; "REPLY OK matchIdx=0" on
 * every entry was the smoking gun).  Per-file convention matches
 * `feedback_no_scattered_debug_in_deps.md`. */
#ifndef KRAFT_FOLLOWER_DEBUG
#define KRAFT_FOLLOWER_DEBUG 0
#endif
#if KRAFT_FOLLOWER_DEBUG
#define FOLLOWER_LOG(fmt, ...)                                                 \
    fprintf(stderr, "[kraft-follower] " fmt "\n", ##__VA_ARGS__)
#else
#define FOLLOWER_LOG(...) ((void)0)
#endif

/* IS THIS THREAD INSIDE THE FOLLOWER'S AppendEntries LOG TRANSACTION?
 *
 * The leader level's twin (rpcLeader.c, kraftLeaderLogAppendOnThisThread):
 * a level raised across exactly the follower's bracket, so the durable
 * store can NAME its holder from a POSITIVE fact about the calling
 * thread rather than from the thread's identity.  Under one owner per
 * group the thread that runs this bracket also runs the leader's
 * appends, the one log door's brackets and the inline apply, so "which
 * thread" no longer says "which role".
 *
 * Raised BEFORE the Begin (the store consults its holder-class probe
 * from inside the Begin), lowered again if the Begin is refused, and
 * lowered after each terminal of followerLogTxnCommit — every return
 * after the Begin passes through it.  A DEPTH, floored on the leave, for
 * the same reason the leader's is. */
static __thread uint32_t t_follower_log_txn_depth;

bool kraftFollowerLogAppendOnThisThread(void) {
    return t_follower_log_txn_depth > 0;
}

static inline void followerLogTxnLeave_(void) {
    if (t_follower_log_txn_depth > 0) {
        t_follower_log_txn_depth--;
    }
}

/* THE FOLLOWER'S BRACKET OPENER: the holder level raised BEFORE the Begin
 * (the store names the bracket from inside it), the chain bracket opened
 * on success, the level lowered on refusal.  `durable`: the bracket's
 * commit is on the device before it returns (kvidxBeginTxnDurable).  A
 * refusal leaves the log unanswered (kraft.h, `logChain`): whether it
 * opens is asked again by the next frame of any kind, so a member that
 * cannot append is silent to every frame, and its leader reads that
 * silence. */
[[nodiscard]] static kvidxError followerLogTxnOpen_(kraftState *state,
                                                    const bool durable) {
    t_follower_log_txn_depth++;
    const kvidxError begun = durable
                                 ? kvidxBeginTxnDurable(KRAFT_ENTRIES(state))
                                 : kvidxBeginTxn(KRAFT_ENTRIES(state));
    if (begun == KVIDX_OK) {
        kraftLogChainBracketOpen(state);
    } else {
        state->logChain.answered = false;
        followerLogTxnLeave_();
    }
    return begun;
}

/* WHAT ONE BRACKET DID TO THE CONFIGURATION, for its commit-failure
 * abort (the one follower arm that discards rows after their folds ran).
 * Two handler locals, read from memory and never from the store:
 *   `first`       the lowest index the bracket appended at or removed
 *                 from (0: neither), every row at or above it this act's;
 *   `refoldOwed`  true when an entry it appended folded with no journal
 *                 record the undo can take back — a whole entry (GENESIS,
 *                 FORCED), a round row with no record, or an END a START
 *                 of this same bracket completed (the completion detaches
 *                 its record) — or when the conflict arm removed rows.
 * The abort rolls the configuration back from `first`, then re-folds the
 * prefix when `refoldOwed` and folds forward any suffix the abort
 * restored; a read that fails there raises the configuration latch from
 * `first` (kraftStateConfigRefoldOwe). */
typedef struct followerBatch_ {
    kraftRpcUniqueIndex first;
    bool refoldOwed;
    /* The open bracket commits durably (followerLogTxnOpen_). */
    bool durable;
} followerBatch_;

static inline void followerBatchTouch_(followerBatch_ *batch,
                                       const kraftRpcUniqueIndex idx) {
    if (batch->first == 0 || idx < batch->first) {
        batch->first = idx;
    }
}

/* THE REPORT RECORD's one writer of a raise (contract at
 * kraftState.followerReport): the match point this OK confirms, kept as
 * the MAXIMUM within one (term, leader).  The maximum, not the latest,
 * because the leader's commit notice is anchored at ITS record of this
 * node's match point, which can trail what this node already confirmed;
 * that notice's match point is the anchor, and a report built from it
 * would credit less than this node has proven.  A (0, 0) OK — the
 * defensive fallbacks above — confirms nothing and records nothing. */
static void followerReportRecordNote_(kraftState *state, const kraftRpc *rpc,
                                      const kraftRpcUniqueIndex matchIndex,
                                      const kraftTerm matchTerm,
                                      const uint64_t matchDigest) {
    if (!rpc->src || matchIndex == 0) {
        return;
    }
    const kraftTerm term = kraftNodeTermRelaxed(state->self);
    const kraftNodeId leaderId = rpc->src->nodeId;
    if (state->followerReport.term != term ||
        state->followerReport.leaderId != leaderId ||
        matchIndex > state->followerReport.matchIndex) {
        state->followerReport.term = term;
        state->followerReport.leaderId = leaderId;
        state->followerReport.matchIndex = matchIndex;
        state->followerReport.matchTerm = matchTerm;
        state->followerReport.matchDigest = matchDigest;
    }
}

/* THE REPORT RECORD's one lowering: a log tail restated below the
 * recorded match point means this node no longer holds the
 * entry the record names, so the record licenses no report until the
 * next OK re-establishes one. */
static void followerReportRecordClampToTail_(kraftState *state) {
    kraftRpcUniqueIndex tailIndex = 0;
    kraftTerm tailTerm = 0;
    kraftNodeLogTailLoad(state->self, &tailIndex, &tailTerm);
    if (state->followerReport.matchIndex > tailIndex) {
        state->followerReport.matchIndex = 0;
        state->followerReport.matchTerm = 0;
        state->followerReport.matchDigest = 0;
    }
}

/* Close the follower's AppendEntries log transaction with the commit
 * result CHECKED.  The old bare `kvidxCommit(...)` discarded the
 * result — the follower-side twin of the fixed leader-side unchecked
 * commit: on failure the appended rows were never durable, yet the OK
 * reply still advanced the leader's matchIndex (a NON-DURABLE ack
 * counted toward quorum durability), commitIndex advanced and applied
 * off rows pending in the still-open transaction, and the leaked open
 * transaction wedged every subsequent AppendEntries Begin on this
 * connection forever ("foreign owner" refusals whose owner was our own
 * dead transaction).
 *
 * On commit failure: ABORT the transaction so the connection is
 * usable again, then restate the log tail (currentIndex/currentTerm) from
 * the chain the abort left.  Returns false so the caller replies MISMATCH
 * instead of OK — the leader retransmits, which is the bounded retry.
 *
 * THE CONFIGURATION FOLLOWS THE LOG BACK (followerBatch_): the batch's
 * folds ran per entry inside the bracket, so the abort rolls them back
 * from the batch's first index, re-folds the prefix when a record-less
 * fold may stand, and folds forward any suffix the abort restored — in
 * that order, the wake published after them, so no woken consumer reads
 * a fold over an aborted row.  A read those need that fails raises the
 * configuration latch from that index (the group answers nothing until a
 * driver re-derives it); a healthy store raises nothing.
 *
 * BOTH TERMINALS PUBLISH, for the same reason the leader's two do
 * (rpcLeader.c): a submit that refused re-mintably — STALE_MINT /
 * INDEX_OCCUPIED / BEGIN_FOREIGN — re-submits after whichever
 * transaction owns this log connection ENDS, and this transaction is
 * one of them.  This path is not the leader's mint, so it can hold the
 * connection while a submit on another state of the very same node
 * runs.  A terminal reachable without a publish is an edge its
 * consumers never see — the one process-wide edge is only complete if
 * every closer publishes — so a consumer parked for it would stay
 * parked against a connection that is already free.
 *
 * Published AFTER the terminal completes, so a consumer the observer
 * reaches re-reads a connection that is already free. */
static void followerLogTxnAbort_(kraftState *state,
                                 const followerBatch_ *batch) {
    kvidxAbort(KRAFT_ENTRIES(state));
    /* The aborted rows' chain changes go with them. */
    kraftLogChainBracketClose(state, false);
    followerLogTxnLeave_();
    if (batch && batch->first != 0) {
        /* THE STORE DECIDES WHICH ROWS STAND: a commit may land its rows
         * and answer false for what the embedder owes beside them.  The
         * chain is restated from the batch's first index, as the
         * configuration below it is, so a re-delivery finds the entries
         * that stand in place. */
        kraftLogChainRestateFrom(state, batch->first);
        const kvidxError rederived = kraftStateConfigRederiveReadFrom(
            state, batch->first, batch->refoldOwed);
        if (rederived != KVIDX_OK) {
            kraftStateConfigRefoldOwe(state, batch->first, rederived);
        }
    }
    kraftLogTxnWakePublish();
    if (!kraftStateRefreshLogTail(state)) {
        /* A failed read keeps the prior tail; the clamp below runs on it,
         * and the next terminal restates it. */
        D("follower abort: tail unchanged (its read failed)");
    }
    followerReportRecordClampToTail_(state);
}

static bool followerLogTxnCommit(kraftState *state,
                                 const followerBatch_ *batch) {
    if (kvidxCommit(KRAFT_ENTRIES(state))) {
        /* THE BATCH'S CHAIN CHANGES PUBLISHED with the rows they name,
         * before the tail is restated from them. */
        kraftLogChainBracketClose(state, true);
        followerLogTxnLeave_();
        kraftLogTxnWakePublish();
        /* INV-LOG-TAIL-DURABLE: the tail is restated here, after the
         * commit that made this batch durable and on every follower
         * terminal that lands rows (the partial-batch returns above
         * included), never per insert inside the open transaction.  From
         * the chain just published rather than from the last appended pair
         * because a batch may have truncated before it appended.  While the
         * chain is unfolded the store is read, and a failed read restates
         * nothing: the tail is unchanged, the prior one stands (it names no
         * row past the committed ones), the clamp runs on it, and the next
         * frame of any kind asks the log again. */
        if (!kraftStateRefreshLogTail(state)) {
            state->logChain.answered = false;
            D("follower commit: tail unchanged (its read failed)");
        }
        followerReportRecordClampToTail_(state);
        return true;
    }
    kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries COMMIT FAILED — "
                 "aborting the log transaction, refusing the batch (no ack "
                 "advances on non-durable rows; leader retransmits)\n");
    followerLogTxnAbort_(state, batch);
    return false;
}

/* THE SPLIT: a bracket about to append or remove a configuration
 * row is made durable here.  The rows it already holds commit (a prefix
 * of the leader's entries over a previous position the gate verified,
 * the shape every partial-commit arm already leaves), and a durable
 * bracket opens for the rest of the frame; a store takes a durability
 * setting only between transactions, which this commit provides.  A log
 * with no durable Begin (`beginDurable` NULL: its commits are as durable
 * as its open) is not split, so its brackets are exactly today's.  False
 * when either step failed: no bracket is open, the committed prefix
 * stands, the refusal is counted silent, and the caller sends NO reply,
 * as for any refused Begin (the leader retransmits). */
static bool followerBatchMakeDurable_(kraftState *state,
                                      followerBatch_ *batch) {
    if (batch->durable || !KRAFT_ENTRIES(state)->interface.beginDurable) {
        return true;
    }
    if (!followerLogTxnCommit(state, batch)) {
        kraftNoteFollowerAppendRefusedSilent();
        return false;
    }
    *batch = (followerBatch_){0};
    const kvidxError begun = followerLogTxnOpen_(state, true);
    if (begun != KVIDX_OK) {
        kraftNoteFollowerAppendRefusedSilent();
        kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries REFUSED: the "
                     "durable bracket for a configuration row was not "
                     "granted (%s: %s) — the prefix stands committed, NO "
                     "REPLY sent, leader retransmits\n",
                     kraftSubmitRefusalName(kraftSubmitRefusalOfBegin(begun)),
                     kvidxErrorString(begun));
        return false;
    }
    batch->durable = true;
    return true;
}

void kraftFollowerWithholdMatchIndexSet(kraftState *state, bool armed,
                                        uint64_t budgetMs) {
    if (!state) {
        return;
    }
    /* MANDATORY expiry: armed with a positive budget stamps a deadline in
     * state's clock (kraftStateNowMs), measured from this call; a zero budget
     * or DISARM releases — kraftReadIndexConfirmHoldSet's expiry
     * discipline (whose window instead begins at its caller's instant).
     * Relaxed: the
     * stamp is a self-contained value the transport thread re-reads on
     * every AppendEntries — no other memory is published with it. */
    atomic_store_explicit(
        &state->config.testWithholdMatchIndexUntilMs,
        (armed && budgetMs) ? kraftStateNowMs(state) + budgetMs : 0,
        memory_order_relaxed);
}

/* True while the follower-side matchIndex-advance withhold is armed AND
 * still within its mandatory expiry.  Read on the transport thread from
 * processAppendEntries; the deadline is re-checked every heartbeat, so
 * the expiry needs no separate timer.  The 0 default short-circuits
 * before the clock call, so an unarmed node pays one relaxed load. */
static bool followerWithholdMatchIndexActive_(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testWithholdMatchIndexUntilMs, memory_order_relaxed);
    return until != 0 && kraftStateNowMs(state) < until;
}

bool kraftFollowerWithholdMatchIndexArmed(const kraftState *state) {
    return state != NULL && followerWithholdMatchIndexActive_(state);
}

/* THE CATCH-UP REPLY WITHHOLD's setter — INV-CATCHUP-BOUNDED-REPAIR's
 * inducer, contract at `config.testCatchupWithholdReplyUntilMs`.
 *
 * A ZERO BUDGET IS REFUSED rather than armed: a deadline in the past
 * reads ARMED to the verb and holds nothing, which is the one state a
 * fixture cannot tell from a hook that never landed.  The callback is
 * installed BEFORE the deadline and removed AFTER it, so a reply arm
 * that observes the level always observes a callback to fire, and a
 * DISARM never leaves one installed over a released level. */
bool kraftFollowerCatchupWithholdReplySet(kraftState *state, bool armed,
                                          uint64_t budgetMs,
                                          void (*fired)(kraftState *state)) {
    if (!state) {
        return false;
    }
    if (armed && budgetMs == 0) {
        return false;
    }
    if (armed) {
        /* THE ARM-TIME MATCH POINT (kraft.h): this node's log end now,
         * the position every heartbeat answered under the level reports
         * at most, so the leader's record cannot rise through a
         * tail-anchored heartbeat while the batch is withheld. */
        atomic_store_explicit(
            &state->config.testCatchupWithholdReplyArmMatch,
            (uint64_t)kraftNodeCurrentIndexAcquire(state->self),
            memory_order_relaxed);
        atomic_store_explicit(&state->config.testCatchupWithholdReplyFired,
                              fired, memory_order_relaxed);
        atomic_store_explicit(&state->config.testCatchupWithholdReplyUntilMs,
                              kraftStateNowMs(state) + budgetMs,
                              memory_order_relaxed);
        return true;
    }
    atomic_store_explicit(&state->config.testCatchupWithholdReplyUntilMs, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&state->config.testCatchupWithholdReplyFired, NULL,
                          memory_order_relaxed);
    atomic_store_explicit(&state->config.testCatchupWithholdReplyArmMatch, 0,
                          memory_order_relaxed);
    return true;
}

/* True while the catch-up reply withhold is armed AND still within its
 * mandatory expiry.  Read on the transport thread once per
 * AppendEntries that carried entries; the 0 default short-circuits
 * before the clock call, so an unarmed node pays one relaxed load. */
static bool followerCatchupWithholdReplyActive_(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testCatchupWithholdReplyUntilMs, memory_order_relaxed);
    return until != 0 && kraftStateNowMs(state) < until;
}

/* THE COMMIT WITHHOLD, as a LEVEL rather than a hook.
 *
 * The fixture hook above and the embedder's announced PAUSE are the
 * same mechanism seen from two sides — one withholds a matchIndex
 * advance for a test, the other because the operator asked this node to
 * stand down — so they share ONE predicate and one arm.  Leaving the
 * advance in place under a pause would let a paused node's ack carry an
 * entry to commit, and a paused MAJORITY would still commit: the verb
 * would then model nothing.  Withholding is also what makes the paused
 * node's own log lag benign, because it never claims durability it
 * declined to take.
 *
 * PAUSED is checked SECOND so an unarmed, unpaused node still pays only
 * the hook's one relaxed load on the common path. */
static bool followerWithholdMatchIndex_(const kraftState *state) {
    if (followerWithholdMatchIndexActive_(state)) {
        return true;
    }
    if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
        return true;
    }
    /* THE APPLY WINDOW (config.applyWindowEntries): this member holds its
     * window of committed-but-unapplied entries, so it accepts no more
     * until its apply advances.  The same non-advancing OK answers the
     * leader, and the frame's flag tells it to ship nothing until a frame
     * clears it.  Committed entries only: each is appliable without the
     * leader, so the hold ends on this member's own apply edge. */
    return kraftStateApplyWindowFull(state);
}

/* THE ONE COMMITTED-CONFLICT DISPOSITION.  A leader frame names entry
 * (d, frameTerm) where this log holds a different COMMITTED entry
 * (d, storedTerm): another term, or the same term over another prefix
 * (the chain digests differ, INV-A-LOG-POSITION-IS-ITS-PREFIX).  `d` is
 * the divergence index — the loop meets entries in index order above a
 * previous position this log holds — or, where a digest is the evidence,
 * the position at or below which the two prefixes first differ.  Leader
 * Completeness makes this unreachable while every acked entry persists,
 * every (term, vote) persists and every electorate is a true majority,
 * so reaching it means a durability lie, a same-term content divergence
 * (two leaders of one term) or a forced quorum was observed: counted
 * ONCE per (group, member, process) on the MUST-STAY-ZERO rail.  Both
 * answers refuse the whole RPC (nothing appended or truncated, commit
 * unmoved).  Write R for the RPC's term, s for storedTerm, T for
 * frameTerm.
 *
 * SIX ARMS REACH IT, one verdict:
 *   - an entry contradicting a committed body entry by term, or by chain
 *     digest under an equal term (the decode loop, d = its index);
 *   - an entry contradicting the CUT bound's own entry by term, or the
 *     covered entries' fold contradicting the bound's digest under an
 *     equal term (the decode loop, d = the bound);
 *   - a previous position contradicting the CUT bound by term or digest
 *     (the §5.3 gate's CUT arm, d = the bound);
 *   - a previous position this log holds by its pair at or below its
 *     commit index whose digest the frame contradicts (the §5.3 gate,
 *     d = prev: the prefixes differ at or below it, T = s);
 *   - an install's covered position held by its pair over another prefix
 *     (the install check, kraftFollowerPositionConflict, d = covered).
 * A CUT bound IS a committed entry — compaction cuts at or below the store
 * floor, which is at or below applied and commit (kraftStateCutCapture,
 * kraftStateTruncateBefore), and an install's bound is its frame's covered
 * pair, at or below the producing leader's applied commit — so the proof
 * below applies to (cutBound, cutTerm) verbatim, and below the bound a
 * divergence shows as a term or digest mismatch AT it (the chain folds
 * every predecessor).  A digest mismatch at prev <= commit is a committed
 * fork: the chain names the whole prefix, so the two logs differ at some
 * index at or below prev, which is at or below commit.  For a healthy
 * member every arm is unreachable (PD-2: under the three premises an
 * equal pair is an equal prefix and an equal digest), so routing them
 * through here changes no verdict.
 *
 *   REBUILD — R > s and T != s, on a state a conflict rebuilds
 *     (kraftStateConflictRebuilds: install authority, no declared hold).  The
 *     rule reads the RPC's term, never T's order against s.  THE PROOF
 *     takes two premises: (b) every voter's (term, votedFor) persists,
 *     and (c) every electorate is a true majority.  Entry durability (a)
 *     may lie anywhere.  Claim: no majority M durably held (d, s)
 *     through the elections of every term in (s, R].  By induction on a
 *     term u in (s, R], every leader of u holds (d, s):
 *       - its electorate meets M at some m (c); m's vote persists (b),
 *         and m appended (d, s) under s < u, so when it voted its last
 *         entry (lt_m, li_m) had lt_m >= s and li_m >= d;
 *       - the election restriction (rpcLogReadIsEqualOrGreaterThanSelf,
 *         rpc.c) puts the leader's last entry (lt, li) at or above it;
 *       - lt > lt_m: that entry was written by lt's leader, unique by
 *         (b), with lt in (s, u); by induction it holds (d, s), and it
 *         appends only above its tail, so the leader of u holds its
 *         prefix through li > d, which contains (d, s);
 *       - lt == lt_m: both entries come from that term's one leader and
 *         li >= li_m, so the leader of u holds m's prefix, (d, s) in it.
 *     So R's leader holds (d, s), and its frame contradicts it: the
 *     stored entry is a ghost no future quorum includes, whatever T is.
 *     Entries cannot replace an applied prefix: the refusal names INSTALL
 *     FLOOR 1, the least floor that still asks an install: any position
 *     the leader can state at or above its bound.  That position is at or
 *     below the producing leader's applied commit, so committed on its
 *     history; the leader's log holds every entry above the position (it
 *     is at or above the leader's bound) and feeds them by ordinary
 *     appends.  An acknowledgement this member gave below d may have
 *     carried an EARLIER leader's commit, which this leader's applied
 *     index can lag (it commits by count only an entry of its own term,
 *     the §5.4.2 rule, rpcLeader.c), so the seat must not vote from a
 *     position below such an entry: the re-host's record carries the
 *     ACKNOWLEDGED FLOOR (d - 1, its term), stamped from this latch
 *     (kraftStateBoundStampAcknowledged, rpc.c), and the seated state
 *     votes from it and starts no candidacy until its log reaches d - 1
 *     (kraft.h, kraftState.ackFloorIndex).  A commit at or above d rested
 *     on acknowledgements the proof above shows were not durable, and no
 *     floor makes a winner hold it.  The leader ships no entry here and
 *     drives the install chain: while this latch reads REBUILD the member
 *     answers no install from its own log (the install check, rpc.c), so
 *     the install is refused NOT_EMPTY on this store (answered once,
 *     floor 0: the member re-hosts), the re-host to a seat at the refused
 *     install's own covered pair, which the seat announces as its floor,
 *     the second install into the empty store.  What the member loses:
 *     its applied entries the leader's log does not hold at their index,
 *     which a leader can lack only because an acknowledgement was not
 *     durable, a quorum was forced, or a device lied about a flush.
 *
 *   HOLD — the RPC's term does not exceed the stored entry's term, or
 *     the entry term equals it; counted the same.  Under (b) neither is
 *     reachable here: s's unique leader wrote (d, s) and never deletes
 *     its own entry (so R == s cannot contradict it; R < s cannot pass
 *     the term adoption), and one term writes one entry per index (so
 *     T == s over another prefix needs two leaders of s).  Reaching
 *     either proves (b) broke — two leaders of one term, whose lineages
 *     an equal pair no longer separates; the chain digest tells the
 *     prefixes apart, but nothing tells which copy is the group's.
 *     HOLD is the only answer, with no in-protocol release: the
 *     operator's FORGET+GROW of the held member re-hosts it.  A state
 *     a conflict does not rebuild (kraftStateConflictRebuilds false: no
 *     install authority, or authority with the embedder's declared hold
 *     — a state installed only while EMPTY whose acknowledgements are
 *     durable; one whose acknowledgements are not re-hosts instead) holds
 *     too, on either class: a re-seat from index 1 would need its state
 *     rebuilt
 *     in process, and the bus it folds into is built once, its log-apply
 *     frontier only rises and its restored watermark is set once
 *     (clusterInfoBus.c).  ITS PROVABLE CLASS IS REBUILT AT THE NEXT
 *     BOOT: when REBUILD's predicate (R > s and T != s) holds computed
 *     without the rebuild declaration, the record the rise hands the
 *     embedder (persistState.saveCommittedConflict) carries the provable class,
 *     and that member's next boot cuts its log at d and re-derives its
 *     state from [1, d - 1] — the boot is the constructor the in-process
 *     re-seat lacks.  The equal-term HOLD is recorded as held, restored
 *     as HOLD by every activation until its divergence ends, and stays
 *     the operator's.  A held member stops at the fork point and
 *     WITHHOLDS APPENDS: its latch reads HOLD, which every frame it sends
 *     announces (kraftRpcPopulate), so its leader ships it nothing and
 *     never walks it back from index 1; retransmits that still arrive
 *     meet this arm uncounted.
 *
 *   THE LATCH (committedConflictLatch) is released by a write here —
 *     REBUILD or HOLD, rising only, HOLD dominating — and acquired off
 *     the owner by every read class, which refuses while it stands.  A
 *     latch already at HOLD names no floor, whatever a later frame's
 *     verdict: the member is held.  EVERY CHANGE OF ITS VALUE IS
 *     RECORDED — the rise and the REBUILD -> HOLD escalation — and so is
 *     every frame that names a lower divergence or weakens a PROVABLE
 *     record to HELD, so the record states the latch with its least d
 *     and weakest class, and the next activation restores that latch,
 *     never a weaker one (kraftStateRestorePersistentCommittedConflict);
 *     a frame that changes none of them records nothing.
 *
 *   ANCHORED HEARTBEATS.  The leader anchors every heartbeat per peer: at
 *     the entry before the peer's nextIndex, or at its own CUT bound when
 *     that next lies at or below the bound (eventLoopSendOneNode, rpc.c).
 *     An anchor naming an index of a body-held member's log at another
 *     term takes the §5.3 gate's plain prev-mismatch arm
 *     (kraftRpcProcessFollower): refused with floor 0, no disposition —
 *     no rail, no latch, no floor — so the leader's PEER await, which
 *     only a non-zero floor releases, stands from a re-host's floor-0
 *     answer to its seat.  An anchor whose position matches (pair and
 *     digest) enters the decode loop with no entries, where no arm of
 *     this disposition runs.  The disposition is reached only by an ENTRY
 *     contradicting a committed one (the decode loop), by a prev AT a CUT
 *     bound at another term or digest (the gate's CUT arm), or by a prev
 *     at or below commit held by its pair under another digest (the
 *     gate's digest arm) — and the CUT arm IS reached by every anchored
 *     heartbeat to a member whose contradicted entry is its bound, which
 *     is why a re-hosting state answers nothing here to the leader of the
 *     install it answered (kraftState.rehostAnsweredTerm, at the reply
 *     below).
 *
 * NO LOG TRANSACTION IS CLOSED HERE.  The decode loop's arms close their
 * own first (followerCommittedConflictInLoop_); the §5.3 gate's CUT arm
 * runs before the loop's Begin, where an open transaction on the shared
 * connection is a FOREIGN owner's, and committing it would make another
 * group's half-written batch durable. */
static bool followerCommittedConflict_(
    kraftState *state, kraftRpc *rpc, kraftRpcStatus *status,
    const kraftRpcUniqueIndex d, const kraftTerm storedTerm,
    const kraftTerm frameTerm, const bool sameTermContent,
    const uint64_t storedDigest, const uint64_t frameDigest) {
    const bool rebuilds = kraftStateConflictRebuilds(state);
    /* THE PROVABLE PREDICATE, computed WITHOUT authority: the proof above
     * reads only R, s and T, so it holds for a state that cannot be
     * installed over exactly as for one that can.  REBUILD is that
     * predicate on a state a conflict rebuilds (kraftStateConflictRebuilds);
     * on any other the same predicate is what the committed-conflict
     * record carries. */
    const bool provable = rpc->term > storedTerm && frameTerm != storedTerm;
    const bool rebuild = rebuilds && provable;
    const uint8_t was = atomic_load_explicit(&state->committedConflictLatch,
                                             memory_order_relaxed);
    const uint8_t verdict = rebuild ? (uint8_t)KRAFT_COMMITTED_CONFLICT_REBUILD
                                    : (uint8_t)KRAFT_COMMITTED_CONFLICT_HOLD;
    const uint8_t now = verdict > was ? verdict : was;
    if (now != was) {
        atomic_store_explicit(&state->committedConflictLatch, now,
                              memory_order_release);
    }
    if (was != KRAFT_COMMITTED_CONFLICT_NONE &&
        now == KRAFT_COMMITTED_CONFLICT_HOLD &&
        was != KRAFT_COMMITTED_CONFLICT_HOLD) {
        kraftLogLine("[KRAFT-INTEGRITY] COMMITTED LOG CONFLICT group=%" PRIu64
                     " node=%" PRIu64 " idx=%" PRIu64 " stored_term=%" PRIu64
                     " frame_term=%" PRIu64 " rpc_term=%" PRIu64
                     " — a member already rebuilding is now HOLDING "
                     "(withholds appends; preserve forensics)\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)d,
                     (uint64_t)storedTerm, (uint64_t)frameTerm,
                     (uint64_t)rpc->term);
    }
    if (was == KRAFT_COMMITTED_CONFLICT_NONE) {
        kraftNoteLogForkCommittedConflict();
        if (sameTermContent) {
            kraftLogLine(
                "[KRAFT-INTEGRITY] SAME-TERM COMMITTED LOG "
                "FORK group=%" PRIu64 " node=%" PRIu64 " idx=%" PRIu64
                " term=%" PRIu64 " commitIdx=%" PRIu64
                " stored_digest=%016" PRIx64 " frame_digest=%016" PRIx64
                " — the two logs hold this (index, term) over "
                "different prefixes, differing AT OR BELOW idx; "
                "HOLDING (entire RPC rejected; this node stops "
                "advancing at the fork point; preserve "
                "forensics)\n",
                (uint64_t)(uintptr_t)state->userData,
                (uint64_t)state->self->nodeId, (uint64_t)d, (uint64_t)frameTerm,
                (uint64_t)kraftStateCommitIndexRelaxed(state), storedDigest,
                frameDigest);
        } else {
            kraftLogLine(
                "[KRAFT-INTEGRITY] COMMITTED LOG CONFLICT group=%" PRIu64
                " node=%" PRIu64 " idx=%" PRIu64 " stored_term=%" PRIu64
                " frame_term=%" PRIu64 " rpc_term=%" PRIu64
                " commitIdx=%" PRIu64 " — %s\n",
                (uint64_t)(uintptr_t)state->userData,
                (uint64_t)state->self->nodeId, (uint64_t)d,
                (uint64_t)storedTerm, (uint64_t)frameTerm, (uint64_t)rpc->term,
                (uint64_t)kraftStateCommitIndexRelaxed(state),
                rebuild ? "REBUILD: refused with install floor 1; the leader "
                          "installs any position it can state over this "
                          "member (a durability lie or a forced quorum was "
                          "observed)"
                : provable
                    ? "HOLDING: a conflict does not rebuild this state; the "
                      "contradiction is provable, so the divergence index "
                      "goes to the embedder's committed-conflict record and "
                      "this member's next boot cuts its log there and "
                      "rebuilds from the surviving prefix (entire RPC "
                      "rejected; preserve forensics)"
                    : "HOLDING: the RPC's term does not exceed the "
                      "stored entry's term, or the entry term equals it — "
                      "no copy is provably the group's, and the release is "
                      "the operator's (entire RPC rejected; preserve "
                      "forensics)");
        }
    }
    /* THE RECORD STATES THE LATCH, ITS LEAST DIVERGENCE AND ITS WEAKEST
     * CLASS (persistState.saveCommittedConflict, kraft.h): offered after
     * the latch's release store above and before the refusal below, when
     * the latch's value changes (the rise, the escalation), when this
     * frame names a d below the recorded one, or when the recorded class
     * is PROVABLE and this frame is not.  The offer carries the least d
     * with the stored term there, this frame's RPC term (the largest: the
     * member adopted every earlier one) and the weakest class — HELD once
     * any frame was not provable.  A PROVABLE d is the least index this
     * log does not share, which the activation's (d) proof needs, so a
     * later provable frame below it must lower it; the control boot cuts
     * a PROVABLE record, so a later unprovable frame must weaken it.  A
     * frame that changes none of (latch, d, class) — a retransmit —
     * offers nothing.  A false return is the embedder's to count and
     * name: the refusal stands either way and nothing here depends on
     * the save. */
    const kraftRpcUniqueIndex recordedD =
        state->committedConflictRecordDivergence;
    const bool standing = recordedD != 0;
    const bool lower = standing && d < recordedD;
    const bool heldBefore = standing && state->committedConflictRecordClass ==
                                            KRAFT_COMMITTED_CONFLICT_CLASS_HELD;
    const bool weaker = standing && !provable && !heldBefore;
    if (now != was || lower || weaker) {
        const bool keep = standing && !lower;
        state->committedConflictRecordDivergence = keep ? recordedD : d;
        state->committedConflictRecordStoredTerm =
            keep ? state->committedConflictRecordStoredTerm : storedTerm;
        state->committedConflictRecordClass =
            provable && !heldBefore ? KRAFT_COMMITTED_CONFLICT_CLASS_PROVABLE
                                    : KRAFT_COMMITTED_CONFLICT_CLASS_HELD;
        if (state->internals.persistState.saveCommittedConflict) {
            (void)state->internals.persistState.saveCommittedConflict(
                state, state->committedConflictRecordDivergence,
                state->committedConflictRecordStoredTerm, rpc->term,
                state->committedConflictRecordClass);
        }
    }
    /* THE FLOOR NAMED is recorded beside the latch: the embedder seats a
     * re-host at a statement only at or above it (kraftState
     * .committedConflictFloor). */
    if (now == KRAFT_COMMITTED_CONFLICT_REBUILD) {
        state->committedConflictFloor = d;
    }
    *status = KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH;
    /* A RE-HOSTING STATE ANSWERS NOTHING HERE TO THE LEADER OF THE INSTALL
     * IT ANSWERED (kraftState.rehostAnsweredTerm; one term, one leader): it
     * already answered that install floor 0, that leader awaits the seat
     * (PEER), and the seat's announcement is the one answer owed.  A floor
     * d to it — between the floor-0 answer and the swap, an anchored
     * heartbeat at a CUT bound reaches this arm every beat — would release
     * that await and ship a second install only the swapped-out state
     * receives; with the seat's floor equal to that install's minimum the
     * strict `>` keeps it armed until a later answer names it lost, a
     * re-ask with no frame lost.  NOT floor 0 either: a plain floor-0 refusal
     * walks the leader's record below the bound, and the next heartbeat
     * anchored there matches below the CUT bound and draws an OK naming the
     * ghost pair.  Silence is a lost frame: the frame's contact counted at the
     * dispatcher, the PEER await stands, and a state put back without a seat
     * ends, under that leader, by its PEER backstop, which re-asks.  ANY OTHER
     * TERM DRAWS THE FLOOR: a re-host cancelled with this state put back live
     * (a refused bound capture, a failed swap) is never landed in place,
     * and a later leader L2 whose bound lies below d learns the install it
     * owes only from d — silent to L2, its record would never need an
     * install and the member would stay mute.  Counted with the other
     * silent refusals. */
    if (state->rehostAnsweredTerm != 0 &&
        rpc->term == state->rehostAnsweredTerm) {
        kraftNoteFollowerAppendRefusedSilent();
        return false;
    }
    /* A REBUILD names INSTALL FLOOR 1: an install of any position the
     * leader can state at or above its bound (the REBUILD text above); the
     * field keeps d. */
    kraftRpcReplyError(state, KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH, rpc,
                       now == KRAFT_COMMITTED_CONFLICT_REBUILD
                           ? (kraftRpcUniqueIndex)1
                           : (kraftRpcUniqueIndex)0);
    return false;
}

/* The disposition from INSIDE the decode loop's log transaction: the
 * transaction this frame began is closed first, then the verdict. */
static bool followerCommittedConflictInLoop_(
    kraftState *state, kraftRpc *rpc, kraftRpcStatus *status,
    const followerBatch_ *batch, const kraftRpcUniqueIndex d,
    const kraftTerm storedTerm, const kraftTerm frameTerm,
    const bool sameTermContent, const uint64_t storedDigest,
    const uint64_t frameDigest) {
    /* Result deliberately unchecked: this arm already refuses; on commit
     * failure the helper aborts + refreshes so the connection is not
     * wedged. */
    (void)followerLogTxnCommit(state, batch);
    return followerCommittedConflict_(state, rpc, status, d, storedTerm,
                                      frameTerm, sameTermContent, storedDigest,
                                      frameDigest);
}

bool kraftFollowerPositionConflict(kraftState *state, kraftRpc *rpc,
                                   kraftRpcStatus *status,
                                   const kraftRpcUniqueIndex d,
                                   const kraftTerm term,
                                   const uint64_t storedDigest,
                                   const uint64_t frameDigest) {
    /* T == s, so the predicate is false whatever R is: HOLD.  No log
     * transaction is open here (the install arm runs before any Begin). */
    return followerCommittedConflict_(state, rpc, status, d, term, term,
                                      /*sameTermContent=*/true, storedDigest,
                                      frameDigest);
}

/* THE POSITION THIS LOG HOLDS AT `idx`, for the owner inside its own
 * AppendEntries: the chain vector's view (the bracket's staged changes
 * included), or — while the vector is unfolded — the store's term with no
 * digest stated, which reads as the pair alone.  KVIDX_OK held (the
 * position written), KVIDX_ERROR_NOT_FOUND when this log holds no entry at
 * `idx` above its base, else the store read's failure class: a row whose
 * read failed is never a term and never absent, so its frame is refused
 * with no reply — a busy probe is never a MISMATCH. */
[[nodiscard]] static kvidxError
followerPositionAt_(kraftState *state, const kraftRpcUniqueIndex idx,
                    kraftLogChainPosition *pos) {
    *pos = (kraftLogChainPosition){0};
    if (kraftLogChainViewAt(state, idx, pos)) {
        return KVIDX_OK;
    }
    if (kraftLogChainFolded(state)) {
        return KVIDX_ERROR_NOT_FOUND;
    }
    uint64_t term = 0;
    uint64_t cmd = 0;
    const uint8_t *data = NULL;
    size_t len = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError got = kvidxRead(KRAFT_ENTRIES(state), (uint64_t)idx, &term,
                                     &cmd, &data, &len);
    pthread_mutex_unlock(&state->logReadLock);
    if (got == KVIDX_OK) {
        pos->term = (kraftTerm)term;
    }
    return got;
}

/* THE CONFLICT ARM'S REMOVAL's four outcomes, each read by its two
 * callers (the different-term arm and the same-term fork's self-heal). */
typedef enum followerConflictRemoval_ {
    /* The rows are gone and the configuration is the fold of the log
     * that remains: the caller re-appends the frame's entry. */
    FOLLOWER_CONFLICT_REMOVED = 0,
    /* A read failed (the check before anything moved, or the refold
     * after the trim, which latched): the prefix commits, MISMATCH. */
    FOLLOWER_CONFLICT_REFUSED_COMMIT,
    /* The store refused the trim after the rollback: the bracket aborts
     * (followerLogTxnAbort_) and re-derives, MISMATCH. */
    FOLLOWER_CONFLICT_REFUSED_ABORT,
    /* The durable bracket the removal of a configuration row needs could
     * not be opened (followerBatchMakeDurable_): nothing was removed, no
     * bracket is open, the committed prefix stands, counted silent, NO
     * reply. */
    FOLLOWER_CONFLICT_REFUSED_CLOSED,
} followerConflictRemoval_;

/* THE CONFLICT ARM'S REMOVAL, from `entryIndex` (every row at or above it,
 * all above commit): the refold check read BEFORE the rows go, the undo
 * journal's rollback, the trim, then the prefix refold when owed.
 * REMOVED when the configuration is the fold of the log that remains.
 *   - the CHECK's read failed: nothing was rolled back or removed;
 *     REFUSED_COMMIT, and the caller takes the append-failure arm (the
 *     prefix commits with every fold it made, MISMATCH);
 *   - the TRIM was refused: the rollback has already taken back the
 *     records of rows the store still holds, so committing would leave
 *     rows standing without their folds.  REFUSED_ABORT, and the caller
 *     takes the commit-failure abort, as a refused fold's trim does: the
 *     batch is touched at `entryIndex` with the refold owed BEFORE the
 *     trim, so the abort rolls back from the batch's first index,
 *     refolds the prefix and folds forward every row the store still
 *     holds (S5b: after every follower bracket's end, committed or
 *     aborted, the configuration is the fold of the log as it stands, or
 *     the group is latched by name until a driver re-derives it);
 *   - the REFOLD's read failed after the trim: the configuration is owed a
 *     re-derivation from `entryIndex`, and the latch is raised there
 *     (kraftStateConfigRefoldOwe); REFUSED_COMMIT, the caller commits the
 *     prefix, the trim included, and replies MISMATCH.  Every row at or
 *     above `entryIndex` is gone and every record at or above it popped,
 *     so the committed store ends below f and the latch names exactly the
 *     refold still owed; the next frame meets the latch, so commit cannot
 *     pass f.  Commit and latch rather than abort: an abort would restore
 *     the removed rows whose records the rollback popped, owing a forward
 *     re-fold from the same failing store. */
[[nodiscard]] static followerConflictRemoval_
followerConflictRemove_(kraftState *state, followerBatch_ *batch,
                        const kraftRpcUniqueIndex entryIndex) {
    bool refoldOwed = false;
    const kvidxError check =
        kraftLogReadRemovalNeedsRefold(state, entryIndex, &refoldOwed);
    if (check != KVIDX_OK) {
        kraftLogLine("[KRAFT-INTEGRITY] follower truncation from index "
                     "%" PRIu64 " NOT taken: its refold check could not read "
                     "the log (%s) — the prefix commits, MISMATCH\n",
                     (uint64_t)entryIndex, kvidxErrorString(check));
        return FOLLOWER_CONFLICT_REFUSED_COMMIT;
    }
    /* A REMOVED CONFIGURATION ROW IS REMOVED DURABLY: a whole entry
     * (GENESIS, FORCED) or a round row with no record leaves this log in
     * a durable bracket, in or out of a round, so a store that applied
     * past the removal never boots beside the row it replaced (a FORCED
     * entry opens no round, so the round's rule alone would not reach
     * it).  START and END rows are removed only while their round is
     * open, whose bracket is durable already. */
    if (refoldOwed && !batch->durable &&
        !followerBatchMakeDurable_(state, batch)) {
        return FOLLOWER_CONFLICT_REFUSED_CLOSED;
    }
    kraftRpcConfigUndoRollbackFrom(state, entryIndex);
    followerBatchTouch_(batch, entryIndex);
    batch->refoldOwed = true; /* an abort restores what this removed */
    if (!kraftLogTrimFrom(state, entryIndex)) {
        kraftLogLine("[KRAFT-INTEGRITY] follower truncation from index "
                     "%" PRIu64 " refused by the store — the bracket aborts "
                     "and re-derives its configuration, MISMATCH\n",
                     (uint64_t)entryIndex);
        return FOLLOWER_CONFLICT_REFUSED_ABORT;
    }
    if (refoldOwed) {
        const kvidxError refolded =
            kraftRpcConfigRefoldReadFrom(state, entryIndex);
        if (refolded != KVIDX_OK) {
            kraftStateConfigRefoldOwe(state, entryIndex, refolded);
            return FOLLOWER_CONFLICT_REFUSED_COMMIT;
        }
    }
    return FOLLOWER_CONFLICT_REMOVED;
}

/* A refused removal's bracket terminal: the abort when the trim was
 * refused, else the prefix's commit (followerConflictRemove_).  True when
 * the caller answers MISMATCH; false for CLOSED, the durable bracket the
 * removal needed not granted: no bracket is open (the split's terminal
 * already ran and counted it silent), so the frame is refused with NO
 * reply, as any refused Begin is. */
static bool
followerConflictRefusedClose_(kraftState *state, const followerBatch_ *batch,
                              const followerConflictRemoval_ removal) {
    if (removal == FOLLOWER_CONFLICT_REFUSED_CLOSED) {
        return false;
    }
    if (removal == FOLLOWER_CONFLICT_REFUSED_ABORT) {
        followerLogTxnAbort_(state, batch);
    } else {
        /* Result deliberately unchecked: already refusing; on commit
         * failure the helper aborts and re-derives. */
        (void)followerLogTxnCommit(state, batch);
    }
    return true;
}

/* `prevProven`: the gate proved this frame's previous position equal to
 * this log's by pair and chain digest (or it is index 0, the empty prefix
 * every log shares), so every entry this frame lands consecutively above
 * it is the leader's own (kraftStateLeaderVerifiedRead). */
static bool processAppendEntries(kraftState *state, kraftRpc *rpc,
                                 kraftRpcStatus *status,
                                 const bool prevProven) {
    kraftTerm entryTerm = 0;
    kraftRpcUniqueIndex entryIndex = 0;
    uint8_t *entry = NULL;
    size_t entryLen = 0;
    bool first = true;
    kraftStorageCmd originalCmd = 0;
    followerBatch_ batch = {0};
    /* Iterate over every entry in this AppendEntries RPC */
    FOLLOWER_LOG("processAppendEntries node=%" PRIu64 " prevIdx=%" PRIu64
                 " prevTerm=%" PRIu64 " leaderCommit=%" PRIu64
                 " entry=%p entryLen=%zu",
                 (uint64_t)state->self->nodeId, (uint64_t)rpc->previousIndex,
                 (uint64_t)rpc->previousTerm, (uint64_t)rpc->leaderCommit,
                 (void *)rpc->entry, (size_t)rpc->len);

    /* THE CUT BOUND, read once for the batch: entries at or below it are
     * COVERED (committed, folded into the store) and skipped, the one AT
     * it is checked for conflict, and a match point at or below it is
     * reported as the bound itself.  The gate in kraftRpcProcessFollower
     * already refused every frame on a SEAT, so only a CUT reaches here
     * with a bound. */
    kraftRpcUniqueIndex cutBound = 0;
    kraftTerm cutTerm = 0;
    uint64_t cutDigest = 0;
    pthread_mutex_lock(&state->logReadLock);
    if (state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT) {
        cutBound = state->snapshot.lastIncludedIndex;
        cutTerm = state->snapshot.lastIncludedTerm;
        cutDigest = state->snapshot.lastIncludedDigest;
    }
    pthread_mutex_unlock(&state->logReadLock);

    /* THE COVERED ENTRIES' FOLD: the frame's own digest at its
     * previous position, folded over every entry the bound covers, is the
     * LEADER's chain at each covered index — so at the bound it is the
     * leader's digest there, compared with the digest this log's bound
     * states.  0 when the frame states none (the comparison is then
     * skipped: the pair rule). */
    uint64_t coveredFold = rpc->previousDigest;
    kraftRpcUniqueIndex coveredNext = rpc->previousIndex + 1;

    /* THE VERIFIED REACH of this frame: how far it proves this log's
     * prefix equal to the leader's by digest.  From a proven previous
     * position, or from the bound once the covered entries' fold equals
     * the bound's digest, every entry the loop lands or finds held at the
     * same position is the leader's; published after the commit. */
    bool prefixProven = prevProven;
    kraftRpcUniqueIndex provenThrough = prevProven ? rpc->previousIndex : 0;

    /* Start a transaction so our DB knows we only need one fsync
     * if we are processing multiple entries below. */

    D("Processing APPEND_ENTRIES!\n");

    /* Track the current leader on follower-side state so STATS /
     * operator dashboards can report `leader_node_id` without
     * having to wait for this node to vote / become candidate.
     *
     * Safety: by the time processAppendEntries runs, the dispatcher
     * in rpc.c has already validated that rpc->term >= self.term
     * (step-down logic, line 167) AND that rpc->src exists.  So
     * rpc->src is a legitimate leader for the current term.  We
     * update unconditionally — every AppendEntries from a valid
     * leader confirms the same leader (heartbeats), and a term-
     * change would have updated `consensus.role` to FOLLOWER and
     * `consensus.term`, so a future AppendEntries from a NEW
     * leader at a higher term seamlessly retargets state->leader.
     *
     * Without this, followers leave state->leader as whatever
     * value it had when last in candidate role (or NULL post-init),
     * which leaks into operator-visible STATS as
     * cluster.kraft.leader_node_id=0 indefinitely. */
    if (rpc->src) {
        /* Through the install, never a bare store. */
        (void)kraftStateLeaderInstall(state, rpc->src);
    }

    /* CODEC GATE — before the Begin, so no transaction is opened we
     * cannot close.  The decode driving the loop below is unguarded;
     * with the codec unwired (runtime tier transition, or a per-group
     * state published before its codec install) it dereferences NULL and
     * kills the follower on the thread processing this group's frames
     * (the embedder's owner of the group, never its transport, which
     * routes each frame there).  Refusing instead makes the leader
     * retransmit, which is the bounded retry — and a follower that
     * cannot decode could not have appended anything anyway, so refusal
     * is honest.
     *
     * Captured once and called through the local: the transition nulls
     * these slots from the kraft processing thread while this runs on the
     * thread processing this group's frames, and the decode loop below
     * spans a whole kvidx transaction — a slot re-read mid-batch could
     * find NULL with rows already appended.  The decoder only walks `rpc`'s
     * flex, never the log being closed, so finishing the batch is correct. */
    bool (*const decodeEntry)(kraftRpc *, kraftRpcUniqueIndex *, kraftTerm *,
                              kraftStorageCmd *, uint8_t **, size_t *) =
        state->internals.entry.decode;
    if (!decodeEntry) {
        /* NO REPLY IS SENT on this arm, deliberately: we cannot read the
         * batch at all, so we have nothing truthful to say about our log
         * — an IDX_TERM_MISMATCH here would drive the leader's
         * nextIndex-decrement loop over a condition that has nothing to
         * do with log agreement.  Raft treats a missing reply as a lost
         * message and the leader retransmits, so the silence is SAFE.
         * Counted because a refusal that repeats without bound is a
         * replica that will never ack again, and at rate the stderr line
         * alone is indistinguishable from noise. */
        kraftNoteFollowerAppendRefusedSilent();
        kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries REFUSED: entry "
                     "codec unwired (tier transition / pre-install window) — "
                     "nothing appended, NO REPLY sent, leader retransmits\n");
        return false;
    }

    /* Reset resume pointer to start of flex for decoding */
    if (rpc->entry) {
        rpc->resume = flexHead(rpc->entry);
    }
    /* Honor the Begin: on the shared-connection backend a failed
     * Begin means a FOREIGN transaction is open — appending into it
     * lets that owner's rollback destroy acked consensus rows (a
     * durable hole beneath the applied frontier).  Refuse the whole
     * batch; the leader's retransmit is the bounded retry.  The holder
     * level is raised BEFORE the Begin, so the store names this bracket
     * from inside it. */
    /* A ROUND'S BRACKETS ARE DURABLE: while a membership round is open on
     * this state every entry this bracket appends or removes is inside
     * it, so its commit reaches the device before anything above it can
     * be applied here.  THE BRACKET IS A CHAIN BRACKET (followerLogTxnOpen_):
     * every append and truncation below stages its chain change,
     * published by followerLogTxnCommit's commit and dropped by its
     * abort. */
    /* A FRAME THAT BRINGS NO ENTRY ASKS NOTHING OF AN ANSWERED LOG
     * (INV-ANSWERED-LOG, kraft.h at `logChain`): it writes no row, and its
     * OK names a position the gate has proved this log holds, in a log no
     * row of which is owed anything.  Over a log that is not answered it
     * opens a transaction as an entry does: the commit settles what is
     * owed before the OK, and a refused Begin draws none. */
    const bool bracketed =
        (rpc->entry && rpc->len > 0) || !state->logChain.answered;
    const bool roundOpen =
        bracketed && kraftOperatingUnderJointConsensusAny(state);
    const kvidxError begun =
        bracketed ? followerLogTxnOpen_(state, roundOpen) : KVIDX_OK;
    if (begun == KVIDX_OK) {
        batch.durable = roundOpen;
    } else {
        /* Same disposition and same proof as the codec gate above: no
         * reply, because we never opened the log and therefore know
         * nothing about agreement; the leader's retransmit is the
         * bounded retry.  Counted for the same reason, and named by the
         * Begin's own class (only TRANSACTION_ACTIVE is a foreign
         * owner). */
        kraftNoteFollowerAppendRefusedSilent();
        kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries REFUSED: "
                     "log transaction unavailable (%s: %s) — nothing "
                     "appended, NO REPLY sent, leader retransmits\n",
                     kraftSubmitRefusalName(kraftSubmitRefusalOfBegin(begun)),
                     kvidxErrorString(begun));
        return false;
    }
    /* Through the CAPTURED local, never a fresh slot read.  The gate
     * above exists to keep a tier transition's NULL store out of this
     * loop, and re-reading the slot per iteration reintroduces exactly
     * the window it closes: the transition nulls these slots from the
     * kraft processing thread while this runs on the thread processing
     * this group's frames, and this loop spans a whole kvidx transaction
     * — a mid-batch NULL would fault with rows already appended.  (The gate's
     * capture was in place but the loop still dereferenced the slot; the local
     * was used only for the NULL test.) */
    /* WITHHOLD-MATCHINDEX, from either arm of the level above — the
     * fixture hook, or this node's ANNOUNCED PAUSE.  When it holds and
     * this AE carries entries, DO NOT append them and leave entryIndex at 0,
     * so the OK reply below reports matchIndex == previousIndex — a
     * non-advancing acknowledgement.  The reply STILL fires (contact
     * maintained), so the leader's per-peer lastContact stays fresh and
     * check-quorum keeps it seated; only the commit-quorum math stalls,
     * parking the leader-side commit continuation — the sustained
     * "append but cannot commit".  The marker fires once per withheld
     * entry-carrying AE so a fixture gates on the hold being HELD via
     * test_hooks.markers.  An empty transaction is opened and committed
     * on this path, which is harmless; the follower's own commit
     * frontier still advances to previousIndex via the heartbeat cap
     * below, keeping it honest. */
    const bool kWithholdMatchIndex_ =
        followerWithholdMatchIndex_(state) && rpc->entry && rpc->len > 0;
    if (kWithholdMatchIndex_) {
        if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
            /* The PRODUCT arm of the level, counted separately from the
             * fixture's marker: this is a commit this node declined to
             * take because it announced it would. */
            kraftNoteParticipationPausedMatchIndexWithheld();
        } else if (kraftStateApplyWindowFull(state)) {
            kraftNoteApplyWindowAppendWithheld();
        }
        /* One load, then the call through the local: the embedder's
         * handler swaps the pointer from another thread on DISARM. */
        void (*const fired)(struct kraftState *) = atomic_load_explicit(
            &state->config.testWithholdMatchIndexFired, memory_order_relaxed);
        if (fired) {
            fired(state);
        }
    }
    while (!kWithholdMatchIndex_ &&
           decodeEntry(rpc, &entryIndex, &entryTerm, &originalCmd, &entry,
                       &entryLen)) {
        FOLLOWER_LOG("DECODED node=%" PRIu64 " idx=%" PRIu64 " term=%" PRIu64
                     " cmd=%" PRIu64 " len=%zu",
                     (uint64_t)state->self->nodeId, (uint64_t)entryIndex,
                     (uint64_t)entryTerm, (uint64_t)originalCmd, entryLen);
        D("Decoded entry (%p, %zu) index at term: (%" PRIu64 ", %" PRIu64 ")",
          (void *)entry, entryLen, entryIndex, entryTerm);
        /* NOTE! If this is a management command (originalCmd == joint
         * consensus) we must *run* the entry instead AND
         * still append to local log. */
        if (first) {
            if ((entryIndex - 1) != rpc->previousIndex) {
                /* The first entry isn't immediately after previousIndex.
                 * This means either:
                 * 1. Leader's log has gaps (shouldn't happen, but handle
                 * gracefully)
                 * 2. We're missing entries between previousIndex and entryIndex
                 *
                 * In either case, reply with MISMATCH so the leader retries
                 * with earlier entries. This is safer than asserting.
                 *
                 * Example: previousIndex=28, first entry at 30 means we need 29
                 * first. We request the leader try again at previousIndex-1. */
                D("Gap detected: first entry index %" PRIu64
                  " but previousIndex=%" PRIu64
                  " (expected previousIndex=%" PRIu64 ")",
                  entryIndex, rpc->previousIndex, entryIndex - 1);
                /* Result deliberately unchecked: this arm already
                 * refuses; on commit failure the helper aborts +
                 * refreshes so the connection is not wedged. */
                (void)followerLogTxnCommit(state, &batch);
                kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                return false;
            }

            first = false;
        }

        /* AN ENTRY AT OR BELOW A CUT BOUND IS COVERED, AND NONE CONFLICTS
         * WITH IT (Raft §7).
         *
         * A CUT bound is a committed entry whose prefix the store already
         * folds: a frame from this term's leader (a leader whose own log
         * starts lower, or a catch-up that restarted below this cut)
         * carries, at or below it, exactly the committed entries the
         * bound covers — under the three premises Leader Completeness
         * puts every committed entry on that leader's log, and two
         * different entries at one index cannot both be committed; where
         * a premise broke, the fold below compares the leader's chain
         * over these entries with the bound's digest.  So they are
         * SKIPPED, never re-appended over a prefix this log no longer
         * holds, and the batch continues at bound + 1.
         *
         * What the bound DOES refuse is a different POSITION AT its own
         * index: another term there contradicts the committed entry the
         * bound states, and so does an equal term whose prefix differs —
         * the covered entries' fold from the frame's previous position
         * (`coveredFold`, the leader's chain over them) disagreeing with
         * the digest the bound states.  Either is the one
         * committed-conflict disposition with d = the bound
         * (followerCommittedConflict_; the bound is committed, and a
         * divergence below it shows at it, by term or by digest).  A SEAT
         * never reaches here: it refuses every frame at the gate,
         * kraftRpcProcessFollower; a lower-term frame never reaches this
         * function at all. */
        if (entryIndex != 0 && entryIndex <= cutBound) {
            /* The fold names the leader's chain only over CONSECUTIVE
             * entries from the frame's previous position; a batch that is
             * not consecutive states nothing (the pair rule). */
            if (entryIndex != coveredNext) {
                coveredFold = 0;
            }
            coveredNext = entryIndex + 1;
            coveredFold =
                coveredFold
                    ? kraftLogChainDigest(
                          coveredFold, entryIndex, entryTerm,
                          (uint64_t)originalCmd,
                          kraftLogChainPayloadHash(entry, (uint64_t)entryLen))
                    : 0;
            /* THE BOUND'S ARM (kraftLogPositionAtBound), one ladder with
             * the gate's CUT arm: an entry at the bound at another term,
             * or the covered entries' fold at the bound over another
             * stated digest, contradicts the bound; so does an entry BELOW
             * it at a term above the bound's (the bound is committed,
             * every later leader's log holds it, and terms never fall as
             * indices rise along one log).  One disposition at d = the
             * bound, REBUILD where a conflict rebuilds; reached only after
             * a durability lie, a forced quorum or two leaders of one
             * term, never by a healthy member. */
            const kraftLogPositionVerdict atBound =
                kraftLogPositionAtBound(cutBound, cutTerm, cutDigest,
                                        entryIndex, entryTerm, coveredFold);
            if (atBound == KRAFT_LOG_POSITION_OTHER_TERM ||
                atBound == KRAFT_LOG_POSITION_DIGEST_DIFFERS) {
                return followerCommittedConflictInLoop_(
                    state, rpc, status, &batch, cutBound, cutTerm, entryTerm,
                    /*sameTermContent=*/atBound ==
                        KRAFT_LOG_POSITION_DIGEST_DIFFERS,
                    cutDigest, coveredFold);
            }
            /* THE FOLD PROVED THE BOUND: the leader's chain over the
             * covered entries equals the digest the bound states (HELD:
             * both stated and equal), so this log's prefix through the
             * bound is the leader's. */
            if (atBound == KRAFT_LOG_POSITION_HELD) {
                prefixProven = true;
                provenThrough = cutBound;
            }
            continue;
        }

        /* A CONFIGURATION ENTRY IS APPENDED DURABLY: a bracket that is not
         * yet durable commits what it holds before the entry, and the
         * entry with every later one of this frame rides a durable
         * bracket, so no store applies past a configuration entry its log
         * could still lose (the frame carrying START splits at it, never a
         * pre-scan of every frame). */
        if (!batch.durable &&
            kraftStorageCmdIsConfiguration((uint64_t)originalCmd) &&
            !followerBatchMakeDurable_(state, &batch)) {
            return false; /* counted silent by the split; no reply */
        }

        /* Does this log already hold an entry at the index we are about to
         * populate, and at what position?  A memory read of the chain
         * vector's view (this batch's staged changes included), the store
         * only while the vector is unfolded. */
        kraftLogChainPosition held = {0};
        const kvidxError heldAt = followerPositionAt_(state, entryIndex, &held);
        if (kvidxReadFailed(heldAt)) {
            /* THE PROBE FAILED: whether this log holds the entry is not
             * known, so nothing is appended over it.  The prefix this
             * batch landed commits, and the frame is refused with NO
             * REPLY — a MISMATCH would walk the leader over a condition
             * that is not log agreement; the leader retransmits. */
            (void)followerLogTxnCommit(state, &batch);
            kraftNoteFollowerAppendRefusedSilent();
            kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries REFUSED at "
                         "index %" PRIu64 ": the position probe failed (%s) "
                         "— NO REPLY sent, leader retransmits\n",
                         (uint64_t)entryIndex, kvidxErrorString(heldAt));
            return false;
        }
        const bool indexExists = heldAt == KVIDX_OK;

        /* Track whether THIS RPC actually wrote a new entry into the log
         * (either via a fresh append or a truncate+re-append).  Joint-
         * consensus state-machine mutation must fire EXACTLY ONCE per
         * log entry application — same invariant as the data apply
         * callback.  Re-delivered AppendEntries that find the entry
         * already at the right (idx, term) must NOT re-fire the
         * state-machine transition. */
        bool entryNewlyAppended = false;

        /* If the index *does* exist, we need to check if it has the same term
         * we're trying to populate. */
        if (indexExists) {
            const bool indexTermMatch = held.term == entryTerm;
            /* If the index exists, but the term doesn't match our data, we need
             * to delete the existing entry. */
            if (!indexTermMatch) {
                /* NEVER TRUNCATE A COMMITTED ENTRY, and never skip one and
                 * continue: the whole RPC is refused, because appending
                 * the batch's later entries over a kept one would leave
                 * terms non-monotone in the log, which the Election
                 * Restriction (it compares LAST entries) cannot survive.
                 * The refusal is the one committed-conflict disposition:
                 * counted, then REBUILD (an install floor) or HOLD.  The
                 * stored term is the vector's, which is the row's
                 * (kraft.h, `logChain`, PD-1): no store read. */
                if (entryIndex <= kraftStateCommitIndexRelaxed(state)) {
                    return followerCommittedConflictInLoop_(
                        state, rpc, status, &batch, entryIndex, held.term,
                        entryTerm,
                        /*sameTermContent=*/false, held.digest,
                        /*frameDigest=*/0);
                }

                /* "If an existing entry conflicts with a new one (same index
                 * but different terms), delete the existing entry and all that
                 * follow it (§5.3)" */
                D("NODE %u: Deleting every entry >= index %" PRIu64
                  " (commitIndex=%" PRIu64 ")",
                  state->self->nodeId, entryIndex,
                  kraftStateCommitIndexRelaxed(state));

                /* Every log truncation, unconditionally: this is the one
                 * line that says a follower's tail was overwritten, and a
                 * timeline is exactly what it is read for. */
                kraftLogLine("[TRUNCATE] node=%" PRIu64 " term=%" PRIu64
                             " truncating from idx=%" PRIu64
                             " (commitIdx=%" PRIu64 ") newTerm=%" PRIu64
                             " from leader\n",
                             (uint64_t)state->self->nodeId,
                             kraftNodeTermRelaxed(state->self), entryIndex,
                             kraftStateCommitIndexRelaxed(state), entryTerm);

                /* WHOSE TAIL IS BEING REMOVED (kraft.h contract).  The
                 * stored term at the conflicting index, read BEFORE the
                 * removal (the held position above), compared with this
                 * node's own leaderTerm: leader-side appends stamp
                 * leaderTerm, and one leader per term makes a match
                 * sufficient proof that WE authored the entry now being
                 * discarded.  That is the precondition of the
                 * acked-truncated-write class, so it is counted rather
                 * than left to the line above. */
                {
                    const kraftTerm ourLeaderTerm =
                        state->self->consensus.leaderTerm;
                    if (ourLeaderTerm != 0 && held.term == ourLeaderTerm) {
                        kraftNoteLogTruncatedSelfAuthored();
                        kraftLogLine(
                            "[TRUNCATE] node=%" PRIu64
                            " SELF-AUTHORED tail at idx=%" PRIu64
                            " (our leaderTerm=%" PRIu64
                            ") removed by the live leader's term=%" PRIu64
                            " — the entry can never commit anywhere\n",
                            (uint64_t)state->self->nodeId, entryIndex,
                            (uint64_t)ourLeaderTerm, entryTerm);
                    }
                }

                /* Ongaro §4.1's SECOND HALF: "...and reverts to the
                 * previous configuration when the entry is removed from
                 * its log."  Kraft applies configuration transitions at
                 * APPEND time, so a removal that takes an uncommitted
                 * JOINT_CONSENSUS_{START,END} out of the log must also
                 * undo what it applied — otherwise the joint indices
                 * keep pointing at indices the log no longer holds and
                 * the next round's START trips the overlapping-window
                 * contract.  Runs inside this open log transaction and
                 * BEFORE the replacement re-append, so the replacement's
                 * own IfNecessary below sees a clean window.
                 *
                 * A WHOLE configuration entry (genesis or forced) keeps
                 * no record, so the journal cannot take its fold back,
                 * and neither can it a round row whose record a forced
                 * override consumed: whether the removal holds one is
                 * read BEFORE the rows go, and the prefix that remains
                 * is re-folded AFTER, so the invariant holds for every
                 * configuration entry — after any truncation, the
                 * in-memory membership is the fold of the log that
                 * remains. */
                const followerConflictRemoval_ removal =
                    followerConflictRemove_(state, &batch, entryIndex);
                if (removal != FOLLOWER_CONFLICT_REMOVED) {
                    /* A read the removal needed failed (the prefix
                     * commits) or the store refused its trim (the bracket
                     * aborts): MISMATCH either way.  The durable bracket
                     * not granted: no reply (counted silent). */
                    if (followerConflictRefusedClose_(state, &batch, removal)) {
                        kraftErrorReply(
                            KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                    }
                    return false;
                }
                /* Now, with the old bad entries deleted, we add the known-good
                 * entry again. */
                if (kraftLogAppendRow(state, entryIndex, entryTerm, originalCmd,
                                      entry, entryLen) != KVIDX_OK) {
                    /* Append failed after truncation - this is a storage error.
                     * We must reject the RPC to avoid inconsistent state.
                     * (Commit result unchecked by design: already
                     * refusing; the helper aborts + refreshes on
                     * failure.) */
                    D("STORAGE ERROR: kraftLogAppendRow failed for entry at "
                      "(%" PRIu64 ", %" PRIu64 ") after truncation!",
                      entryIndex, entryTerm);
                    (void)followerLogTxnCommit(state, &batch);
                    kraftErrorReply(
                        KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                    return false;
                }
                entryNewlyAppended = true;
            } else {
                /* indexExists && indexTermMatch — same (index, term).
                 * USUALLY a benign re-delivery, but a same-(term,index)
                 * over a DIFFERENT position is a log fork (two writers
                 * stamped one term — two leaders of one term).  Raft's
                 * conflict check compares terms ONLY, so it would silently
                 * keep our (erroneous) copy forever.  POSITION-VERIFY, by
                 * the chain digest and nothing read from the store: the
                 * frame's entry folded from this log's own digest at
                 * entryIndex - 1 (the previous position, which the gate or
                 * this loop has already checked) against the digest this
                 * log holds at entryIndex.  The prefix below is equal, so a
                 * mismatch is a difference in the entry's own (term, cmd,
                 * payload) — the command tag included, which a byte compare
                 * of the payload never read.  A stored row whose payload
                 * rotted after its append compares EQUAL here (its digest
                 * was taken at the append), and its apply holds at it on
                 * the store's payload-hash rail, as before.  On mismatch
                 * the leader's entry is authoritative; self-heal by
                 * truncating and re-appending it — but ONLY when the index
                 * is uncommitted here (Raft forbids overwriting a
                 * committed entry; a committed conflict is a genuine State
                 * Machine Safety violation we surface loudly rather than
                 * silently overwrite).  Either side stating no digest (an
                 * unfolded vector) compares nothing: the pair rule. */
                const uint64_t below =
                    kraftLogChainViewDigestAt(state, entryIndex - 1);
                const uint64_t frameDigest =
                    below ? kraftLogChainDigest(below, entryIndex, entryTerm,
                                                (uint64_t)originalCmd,
                                                kraftLogChainPayloadHash(
                                                    entry, (uint64_t)entryLen))
                          : 0;
                const bool contentMismatch = frameDigest != 0 &&
                                             held.digest != 0 &&
                                             frameDigest != held.digest;

                if (contentMismatch) {
                    FOLLOWER_LOG("SAME-TERM FORK node=%" PRIu64 " idx=%" PRIu64
                                 " term=%" PRIu64 " commitIdx=%" PRIu64
                                 " storedDigest=%016" PRIx64
                                 " frameDigest=%016" PRIx64 " -> %s",
                                 (uint64_t)state->self->nodeId, entryIndex,
                                 entryTerm, kraftStateCommitIndexRelaxed(state),
                                 held.digest, frameDigest,
                                 entryIndex >
                                         kraftStateCommitIndexRelaxed(state)
                                     ? "self-healing (truncate+overwrite)"
                                     : "COMMITTED CONFLICT (HOLD)");
                    if (entryIndex > kraftStateCommitIndexRelaxed(state)) {
                        kraftNoteLogForkSelfHealed();
                        /* Same removal, same §4.1 obligation as the
                         * different-term arm above: revert every config
                         * transition this truncation takes out of the
                         * log before the overwrite re-appends — and
                         * re-fold the remaining prefix when the removal
                         * takes a configuration row with no record to
                         * revert (a whole entry, or an overridden round). */
                        const followerConflictRemoval_ removal =
                            followerConflictRemove_(state, &batch, entryIndex);
                        if (removal != FOLLOWER_CONFLICT_REMOVED) {
                            if (followerConflictRefusedClose_(state, &batch,
                                                              removal)) {
                                kraftErrorReply(
                                    KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                            }
                            return false;
                        }
                        if (kraftLogAppendRow(state, entryIndex, entryTerm,
                                              originalCmd, entry,
                                              entryLen) != KVIDX_OK) {
                            (void)followerLogTxnCommit(state, &batch);
                            kraftErrorReply(
                                KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                            return false;
                        }
                        entryNewlyAppended = true;
                    } else {
                        /* COMMITTED same-(term, index) content conflict:
                         * two writers stamped one term.  The one
                         * committed-conflict disposition, where the
                         * frame's entry term EQUALS the stored one, so it
                         * HOLDS (followerCommittedConflict_): neither
                         * copy is provably the group's.  Continuing here
                         * (an old behavior) advanced commitIndex and
                         * applied entries built on the divergence. */
                        return followerCommittedConflictInLoop_(
                            state, rpc, status, &batch, entryIndex, entryTerm,
                            entryTerm, /*sameTermContent=*/true, held.digest,
                            frameDigest);
                    }
                }
            }
        } else {
            /* "Append any new entries not already in the log" */
            if (kraftLogAppendRow(state, entryIndex, entryTerm, originalCmd,
                                  entry, entryLen) != KVIDX_OK) {
                /* Append failed - this is a storage error.
                 * We must reject the RPC to avoid reporting entries that
                 * weren't actually stored.  (Commit result unchecked by
                 * design: already refusing; the helper aborts +
                 * refreshes on failure.) */
                D("STORAGE ERROR: kraftLogAppendRow failed for NEW entry at "
                  "(%" PRIu64 ", %" PRIu64 ")!",
                  entryIndex, entryTerm);
                (void)followerLogTxnCommit(state, &batch);
                kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                return false;
            }
            entryNewlyAppended = true;
        }

#if JC_LOG_ENABLE
        if (originalCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START ||
            originalCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END) {
            fprintf(
                stderr,
                "[JC] follower-append node=%u idx=%" PRIu64 " term=%" PRIu64
                " cmd=%d indexExisted=%d newlyAppended=%d jointStart=%" PRIu64
                " jointEnd=%" PRIu64 "\n",
                state->self->nodeId, entryIndex, entryTerm, (int)originalCmd,
                (int)indexExists, (int)entryNewlyAppended,
                (uint64_t)state->jointConsensusStartIndex,
                (uint64_t)state->jointConsensusEndIndex);
            fflush(stderr);
        }
#endif
        if (entryNewlyAppended) {
            followerBatchTouch_(&batch, entryIndex);
            /* A START above an open END phase this same bracket appended
             * completes that END, which detaches the END's record: the
             * abort could not take that fold back, so a refold is owed. */
            if (originalCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START &&
                state->jointConsensusEndIndex != 0 &&
                state->jointConsensusEndIndex >= batch.first) {
                batch.refoldOwed = true;
            }
            /* entryTerm is the term decoded FROM THE BATCH for this
             * entry — the term the leader appended it under, which is
             * what the configuration epoch names.  Never the follower's
             * currentTerm: that is a property of this node, and two
             * nodes must stamp one entry identically. */
            const kvidxError folded = kraftRpcJointConsensusFold(
                state, entryIndex, entryTerm, originalCmd, entry, entryLen);
            if (folded != KVIDX_OK) {
                /* A REFUSED FOLD TAKES THE APPEND-FAILURE ARM: the fold read
                 * before it mutated, so it changed nothing; the entry's own
                 * row is trimmed (no row stands without its fold), the
                 * prefix commits with every earlier fold and its row, and
                 * the reply is MISMATCH.  Inside the granted bracket the
                 * trim takes no lock; a trim that fails is the commit-
                 * failure abort's shape and takes its arm. */
                kraftLogLine("[KRAFT-INTEGRITY] follower configuration fold at "
                             "index %" PRIu64 " could not read the log (%s) — "
                             "the entry is trimmed, the prefix commits, "
                             "MISMATCH\n",
                             (uint64_t)entryIndex, kvidxErrorString(folded));
                if (!kraftLogTrimFrom(state, entryIndex)) {
                    followerLogTxnAbort_(state, &batch);
                } else {
                    (void)followerLogTxnCommit(state, &batch);
                }
                kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
                return false;
            }
            if (!kraftRpcConfigFoldJournaled(state, entryIndex, originalCmd)) {
                batch.refoldOwed = true;
            }
        }
    }

    /* DURABILITY GATE on the success path: the OK reply below advances
     * the leader's matchIndex — an ack that feeds quorum durability
     * math — so it must never be sent for rows a failed commit
     * discarded.  On failure the helper has already aborted (freeing
     * the connection) and restated the log tail (currentIndex/currentTerm) to
     * durable truth; refuse the batch so the leader retransmits. */
    if (bracketed && !followerLogTxnCommit(state, &batch)) {
        kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
        return false;
    }

    /* THE VERIFIED REACH, PUBLISHED AFTER THE COMMIT: a proven prefix
     * extends through the last entry this frame named (each one landed
     * or found held at the same position), and nothing is published for
     * rows a failed commit could still take back. */
    if (prefixProven && entryIndex > provenThrough) {
        provenThrough = entryIndex;
    }
    if (provenThrough != 0) {
        kraftStateLeaderVerifiedRaise(state, kraftNodeTermRelaxed(state->self),
                                      provenThrough);
    }

    /* The tail was restated inside followerLogTxnCommit, after the
     * commit (INV-LOG-TAIL-DURABLE); a frame that opened no transaction
     * moved no row, so it stands as the last one left it. */

    /* THE HELD POSITIONS THIS BRACKET REACHED END HERE
     * (kraftStateHoldsEndWhereReached), after the commit: a position is
     * judged reached only on rows the commit kept. */
    kraftStateHoldsEndWhereReached(state);

    D("LEADER COMMIT: %" PRIu64 "; OUR COMMIT: %" PRIu64, rpc->leaderCommit,
      kraftStateCommitIndexRelaxed(state));
    /* "If leaderCommit > commitIndex, set commitIndex =
     * min(leaderCommit, index of last new entry)"
     *
     * "index of last new entry" is unambiguous when entries arrived
     * with this RPC: it's `entryIndex` (the last decoded entry).
     *
     * On heartbeats (no entries decoded), `entryIndex` stays at 0
     * and the naive `MIN(leaderCommit, 0) = 0` would land on
     * kraftUpdateCommitIndex's `if (N == 0) return;` guard — so
     * followers would NEVER advance commitIndex on heartbeats and
     * would only ever apply entries that ride along with another
     * AppendEntries-with-entries.  In a steady-state cluster
     * (leader commits the only outstanding entry, then sends
     * heartbeats for minutes), that means the follower never
     * applies the entry.
     *
     * The heartbeat cap must therefore be the highest local index
     * PROVEN to be in the leader's log — and the follower's own
     * `currentIndex` (the previous form) is NOT that.  A follower can
     * hold an uncommitted DIVERGENT suffix left by a deposed leader;
     * capping on currentIndex then marks those stale rows committed
     * here.  commitIndex never retreats, so when the true leader's
     * catchup arrives to repair them, every entry in the suffix trips
     * the committed-conflict disposition (followerCommittedConflict_),
     * which refuses the ENTIRE RPC and either HOLDS (no release path) or
     * drops the member's whole store to a re-host and an install — a
     * healthy node counted on a MUST-STAY-ZERO rail and rebuilt, or
     * wedged, by a bookkeeping error.
     *
     * The proof we DO have is the log tail's TERM.  Raft admits one
     * leader per term (premise (b)), and a leader never deletes its own
     * entries, so an entry this follower holds at (i, rpc->term) was
     * appended by THIS term's leader and is still in that leader's log,
     * so the whole prefix [1..i] is that leader's.  So when our tail term
     * equals the RPC's term, our tail index is a sound cap; when it is
     * older, the suffix is unproven and we cap at 0 (defer, exactly as the
     * N==0 early-return does).  The restated (currentIndex, currentTerm)
     * IS the tail, as the last log transaction left it.
     *
     * THIS ARM RESTS ON PREMISE (b) ALONE.  It reads our tail's term and
     * nothing of this frame's lineage: no chain digest is compared here,
     * and the entries of the tail's term may have reached this log from
     * ANOTHER leader of that term.  When (b) breaks — two leaders of one
     * term, after a durability lie lost a term or vote row — the second
     * leader's entry-less heartbeat whose previous position agrees below
     * the fork finds our tail (the first leader's entries) at its term
     * and caps them committed: for ONE ROUND TRIP this member applies the
     * other lineage's entries as committed.  The fork is not missed:
     * the second leader's next frame names a previous position at or
     * above the fork, the gate's digest compare or the same-pair arm
     * meets it at or below this commit, and the committed-conflict
     * disposition HOLDS (T == s) where, uncapped, the uncommitted fork
     * would have self-healed.  The second proof below is digest-checked.
     *
     * SECOND PROOF — the RPC's OWN verified previous pair.  The tail-term
     * proof alone is not enough, because it is a statement about OUR log
     * that only happens to be true while the leader's most recent append
     * has reached us.  It is FALSE for the entire window between a term
     * change and the moment this term's leader lands an entry here: our
     * tail is then still the PREVIOUS term's uncommitted entry (the exact
     * state the [TRUNCATE] repair below exists to clear), so a
     * heartbeat-only window advances nothing — commitIndex, lastApplied
     * and every commit-await armed on this replica freeze for as long as
     * the churn lasts.  That is a liveness hole, not conservatism: a
     * commit-await on a LOCAL replica of a group led elsewhere (the
     * forwarded-write path) has no driver but a leader frame — an entry
     * frame, the commit notice or the beat — so it burns its whole
     * budget and the write is reported outcome-unknown.
     *
     * `rpc->previousIndex` is the sound repair.  When it is non-zero,
     * kraftRpcProcessFollower has ALREADY verified — this RPC, before we
     * were called — that OUR log holds the POSITION (previousIndex,
     * previousTerm, previousDigest): an equal pair and an equal chain
     * digest, which the leader asserted for its own log by sending it.
     * The digest folds every entry below the index, so the two logs are
     * IDENTICAL through it — a statement that no longer rests on Log
     * Matching's premises, and that a same-term content divergence (two
     * leaders of one term) cannot pass: it is refused at the gate.  So
     * [1..previousIndex] is proven agreement, independent of terms, and is
     * a sound cap.  (A frame that states no digest — the pair alone, which
     * the wire never carries at a non-zero previousIndex — rests on the
     * pair as before.)  Note the
     * follower already treats previousIndex as exactly this — it reports
     * it as its own matchIndex in the OK reply below, feeding the
     * leader's quorum-durability math.  Trusting it there and refusing it
     * here was the asymmetry.
     *
     * THIS ARM IS LIVE ON HEARTBEATS TOO.  The broadcast anchors every
     * heartbeat per peer — at the entry before that peer's nextIndex, or
     * at the leader's CUT bound when the peer's next lies at or below it
     * (eventLoopSendOneNode, rpc.c) — so a heartbeat that reaches here
     * carries a pair the §5.3 gate has just verified, exactly as an
     * entry-carrying or catchup RPC does, and the advance is capped at
     * that anchor.  What was measured and RETIRED (the note in rpc.c) is
     * a different stamp: the F(term) frontier written into the previous
     * pair of the leader's shared beat, which licensed zero advances over
     * 184,944 stamps because a follower holding the first index of the
     * current term already has a tail the tail arm covers.
     *
     * The divergent-suffix false commit stays REFUSED.  A follower
     * holding 1..10 with 6..10 uncommitted from a deposed term-1 leader
     * receives a term-2 heartbeat: entryIndex is 0 and its tail term is 1
     * not 2, so the tail proves nothing, and the anchor either names a
     * pair this log holds — then [1..anchor] is the leader's prefix and
     * capping there marks nothing of 6..10 the leader does not hold — or
     * it does not, and the gate refused the frame before this arm; the
     * leader's walk and catchup repair 6..10.
     * Every arm below is a PROVEN statement about the LEADER's log;
     * none is an assumption about our own frontier. */
    if (rpc->leaderCommit > kraftStateCommitIndexRelaxed(state) &&
        !atomic_load_explicit(&state->config.testFreezeFollowerCommitAdvance,
                              memory_order_relaxed)) {
        /* The freeze flag (test hook) skips ONLY this follower-side
         * advance: appends and matchIndex reporting continue, so the
         * node stays transfer-eligible while its commit knowledge
         * lags — the §6.4 window under deterministic observation. */
        kraftRpcUniqueIndex tailIndex = 0;
        kraftTerm tailTerm = 0;
        kraftNodeLogTailLoad(state->self, &tailIndex, &tailTerm);
        const bool tailIsCurrentTerm = tailTerm == rpc->term;
        const kraftRpcUniqueIndex tailProof = tailIsCurrentTerm ? tailIndex : 0;
        /* Verified by the log-match gate in kraftRpcProcessFollower. */
        const kraftRpcUniqueIndex matchProof = rpc->previousIndex;
        const kraftRpcUniqueIndex heartbeatCap =
            tailProof > matchProof ? tailProof : matchProof;
        const kraftRpcUniqueIndex cap = entryIndex ? entryIndex : heartbeatCap;
        if (cap > 0) {
            kraftUpdateCommitIndex(state, MIN(rpc->leaderCommit, cap));
        } else {
            /* DEFERRED: the leader says more is committed than we have
             * marked, and we hold no proof of agreement at any index.
             * commitIndex, lastApplied and every await armed against
             * this replica stay put until the leader lands an entry
             * here.  Silent by construction — this counter is the only
             * witness, and it earned its keep: reading 117 / 65 / 25 and
             * FROZEN through a full stall window is what disproved the
             * hypothesis that follower commit-advance was the
             * constraint. */
            kraftNoteFollowerCommitAdvanceDeferred();
        }
    }

    /* CRITICAL FIX: Report the correct match index in the OK reply.
     *
     * If entries were appended, report the last appended entry index.
     * If heartbeat (no entries), report the RPC's previousIndex - this is
     * what the leader asked about and what we confirmed we have.
     *
     * BUG FIX: Previously the heartbeat reply reported the follower's ACTUAL
     * last log entry, which could be from a PREVIOUS LEADER at a DIFFERENT
     * TERM. This caused the leader to incorrectly update matchIndex based on
     * entries that don't match its own log. Example:
     *   - Leader (term 2) has entries 1-3 at term 2
     *   - Follower has entries 1-10 at term 1 (from previous leader)
     *   - Leader sends heartbeat with previousIndex=1
     *   - Follower reports matchIndex=10 (its actual last)
     *   - Leader caps to 3, thinks follower has entry 3 at term 2
     *   - BUG: Follower's entry 3 is at term 1, not term 2!
     *   - Leader incorrectly commits entry 3
     *
     * Fix: For heartbeats, report rpc->previousIndex (what the leader asked
     * about), NOT the follower's actual storage state. This ensures matchIndex
     * only advances based on entries the leader has explicitly replicated.
     */
    /* THE MATCH POINT IS A POSITION (PD-4): its pair and this log's chain
     * digest there, read from the published vector after the commit above
     * (a memory read; the store only while the vector is unfolded), so the
     * leader credits it only on its own chain. */
    kraftRpcUniqueIndex matchIndex;
    kraftTerm matchTerm;
    uint64_t matchDigest = 0;
    if (cutBound != 0 &&
        (entryIndex > 0 ? entryIndex : rpc->previousIndex) <= cutBound) {
        /* THE MATCH POINT IS THE CUT BOUND: every entry this frame named
         * lies at or below it (covered, skipped above), and the bound is
         * the committed entry this log holds there — with the digest the
         * bound states. */
        matchIndex = cutBound;
        matchTerm = cutTerm;
        matchDigest = cutDigest;
    } else if (entryIndex > 0) {
        /* Entries were appended - report the last one.
         *
         * DEFENSIVE CHECK: Verify we actually hold the entry before
         * reporting. This guards against bugs where decode succeeded but
         * storage failed. */
        kraftTerm heldTerm = 0;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError stored = kraftLogReadPositionAtLocked(
            state, entryIndex, &heldTerm, &matchDigest);
        pthread_mutex_unlock(&state->logReadLock);
        if (kvidxReadFailed(stored)) {
            /* The match point's own position could not be read: no match
             * point is claimed and no reply is sent; the rows are
             * committed, and the leader's next frame asks again. */
            kraftNoteFollowerAppendRefusedSilent();
            return false;
        }
        const bool storedOk = stored == KVIDX_OK && heldTerm == entryTerm;
        if (!storedOk) {
            D("BUG: Decoded entry at (%" PRIu64 ", %" PRIu64
              ") but it's not in storage! Reporting (0, 0) instead.",
              entryIndex, entryTerm);
            matchIndex = 0;
            matchTerm = 0;
            matchDigest = 0;
        } else {
            matchIndex = entryIndex;
            matchTerm = entryTerm;
        }
    } else {
        /* Heartbeat (no entries) - report what the leader asked about.
         *
         * DEFENSIVE CHECK: Verify we actually have the entry at previousIndex
         * before reporting it. This guards against bugs where a follower might
         * somehow reach this code without having the entry (e.g., due to
         * message routing bugs, race conditions, or stale RPC data). If we
         * don't have the entry, report (0, 0) - the safest fallback that won't
         * incorrectly advance the leader's matchIndex. */
        bool prevPresent = true;
        if (rpc->previousIndex > 0) {
            kraftTerm heldTerm = 0;
            pthread_mutex_lock(&state->logReadLock);
            const kvidxError prevHeld = kraftLogReadPositionAtLocked(
                state, rpc->previousIndex, &heldTerm, &matchDigest);
            pthread_mutex_unlock(&state->logReadLock);
            if (kvidxReadFailed(prevHeld)) {
                /* As the entries' match point above: no claim, no reply. */
                kraftNoteFollowerAppendRefusedSilent();
                return false;
            }
            prevPresent = prevHeld == KVIDX_OK && heldTerm == rpc->previousTerm;
        }
        if (rpc->previousIndex > 0 && !prevPresent) {
            D("BUG: Heartbeat reply - passed previousIndex check but missing "
              "entry at (%" PRIu64 ", %" PRIu64 ")! Reporting (0, 0) instead.",
              rpc->previousIndex, rpc->previousTerm);
            matchIndex = 0;
            matchTerm = 0;
            matchDigest = 0;
        } else {
            matchIndex = rpc->previousIndex;
            matchTerm = rpc->previousTerm;
        }
    }
    FOLLOWER_LOG("REPLY OK node=%" PRIu64 " matchIdx=%" PRIu64
                 " matchTerm=%" PRIu64 " entries_processed=%d",
                 (uint64_t)state->self->nodeId, (uint64_t)matchIndex,
                 (uint64_t)matchTerm, entryIndex > 0 ? 1 : 0);
    /* THE CATCH-UP REPLY WITHHOLD (INV-CATCHUP-BOUNDED-REPAIR's
     * inducer, contract at config.testCatchupWithholdReplyUntilMs).
     * The entries above are APPENDED — this node really does hold them
     * — and only the acknowledgement is held, which is the one way to
     * keep a leader's batch genuinely OUTSTANDING while that leader is
     * driven.  Gated on the frame having CARRIED entries, so a
     * heartbeat's OK still goes out and this node's contact, its
     * leader's check-quorum seat and every readIndex round are
     * untouched: the only thing missing from the wire is the answer to
     * the batch.  ENTRY-BEARING is read from the FRAME (rpc->entry /
     * rpc->len) and not from `entryIndex`, which the matchIndex
     * withhold above deliberately leaves at 0 — the two levels are
     * independent and must stay so. */
    if ((rpc->entry && rpc->len > 0) &&
        followerCatchupWithholdReplyActive_(state)) {
        /* One load, then the call through the local: the embedder's
         * handler swaps the pointer from another thread on DISARM. */
        void (*const withheldFired)(struct kraftState *) = atomic_load_explicit(
            &state->config.testCatchupWithholdReplyFired, memory_order_relaxed);
        if (withheldFired) {
            withheldFired(state);
        }
        return true;
    }
    if (followerCatchupWithholdReplyActive_(state)) {
        /* A HEARTBEAT UNDER THE WITHHOLD IS ANSWERED — contact,
         * check-quorum and readIndex keep their readings — but it REPORTS
         * AT MOST THE ARM-TIME MATCH POINT (kraft.h,
         * testCatchupWithholdReplyArmMatch): the leader anchors heartbeats
         * at the tail now (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES),
         * and a heartbeat that confirmed the tail would raise the record
         * the level exists to freeze.  The lower position is reported as
         * this log holds it (term and chain digest), so the leader's
         * same-chain proof reads it as any confirmed position. */
        const uint64_t armMatch = atomic_load_explicit(
            &state->config.testCatchupWithholdReplyArmMatch,
            memory_order_relaxed);
        if (armMatch != 0 && (uint64_t)matchIndex > armMatch) {
            kraftTerm armTerm = 0;
            uint64_t armDigest = 0;
            pthread_mutex_lock(&state->logReadLock);
            const bool named = kraftLogReadPositionAtLocked(
                                   state, (kraftRpcUniqueIndex)armMatch,
                                   &armTerm, &armDigest) == KVIDX_OK;
            pthread_mutex_unlock(&state->logReadLock);
            if (named) {
                matchIndex = (kraftRpcUniqueIndex)armMatch;
                matchTerm = armTerm;
                matchDigest = armDigest;
            }
        }
    }
    followerReportRecordNote_(state, rpc, matchIndex, matchTerm, matchDigest);
    /* THE STAMP IS THE QUESTION.  An OK echoes the send stamp of the frame
     * it answers; an entry-less frame that carries none told this member a
     * commit and asked nothing (kraftRpcSendUnasked, rpc.h).  A frame with
     * entries is always answered: its OK is this member's vote for them. */
    if (rpc->timestamp == 0 && !(rpc->entry && rpc->len > 0)) {
        return true;
    }
    kraftRpcReplyAppendEntriesOK(state, rpc, matchIndex, matchTerm,
                                 matchDigest);
    return true;
}

/* SPEC: Receiver implementation of AppendEntries RPC */
bool kraftRpcProcessFollower(kraftState *state, kraftRpc *rpc,
                             kraftRpcStatus *status) {
    if (!IS_FOLLOWER(state->self)) {
        return false;
    }

    /* CRITICAL: Filter RPC command types. Followers should ONLY process request
     * messages, never reply messages. Reply messages are for
     * leaders/candidates. Bug fix: Previously accepted all messages, causing
     * infinite loops when followers received reply messages and processed them
     * as requests. */
    switch (rpc->cmd) {
    case KRAFT_RPC_APPEND_ENTRIES:
        /* This is the primary message type followers process */
        break;

    case KRAFT_RPC_REQUEST_VOTE:
    case KRAFT_RPC_REQUEST_PREVOTE:
    case KRAFT_RPC_INSTALL_SNAPSHOT:
    case KRAFT_RPC_TIMEOUT_NOW:
        /* These are valid request messages, but followers can't handle them
         * yet. They should be processed by kraftRpcProcess before role
         * dispatch. */
        D("Follower received %s - should be handled before role dispatch",
          kraftRpcCmdName((uint64_t)rpc->cmd));
        *status = KRAFT_RPC_STATUS_OK;
        return false;

    default:
        /* REJECT ALL REPLY MESSAGES - followers don't process replies! */
        D("ERROR! Follower received invalid RPC: %s (cmd=%d) - rejecting",
          kraftRpcCmdName((uint64_t)rpc->cmd), rpc->cmd);
        *status = KRAFT_RPC_STATUS_OK;
        return false;
    }

    /* LEADER STAMP, hoisted ABOVE the log-match gate.  The dispatcher
     * has already proven rpc->term >= our term for AppendEntries, and
     * raft admits exactly one leader per term — so rpc->src IS the
     * current term's legitimate leader even when our log mismatches
     * its prev(Index,Term).  Stamping only after a successful match
     * (the old placement, inside processAppendEntries) left a
     * catching-up follower's state->leader stale for the WHOLE repair
     * window: operator STATS reported the previous term's leader (or
     * this node itself, post-depose) unboundedly instead of within
     * one heartbeat.  The stamp is idempotent for the healthy path —
     * processAppendEntries re-stamps the same pointer. */
    if (rpc->src) {
        /* Through the install, never a bare store. */
        (void)kraftStateLeaderInstall(state, rpc->src);
    }

    /* Ideal path: Add entry to log.  Reply with SUCCESS. */

    /* "To ensure this, each client command has an associated serial number.
     * Each consensus module caches the last serial number processed from each
     * client and each response given. If a consensus module is given the same
     * command twice, then the second time it simply returns the cached
     * response."
     */

    /* THE BOUND'S SHAPE DECIDES WHAT MAY MATCH (Raft §7).  One read of
     * the record, under the lock its writers take. */
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex boundIndex = state->snapshot.lastIncludedIndex;
    const kraftTerm boundTerm = state->snapshot.lastIncludedTerm;
    const uint64_t boundDigest = state->snapshot.lastIncludedDigest;
    const kraftSnapshotBoundShape boundShape = state->snapshot.boundShape;
    pthread_mutex_unlock(&state->logReadLock);

    /* A SEAT IS NEVER A MATCH POINT, AND IT TAKES NO ENTRY.  A removed
     * member's forgotten group holds no entry at or below its bound in
     * any store, so entries alone can never make it a serving member
     * again: the only thing that can is an install at or above its bound.
     * Every frame is refused, and the refusal names the seat's bound as
     * its INSTALL FLOOR (kraftErrorReplyFloor; kraftRpcReplyError carries
     * it on `leaderCommit`), so the leader ships exactly that install.
     * The frame's contact still counted: the election timer was reset at
     * the dispatcher, before this gate. */
    if (boundShape == KRAFT_BOUND_SHAPE_SEAT) {
        D("SEAT at bound (%" PRIu64 ", %" PRIu64
          ") refuses AppendEntries prev=(%" PRIu64 ", %" PRIu64
          "): an install at or above the bound is owed",
          (uint64_t)boundIndex, (uint64_t)boundTerm,
          (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm);
        kraftErrorReplyFloor(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH,
                             boundIndex);
    }

    /* A LOST DERIVATION TAKES NO FRAME, AND ANSWERS NONE
     * (kraftStateLogDerivationLost).  A lost CHAIN (`logChain.lost`): the
     * vector stopped following this log on a fault, so this member can
     * state no digest at the frame's previous position and none at a
     * match point — judging the frame by its pair alone is the same-term
     * content divergence's blind spot, and an OK with no digest is refused
     * by the wire; the next boot fold releases it.  A lost CONFIGURATION
     * (`configRefoldOwedFrom`): this member's configuration is not the
     * fold of its log, and a frame is a commit driver, which may not pass
     * f.  NO REPLY, the codec-unwired arm's shape: a refusal reply would
     * drive the leader's walk over a condition that is not log agreement.
     *
     * THE REFUSED FRAME IS A DRIVER: with f > 0 it re-runs the rollback,
     * the refold and the forward re-fold from f, before any Begin and with
     * no writer scope, and releases f when every read answered; the frame
     * itself is still refused, and the next one is judged on the released
     * state.  A chain-only latch runs no refold. */
    if (kraftStateLogDerivationLost(state)) {
        (void)kraftStateConfigRefoldDrive(state);
        kraftNoteFollowerAppendRefusedSilent();
        D("LOST derivation refuses AppendEntries prev=(%" PRIu64 ", %" PRIu64
          "): no reply until its latch is released",
          (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm);
        return false;
    }

    /* THE INSTALLING LEVEL: from the install's hook to its frontier raise
     * (the snapshot manager's APPLYING state, rpc.c's install section),
     * no entry lands and no match point is claimed above the bound — the
     * store is not yet at the covered index, and an entry applied above
     * it would apply over a prefix that is not there.  NOT-APPENDED is
     * retryable: the leader holds this peer's repair slot for the
     * install and feeds it after INSTALL_OK. */
    if (kraftSnapshotGetState(&state->snapshots) == KRAFT_SNAPSHOT_APPLYING &&
        (rpc->previousIndex > boundIndex || (rpc->entry && rpc->len > 0))) {
        D("INSTALLING: AppendEntries prev=%" PRIu64
          " refused NOT-APPENDED until the install's raise",
          (uint64_t)rpc->previousIndex);
        kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
    }

    /* A CUT BOUND IS A MATCH POINT, AND EVERYTHING BELOW IT IS COVERED.
     * prev == bound matches on the bound's own POSITION: a different term
     * there contradicts the committed entry the bound states, and so does
     * an equal term under another chain digest — the leader's prefix
     * through the bound is not the one the bound summarises, which only
     * two leaders of one term produce.  Either is the one
     * committed-conflict disposition with d = the bound, exactly as the
     * decode loop routes an entry conflicting at it (an equal term HOLDS:
     * T == s).  It runs HERE, before the loop's Begin, so no transaction
     * of this frame is open and none is closed
     * (followerCommittedConflict_).  prev BELOW the bound is accepted
     * here, NOT matched: the leader of this term holds every committed
     * entry under the three premises, so its entries there are this log's
     * — the decode loop skips them, FOLDING them from the frame's previous
     * digest and comparing the fold with the bound's digest at the bound,
     * and the batch continues at bound + 1; an entry-less frame below the
     * bound draws an OK naming the bound's own position, which the leader
     * judges on its chain and, where it differs, re-anchors this peer at
     * the bound so its next frame meets the digest compare here. */
    if (boundShape == KRAFT_BOUND_SHAPE_CUT && boundIndex != 0 &&
        rpc->previousIndex <= boundIndex) {
        /* THE BOUND'S ARM (kraftLogPositionAtBound) on the frame's previous
         * position, one ladder with the decode loop's covered branch: at
         * the bound, another term or another stated digest contradicts it;
         * below it, a term above the bound's does, entries or none.  One
         * disposition at d = the bound, never met by a healthy member. */
        const kraftLogPositionVerdict atBound = kraftLogPositionAtBound(
            boundIndex, boundTerm, boundDigest, rpc->previousIndex,
            rpc->previousTerm, rpc->previousDigest);
        if (atBound == KRAFT_LOG_POSITION_OTHER_TERM ||
            atBound == KRAFT_LOG_POSITION_DIGEST_DIFFERS) {
            return followerCommittedConflict_(
                state, rpc, status, boundIndex, boundTerm, rpc->previousTerm,
                /*sameTermContent=*/atBound ==
                    KRAFT_LOG_POSITION_DIGEST_DIFFERS,
                boundDigest, rpc->previousDigest);
        }
        /* THE BOUND PROVED: a previous position HELD at the bound (both
         * digests stated and equal) is the bound's own position by pair
         * and digest; PAIR_ONLY proves the pair alone. */
        const bool prevProven = atBound == KRAFT_LOG_POSITION_HELD;
        return processAppendEntries(state, rpc, status, prevProven);
    }

    /* "Reply false if log doesn't contain an entry at prevLogIndex
     *  whose term matches prevLogTerm (§5.3)" — read here as a POSITION
     *  (INV-A-LOG-POSITION-IS-ITS-PREFIX): the pair and the chain digest.
     * Note: we only compare if previousIndex > 0 because when
     * previousIndex == 0 this is the first entry in our log, so we have
     * no previous entries to compare against. */
    bool prevProven = true; /* index 0: the empty prefix every log shares */
    if (rpc->previousIndex > 0) {
        D("RPC provided Previous Index of: %" PRIu64
          " and Previous Term: %" PRIu64,
          rpc->previousIndex, rpc->previousTerm);

        /* A memory read of the chain vector (no bracket is open yet, so
         * the view is the published vector); the store only while the
         * vector is unfolded. */
        kraftLogChainPosition held = {0};
        const kvidxError prevAt =
            followerPositionAt_(state, rpc->previousIndex, &held);
        if (kvidxReadFailed(prevAt)) {
            /* THE PROBE FAILED: whether this log holds the previous entry
             * is not known.  The frame is refused with NO REPLY, as a
             * refused Begin is — a busy probe is never a MISMATCH, so the
             * leader's record does not walk and its catch-up does not
             * reset; the next beat re-delivers it. */
            kraftNoteFollowerAppendRefusedSilent();
            kraftLogLine("[KRAFT-INTEGRITY] follower AppendEntries REFUSED: "
                         "the probe at previous index %" PRIu64 " failed "
                         "(%s) — NO REPLY sent, leader retransmits\n",
                         (uint64_t)rpc->previousIndex,
                         kvidxErrorString(prevAt));
            return false;
        }
        const bool logMatch =
            prevAt == KVIDX_OK && held.term == rpc->previousTerm;

        /* "If the follower does not find an entry in its log with the same
         * index and term, then it refuses the new entries." */
        if (!logMatch) {
            /* Reply to leader saying the previous idx/term doesn't match for
             * us. */
            D("LOG NO MATCH! Replying with mismatch error. No match for "
              "(%" PRIu64 ", %" PRIu64 ")",
              rpc->previousIndex, rpc->previousTerm);
            kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
            return false; /* CRITICAL: Must return after rejecting! */
        }

        /* THE PAIR MATCHES; THE DIGEST DECIDES (§5.3 read as a position,
         * PD-3).  Both stated and different: the two logs hold this pair
         * over different prefixes, so they differ at some index d at or
         * below prev.
         *   prev <= commit: d <= commit — a COMMITTED fork.  The one
         *     committed-conflict disposition, d = prev ("at or below"),
         *     s = T = prevTerm, so its verdict is HOLD (two leaders of
         *     one term; no copy is provably the group's).
         *   prev > commit: the plain refusal.  The leader walks its record
         *     down; the walk meets the first prev whose digest agrees (its
         *     successor is d) or a prev at or below commit with a mismatch
         *     (HOLD above), and the decode loop's existing arms decide d
         *     by commit — HOLD if committed, self-heal if not.  The walk
         *     is bounded by prev - max(d, commit) and never runs on a
         *     healthy member (PD-2: an equal pair there is an equal
         *     digest). */
        if (rpc->previousDigest != 0 && held.digest != 0 &&
            rpc->previousDigest != held.digest) {
            if (rpc->previousIndex <= kraftStateCommitIndexRelaxed(state)) {
                return followerCommittedConflict_(
                    state, rpc, status, rpc->previousIndex, rpc->previousTerm,
                    rpc->previousTerm,
                    /*sameTermContent=*/true, held.digest, rpc->previousDigest);
            }
            D("LOG POSITION MISMATCH above commit at (%" PRIu64 ", %" PRIu64
              "): the plain refusal walks the leader to the fork",
              rpc->previousIndex, rpc->previousTerm);
            kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH);
            return false;
        }

        /* Both digests stated and (by the arm above) equal: the previous
         * position is this log's by pair and digest; the pair alone
         * proves no prefix. */
        prevProven = rpc->previousDigest != 0 && held.digest != 0;
        D("Successful previous index match for previous term!\n");
    }

    return processAppendEntries(state, rpc, status, prevProven);
}
