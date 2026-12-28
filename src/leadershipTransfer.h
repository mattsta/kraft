#ifndef LEADERSHIP_TRANSFER_H
#define LEADERSHIP_TRANSFER_H

#include "kraft.h"

/* Leadership Transfer API
 *
 * Enables zero-downtime leadership changes for maintenance operations.
 * The leader helps a specific follower catch up to its log state, then
 * sends it a TimeoutNow RPC to immediately trigger an election.
 *
 * Based on Raft thesis §3.10 - Leadership transfer extension
 */

/* Status codes for leadership transfer operations.
 *
 * The first block reports single-state (kraftState) outcomes from
 * Begin/Status/Process.  The GROUP-scoped block is produced only by
 * kraftMultiRaftTransferLeadership, which validates the target against
 * the group descriptor and resolves it to a kraftNode before delegating
 * to Begin — each pre-Begin validation failure gets its own status so
 * callers can report the exact rejection cause instead of a collapsed
 * boolean. */
typedef enum kraftTransferStatus {
    KRAFT_TRANSFER_STATUS_OK = 0,
    KRAFT_TRANSFER_STATUS_IN_PROGRESS,
    KRAFT_TRANSFER_STATUS_NOT_LEADER,
    KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND,
    /* 4 is retired: it named a status nothing ever returned.  The value
     * is skipped, never reused, because statuses are carried as plain
     * int and stamped into outcome records. */
    KRAFT_TRANSFER_STATUS_ALREADY_IN_PROGRESS = 5,
    KRAFT_TRANSFER_STATUS_DISABLED, /* transfers disabled by config —
                                     * an armed transfer would have no
                                     * progress/expiry driver */
    KRAFT_TRANSFER_STATUS_TIMEOUT,
    KRAFT_TRANSFER_STATUS_COMPLETE,
    /* Group-scoped statuses (kraftMultiRaftTransferLeadership). */
    KRAFT_TRANSFER_STATUS_NO_GROUP,            /* groupId not hosted /
                                                * no raft attached */
    KRAFT_TRANSFER_STATUS_TARGET_NOT_IN_GROUP, /* replica id absent from
                                                * the group descriptor */
    KRAFT_TRANSFER_STATUS_TARGET_UNRESOLVABLE, /* replica id in the
                                                * descriptor but no
                                                * kraftNode with that id
                                                * in the group state's
                                                * NODES_OLD/NODES_NEW */
    KRAFT_TRANSFER_STATUS_REDRIVEN /* Begin found the SAME target already
                                    * in flight and re-drove it.  Success
                                    * for a caller awaiting the transfer,
                                    * but NOT a fresh initiation — the
                                    * rebalance counter must not count it
                                    * (an idempotent re-drive counted as
                                    * new would be a shadow initiation).
                                    *
                                    * REDRIVEN does NOT promise the
                                    * deadline moved.  What the re-drive
                                    * does is phase- and progress-
                                    * dependent: at CATCHING_UP it pushes
                                    * AppendEntries and extends the
                                    * deadline ONLY if the target's
                                    * matchIndex advanced since the last
                                    * extension; at READY it re-sends
                                    * TimeoutNow (spacing permitting) on
                                    * the ORIGINAL deadline and never
                                    * extends, because READY is frozen.
                                    * A caller that treats REDRIVEN as
                                    * "the clock restarted" will wait
                                    * past a transfer that has already
                                    * expired. */
    ,

    /* The target has sent nothing for longer than one election timeout,
     * so it cannot be relied on to run the election a TimeoutNow
     * invites.  Arming anyway freezes submits (READY blocks them) for
     * the whole transfer deadline in exchange for an election that
     * cannot happen, so Begin refuses before it arms.
     *
     * A SAFETY BACKSTOP, not a policy: Begin cannot choose a different
     * target, so an embedder that wants the group aligned must pick a
     * live target itself and read this status as proof its own filter
     * was bypassed. */
    KRAFT_TRANSFER_STATUS_TARGET_NOT_LIVE,

    /* NOT_ASKED — produced by EMBEDDERS (and a rebalance's begin leg),
     * never by the Begin itself: the Begin was handed to the group's
     * owner and the hand-off was refused, so the owner never looked.
     * NOTHING was read and nothing was written.  The caller re-asks on
     * its own next pass.
     *
     * Distinct from every other status in this enum: it is not a
     * statement about the TRANSFER.  Folded into a refusal class it
     * would read as "the leader declined this handoff" when the leader
     * never looked. */
    KRAFT_TRANSFER_STATUS_NOT_ASKED,

    /* SUPERSEDED — Poll only.  The handle names an episode this state
     * has finished with and a LATER one has since been armed, or names
     * no episode at all (an inactive handle: never armed, or already
     * consumed).  NEVER IN_PROGRESS: a poll that cannot find its own
     * episode must not report the successor's progress, or a caller
     * parks on an outcome it will never be told about. */
    KRAFT_TRANSFER_STATUS_SUPERSEDED,

    /* DECLINED — the TARGET said it would not campaign, and said so on
     * the invitation's own return leg rather than leaving the leader to
     * infer it from silence.
     *
     * THE ONLY TERMINAL IN THIS ENUM THE TARGET AUTHORS.  Every other
     * one is a judgement this leader made about its own state; this one
     * is a fact the other end reported, carried by
     * `KRAFT_RPC_TIMEOUT_NOW_DECLINED` and honoured only for the target
     * of this node's own in-flight transfer at that invitation's term.
     *
     * Every honoured decline is STRUCTURAL (the target will refuse on
     * every tick), so every one is this terminal.
     *
     * WHAT IT BUYS: the write freeze ends when the target says no,
     * instead of when an election timeout expires — a measured 7264 ms
     * of frozen writes spent discovering something the cluster already
     * knew. */
    KRAFT_TRANSFER_STATUS_DECLINED,

    /* TARGET_DETACHED — the id this episode names is no longer in this
     * state's configuration.  Its producers are an operator
     * force-quorum eviction, a joint-consensus removal and a
     * configuration rollback: all three take a node out of the voter
     * set without asking whether anything was aimed at it.
     *
     * A TERMINAL, not a refusal: the episode existed, froze writes if
     * it reached READY, and ended for a reason the leader can state.
     * Before this status the same episode ran to its deadline and
     * reported TIMEOUT, which says "the target did not catch up" about
     * a target that had left the cluster.
     *
     * PERMANENT for an operator: re-aiming at the same id cannot
     * succeed while it is out of the configuration (Begin refuses it
     * TARGET_NOT_FOUND).
     *
     * BEGIN NEVER RETURNS IT — like DECLINED and SUPERSEDED it is an
     * EPISODE'S verdict, stamped at the single terminal site — so a
     * switch classifying what Begin answered lists it to stay total and
     * buckets it with the other terminals.
     *
     * APPENDED, never inserted: every value above it keeps the number
     * it had, because these are carried as plain `int` through the
     * embedder's doors and stamped into outcome records that outlive
     * the episode. */
    KRAFT_TRANSFER_STATUS_TARGET_DETACHED
} kraftTransferStatus;

/* THE EPISODE HANDLE — a plain VALUE.  It owns no allocation and no
 * registry entry, so a caller that dies holding one strands nothing
 * and Abandon frees nothing; the marker it describes is driven by the
 * heartbeat driver regardless of who holds the handle.
 *
 * It stores the target's IDENTITY rather than its `kraftNode *`: a
 * membership change can retire the node under a parked poll, and every
 * question a later Poll asks is answerable from the id. */
typedef struct kraftTransferHandle {
    struct kraftState *state;
    kraftNodeId targetId; /* identity, never the pointer */
    kraftTerm armedTerm;  /* transfer.leaderTerm at arm */
    uint64_t seq;         /* transfer.seq at arm — THE episode identity */
    uint64_t deadlineMs;  /* == transfer.timeout at arm */
    bool active;
    /* WAS AN INVITATION SENT?  Written by every Poll that reads the
     * episode — the live bit while it is IN_PROGRESS, the outcome
     * record's bit when the Poll consumes the handle (and so it
     * SURVIVES the consumption, the one field that does), and TRUE when
     * the Poll answers SUPERSEDED, because the record that could say
     * otherwise now describes a later episode.  `invitationOutstanding`
     * follows the same three rules and says whether some SENT copy was
     * NOT declined — the reading a caller may say "nothing changed" on
     * only when it is false. */
    bool invitationSent;
    bool invitationOutstanding;
} kraftTransferHandle;

/* Initiate leadership transfer to a target node
 *
 * Parameters:
 *   state: Current Raft state (must be leader)
 *   targetNode: Node to transfer leadership to
 *
 * Returns:
 *   KRAFT_TRANSFER_STATUS_OK - Transfer initiated successfully
 *   KRAFT_TRANSFER_STATUS_NOT_LEADER - Cannot transfer, not the leader
 *   KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND - Target node doesn't exist
 *   KRAFT_TRANSFER_STATUS_ALREADY_IN_PROGRESS - Transfer already active
 *
 * Algorithm:
 *   1. Validate we're the leader
 *   2. Validate target node exists
 *   3. Set transfer state to CATCHING_UP
 *   4. Aggressively replicate to target
 *   5. When caught up, send TimeoutNow RPC
 *   6. Step down as leader
 *
 * ONE FORM, an act of the state's owner.  The consensus FENCE — every
 * in-flight append has landed, so `currentIndex` is the final frontier,
 * and the READY flip quiesces submits before TimeoutNow — lives in the
 * CATCHING_UP -> READY transition of kraftTransferLeadershipProcess.
 *
 * `out` (may be NULL) receives the episode handle.  On any status
 * other than OK / REDRIVEN the handle is INACTIVE — there is no ticket
 * to consume, so a caller re-Begins rather than polling. */
kraftTransferStatus kraftTransferLeadershipBegin(kraftState *state,
                                                 kraftNode *targetNode,
                                                 kraftTransferHandle *out);

/* NON-TRANSITIONING PROBE of an episode named by its handle, an act of
 * the state's owner.  Answers, and nothing else:
 *
 *   this episode still armed        -> IN_PROGRESS (handle kept)
 *   this episode's record stands    -> its terminal; handle released
 *   a LATER episode has been armed  -> SUPERSEDED;  handle released
 *   the handle is inactive          -> SUPERSEDED (a counted no-op)
 *
 * READ-ONLY BY CONTRACT, and this is the one NEW safety obligation the
 * handle creates.  kraftTransferIsBlocking MUTATES — it retires an
 * expired transfer and cancels a stale-stint one — and that is correct
 * there because it is a SUBMIT GATE: the retirement is what unfreezes
 * writes, and it runs in the act that is about to append.  A PROBE with the
 * same behaviour would make the retirement a function of the poller's cadence:
 * a verb polling fast would unfreeze a group sooner than one polling slowly,
 * and a verb that died mid-park would leave a freeze standing that its own poll
 * would have lifted.  Poll therefore REPORTS an expired deadline as a
 * reading and leaves the retirement where it already is — in the
 * driver and in the submit gate, both level-triggered, neither
 * depending on anybody polling. */
kraftTransferStatus kraftTransferLeadershipPoll(kraftTransferHandle *h);

/* Drop a handle without consuming its outcome.  Idempotent, safe on an
 * inactive or NULL handle, frees nothing.  Costs the episode nothing:
 * the marker it names is driven and retired by the tick regardless of
 * who holds the handle. */
void kraftTransferLeadershipAbandon(kraftTransferHandle *h);

/* THE TERMINAL CLASSIFIER — pure, total, and the ONLY producer of the
 * outcome stamped in the transfer's `last` record.
 *
 * Pure so the arms are testable with no cluster, and total so a new
 * terminal state cannot be added without classifying it (the switch
 * carries no `default:`).
 *
 *   TIMEOUT   — arrived at the terminal already marked TIMEOUT, which
 *               is the expiry funnel's marker and is precisely why
 *               that otherwise-unobservable marker exists;
 *   COMPLETE  — READY, the stint is gone, and the live leader IS the
 *               target: the target won the election it was invited to
 *               run.  The reading cancelled-at-READY could only ever
 *               guess at, now separated from the cases where it is
 *               something else;
 *   NOT_LEADER— the stint is gone and leadership went elsewhere;
 *   OK        — a plain cancel: nothing was frozen (CATCHING_UP), or
 *               the stint still stands and something retired it
 *               deliberately.
 *
 * `liveLeader` is 0 for "no leader known", which can never read as
 * COMPLETE. */
kraftTransferStatus
kraftTransferClassifyTerminal(kraftTransferState stateAtTerminal,
                              bool stintStale, kraftNodeId liveLeader,
                              kraftNodeId target);

/* Get current transfer status
 *
 * Returns:
 *   KRAFT_TRANSFER_STATUS_OK - No transfer in progress
 *   KRAFT_TRANSFER_STATUS_IN_PROGRESS - Transfer ongoing
 *   KRAFT_TRANSFER_STATUS_COMPLETE - Transfer succeeded
 *   KRAFT_TRANSFER_STATUS_TIMEOUT - Transfer failed
 */
kraftTransferStatus kraftTransferLeadershipStatus(kraftState *state);

/* Cancel an ongoing leadership transfer — THE TEST HARNESS EPISODE
 * TERMINAL.
 *
 * Safe to call with nothing in flight.  Retires the marker to NONE and
 * stamps the episode's outcome record, SYNCHRONOUSLY: when it returns
 * the terminal has landed, which is the one property its callers need
 * and the one the deferred pair below cannot promise.
 *
 * WHO MAY CALL THIS — and the set is CLOSED, containing no product
 * path.  Every product frame that ends a leadership stint reaches the
 * transfer through kraftTransferLeadershipCancelLocked (the promotion's
 * backstop) or through kraftTransferLeadershipCancelDeferred plus
 * kraftTransferLeadershipCancelDrain (every other step-down): a
 * cancel mid-act is a schedule change.  The observed-restart reset, which
 * ends no stint, ends a transfer aimed at the restarted peer through
 * kraftTransferLeadershipCancelLocked too, in its own owner act.  What
 * is left is exactly two
 * TEST HARNESSES, each driving ONE episode at a time:
 *
 *   - the kraft unit runner's transfer teardowns (kraftTestRunner.c);
 *   - the embedder's adapter self-test, which fires the terminal
 *     BETWEEN two polls of the same handle.
 *
 * THE TRIPWIRE.  A PRODUCT caller appearing here is a defect, not a
 * style choice — it re-opens on some real thread the unbounded hold
 * every other form in this module exists to remove.  The form cannot be
 * made `static` (its two callers live in different translation units),
 * so the check is a mechanical one:
 *
 *     grep -rn 'kraftTransferLeadershipCancel(' <tree>
 *
 * must match this declaration, its definition in leadershipTransfer.c,
 * kraftTestRunner.c's teardowns and the adapter self-test — AND NOTHING
 * ELSE.  A match anywhere on a step-down, apply-hook, tick or transport
 * path is the defect this note names; the fix is always the deferred
 * pair, which is total on every thread and cannot self-deadlock.
 */
void kraftTransferLeadershipCancel(kraftState *state);

/* THE TARGET DECLINED — handle the invitation's return leg.  Its one
 * caller is the RPC receive path, on the state's owner.
 *
 * Honoured only when a transfer of OURS is armed at READY, `senderId`
 * IS that transfer's target, and `invitationTerm` is the term we
 * invited at; anything else is counted as ignored and dropped.  An
 * honoured decline is STRUCTURAL: it ends the episode and unfreezes
 * writes at once.  Full argument at the definition. */
void kraftTransferLeadershipDeclined(kraftState *state, uint64_t senderId,
                                     uint64_t invitationTerm,
                                     kraftTimeoutNowDeclineReason why);

/* Cancel, inside an act of the state's owner that is not an append.  Two
 * callers: the promotion, which runs the fresh-stint backstop, the
 * log-tail read, the §5.4.2 decision and the no-op append as one act of
 * the state's owner, so no mint of the term's first entry can land inside
 * that window; and the observed-restart reset
 * (kraftLeaderPeerRecordResetOnRestart), a posted owner act of its own,
 * which ends a transfer aimed at the restarted peer with that peer's
 * record. */
void kraftTransferLeadershipCancelLocked(kraftState *state);

/* REQUEST A CANCEL from every product frame that ends a leadership
 * stint.  Records the request as a LEVEL and returns.  The
 * joint-consensus self-removal step-down is the case that forced it:
 * the leader fires that apply hook from inside its own append.
 *
 * The request is applied by kraftTransferLeadershipCancelDrain, and
 * THREE independent passes drive that drain:
 *
 *   - the joint-END drive, one statement past the act that raised the
 *     request;
 *   - the transport loop's receive pass — the one that matters after a
 *     step-down, because a step-down STOPS the heartbeat timer that
 *     beats the driver while inbound frames keep arriving;
 *   - the transfer driver's own beat, as the unconditional backstop.
 *
 * A standing request is semantically free in the meantime: a transfer
 * whose leader has stepped down blocks nothing (the submit gates refuse
 * on role, not on the transfer marker), the submit gate retires a
 * stale-stint marker on its own test, and the episode's deadline
 * retires it regardless. */
void kraftTransferLeadershipCancelDeferred(kraftState *state);

/* THE DRAIN — apply any pending deferred cancel.  TOTAL: an act of the
 * state's owner, it always applies a pending request; the common case
 * is one load of a flag nothing set.  Answers true (the request is
 * gone). */
bool kraftTransferLeadershipCancelDrain(kraftState *state);

/* THE DRIVER PASS of the transfer state machine, beaten by the leader's
 * heartbeat for as long as an episode is armed: drain a deferred
 * cancel, retire an expired marker, retire a marker whose stint is
 * gone, evaluate the catch-up gate, and send (or re-send, spacing
 * permitting) TimeoutNow.
 *
 * An act of the state's owner; answers true (the pass ran).  The
 * freeze bound does not depend on this pass alone: the deadline is
 * enforced in the submit gate as well. */
bool kraftTransferLeadershipProcess(kraftState *state);

/* Check if transfer is active and blocking new writes.
 *
 * TRUE ONLY FROM READY, not from Begin.  This docblock previously
 * claimed "true for the ENTIRE transfer (Begin through completion)",
 * which described the code as it was BEFORE the freeze was moved to the
 * READY phase — a contract that says the opposite of the
 * implementation, on the one predicate whose meaning decides whether
 * client writes are refused.  Raft §3.10 brings the target up to date
 * with writes still flowing and quiesces only before TimeoutNow;
 * CATCHING_UP therefore does not block, and READY (entered by the
 * owner's driver at the instant the catch-up gate closes, so no submit —
 * the same owner's act — can interleave) does.
 *
 * Deadline-aware: a transfer whose deadline has passed is retired here
 * through the same expiry terminal the driver uses, so the freeze is
 * bounded on every path — including configurations or schedules where
 * the heartbeat driver never runs again.
 *
 * An act of the state's owner: this predicate mutates (it can retire an
 * expired transfer), and the freeze invariant depends on the gate
 * transition and this test being ordered by one program order. */
bool kraftTransferIsBlocking(kraftState *state);

/* Deadline extensions REFUSED because the target had not replicated
 * anything new since the previous extension.
 *
 * The re-drive arm in Begin extends a CATCHING_UP deadline only on
 * proof of replication progress; without that condition the deadline
 * became a function of the caller's retry rate and a transfer aimed at
 * a deaf target could never expire.  Export this beside
 * kraft_transfer_rebegin_redriven_total: redrives climbing while this
 * climbs with them is a retry loop aimed at a target that is not
 * moving, and the transfer will (correctly) expire anyway. */
void kraftNoteTransferRefreshDeniedNoProgress(void);
uint64_t kraftTransferRefreshDeniedNoProgressTotal(void);

/* THE transfer-deadline derivation, exported so the tree holds exactly
 * ONE definition of it.
 *
 * A transfer that reaches READY freezes submits until this span
 * elapses, so any rate limiter an embedder wraps around the arming call
 * MUST derive its window from this number rather than re-derive it from
 * the election bound independently.  Two independent derivations of one
 * quantity produce a limiter whose window equals the duration of the
 * thing it limits — which grants zero relief on the first re-fire, and
 * turns a bounded freeze into a continuous one.
 *
 * `electionTimeoutMaxMs == 0` selects the library's own fallback, so a
 * caller with no configured bound gets the same answer the state-based
 * form gives. */
uint64_t kraftTransferDeadlineSpanMsFor(uint32_t electionTimeoutMaxMs);

/* The silence bound past which Begin refuses a target.  ONE election
 * timeout: the span after which a peer that has said nothing provably
 * cannot be counted on to run an election on request.
 *
 * Exported for the same reason as the deadline span — an embedder that
 * filters targets ahead of Begin must be able to prove its own window
 * is no WIDER than this one, or its admissions and this refusal
 * disagree about the same peer. */
uint64_t kraftTransferTargetSilenceBoundMsFor(uint32_t electionTimeoutMaxMs);

/* Begin refused because the target was silent past the bound above.
 * Read it beside an embedder's own target-substitution counters: a
 * non-zero value here with zero substitutions upstream means the
 * embedder's fitness filter is not running, or is running against a
 * WIDER window than this one. */
void kraftNoteTransferRefusedTargetSilent(void);
uint64_t kraftTransferRefusedTargetSilentTotal(void);

/* THE WRITE-OUTAGE MEASUREMENT.  Cumulative and worst-case wall time
 * spent in KRAFT_TRANSFER_READY — exactly the window in which
 * kraftTransferIsBlocking refuses submits.
 *
 * kraft_transfer-blocked SUBMIT REFUSALS count refusals, which is a
 * function of how often a client retries and not of how long the freeze
 * lasted: a six-second freeze that falls between two retries reads as
 * zero there.  These two are the duration itself, so an outage is
 * visible whether or not anyone was writing through it.  Accounted once
 * per transfer, at whichever terminal retires it (cancel or expiry), so
 * a single freeze is never double-booked. */
uint64_t kraftTransferBlockedMsTotal(void);
uint64_t kraftTransferBlockedMsMax(void);

/* Polls whose handle named an episode this state had already replaced.
 *
 * MUST STAY ZERO in any fixture that issues one transfer at a time: a
 * movement names a caller holding a handle across an episode boundary,
 * which is a caller waiting for an outcome it will never be told
 * about.  Kept apart from the inactive-handle rail below, which is a
 * doubled poll and harmless. */
void kraftNoteTransferPollSuperseded(void);
uint64_t kraftTransferPollSupersededTotal(void);

/* Polls of a handle that names no episode — never armed (the caller
 * polled after a refused Begin instead of re-Beginning) or already
 * consumed (a doubled poll).  INFORMATIONAL: the call is a no-op that
 * consumes nothing, and it is counted only so a caller misusing the
 * handle discipline is visible rather than silent. */
void kraftNoteTransferPollInactive(void);
uint64_t kraftTransferPollInactiveTotal(void);

#endif /* LEADERSHIP_TRANSFER_H */
