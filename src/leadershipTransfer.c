#include "leadershipTransfer.h"
#include "kraftLogTxnWake.h" /* the freeze's end, published */
#include "rpc.h"
#include <inttypes.h>
#include <stdatomic.h>

/* Transfer deadline span: twice the configured election-timeout upper
 * bound — long enough for the target to win one election, short enough
 * that a stalled transfer cannot freeze writes past a second election
 * cycle.  Derived from the live configuration, never a constant, so it
 * tracks whatever election timing the embedder runs.
 *
 * EXPORTED in its config-pure form because an embedder that rate-limits
 * its own arming calls must derive that window from THIS span.  When
 * the limiter re-derived `2 x electionMax` for itself, the two spellings
 * were the same number by coincidence and the limiter expired at the
 * exact instant the freeze it limits lifted — a rate limiter granting
 * zero relief, which reads as one continuous outage rather than two. */
uint64_t kraftTransferDeadlineSpanMsFor(uint32_t electionTimeoutMaxMs) {
    const uint32_t election_max = electionTimeoutMaxMs
                                      ? electionTimeoutMaxMs
                                      : KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS;
    return (uint64_t)election_max * 2u;
}

static uint64_t transferDeadlineSpanMs(const kraftState *state) {
    return kraftTransferDeadlineSpanMsFor(state->config.electionTimeoutMaxMs);
}

/* THE TARGET-LIVENESS BOUND for the Begin backstop.
 *
 * ONE election timeout — the span after which a peer that has sent
 * nothing provably cannot be counted on to run an election when asked.
 * Wider than any sane embedder-side freshness window on purpose: this
 * is the backstop, and a backstop that fires BEFORE the policy filter
 * would turn a retargetable misalignment into a bare refusal the
 * embedder cannot act on. */
uint64_t kraftTransferTargetSilenceBoundMsFor(uint32_t electionTimeoutMaxMs) {
    return electionTimeoutMaxMs
               ? (uint64_t)electionTimeoutMaxMs
               : (uint64_t)KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS;
}

/* Defined below, next to the transfer state machine; forward-declared
 * because the READY re-drive arm in Begin re-sends TimeoutNow under the
 * same spacing rule the heartbeat arm uses. */
static void sendTimeoutNow(kraftState *state, kraftNode *target);
static bool timeoutNowResendDue(const kraftState *state);

/* Cancel, from inside an owner act on the transfer.  Forward-declared
 * because the expiry funnel just below is the first user. */
static void transferCancelLocked(kraftState *state);

/* Refreshes denied for lack of replication progress — see the
 * progress-gated re-drive arm in Begin.  A rising count beside a flat
 * kraft_transfer_rebegin_redriven_total is a retry loop aimed at a
 * target that is not actually catching up, which is precisely the shape
 * that used to hold a transfer in flight forever. */
static _Atomic uint64_t g_transfer_refresh_denied_no_progress = 0;

void kraftNoteTransferRefreshDeniedNoProgress(void) {
    atomic_fetch_add_explicit(&g_transfer_refresh_denied_no_progress, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferRefreshDeniedNoProgressTotal(void) {
    return atomic_load_explicit(&g_transfer_refresh_denied_no_progress,
                                memory_order_relaxed);
}

/* Begins refused because the target was silent past one election
 * timeout.  See the refusal arm in Begin for the argument. */
static _Atomic uint64_t g_transfer_refused_target_silent = 0;

void kraftNoteTransferRefusedTargetSilent(void) {
    atomic_fetch_add_explicit(&g_transfer_refused_target_silent, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferRefusedTargetSilentTotal(void) {
    return atomic_load_explicit(&g_transfer_refused_target_silent,
                                memory_order_relaxed);
}

/* THE WRITE-OUTAGE LEDGER — cumulative and worst-case ms spent in
 * KRAFT_TRANSFER_READY, which is precisely the window
 * kraftTransferIsBlocking refuses submits in.  Written at the single
 * accounting site below, once per transfer. */
static _Atomic uint64_t g_transfer_blocked_ms_total = 0;
static _Atomic uint64_t g_transfer_blocked_ms_max = 0;

uint64_t kraftTransferBlockedMsTotal(void) {
    return atomic_load_explicit(&g_transfer_blocked_ms_total,
                                memory_order_relaxed);
}

uint64_t kraftTransferBlockedMsMax(void) {
    return atomic_load_explicit(&g_transfer_blocked_ms_max,
                                memory_order_relaxed);
}

/* THE HANDLE RAILS; the contracts are in the header beside each
 * declaration. */
static _Atomic uint64_t g_transfer_poll_superseded = 0;
static _Atomic uint64_t g_transfer_poll_inactive = 0;

void kraftNoteTransferPollSuperseded(void) {
    atomic_fetch_add_explicit(&g_transfer_poll_superseded, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferPollSupersededTotal(void) {
    return atomic_load_explicit(&g_transfer_poll_superseded,
                                memory_order_relaxed);
}

void kraftNoteTransferPollInactive(void) {
    atomic_fetch_add_explicit(&g_transfer_poll_inactive, 1,
                              memory_order_relaxed);
}

uint64_t kraftTransferPollInactiveTotal(void) {
    return atomic_load_explicit(&g_transfer_poll_inactive,
                                memory_order_relaxed);
}

/* Close out a freeze: fold the READY span into the ledger and clear the
 * anchor so the same freeze can never be booked twice.
 *
 * Keyed on `readyEnteredMs != 0` rather than on `state == READY`
 * deliberately.  The expiry funnel sets KRAFT_TRANSFER_TIMEOUT before
 * it cancels (so an expiry does not also tally as an at-READY cancel),
 * which means a state test would silently drop the expiry arm — and the
 * expiry arm is the one that spends the FULL deadline frozen.  The
 * anchor is set only at the gate transition and cleared only here, so
 * it is exactly "a freeze is open".
 *
 * Callers are acts of the state's owner. */
static void transferAccountBlockedSpan(kraftState *state) {
    const uint64_t entered = state->transfer.readyEnteredMs;
    if (entered == 0) {
        return;
    }
    state->transfer.readyEnteredMs = 0;
    const uint64_t now = kraftStateNowMs(state);
    const uint64_t span = now > entered ? now - entered : 0;
    atomic_fetch_add_explicit(&g_transfer_blocked_ms_total, span,
                              memory_order_relaxed);
    uint64_t prev_max =
        atomic_load_explicit(&g_transfer_blocked_ms_max, memory_order_relaxed);
    while (span > prev_max && !atomic_compare_exchange_weak_explicit(
                                  &g_transfer_blocked_ms_max, &prev_max, span,
                                  memory_order_relaxed, memory_order_relaxed)) {
        /* prev_max reloaded by the exchange; retry while still lower. */
    }
}

/* True when the in-flight transfer belongs to a leadership stint we no
 * longer hold: we are not the leader, or we lead under a DIFFERENT term
 * than the one that armed it (deposed and re-elected, which the role
 * test alone cannot see).
 *
 * This is the enforcer for "a transfer never survives its owner's loss
 * of leadership".  That property was previously carried entirely by the
 * five step-down sites remembering to Cancel — kraft.c's
 * kraftStepDownIfLeader, rpc.c's two §5.1 higher-term adoptions and its
 * joint-consensus self-removal, plus the fresh-stint backstop in
 * kraftRpcPromoteToLeader.  They are all correct today; the audit
 * confirmed it site by site.  But the property they uphold had no owner:
 * nothing verified it, so the first role transition added without a
 * Cancel would leave a marker that freezes writes on behalf of a
 * leadership this node has lost, and the only symptom would be a write
 * outage with no cause.  Checking it where the transfer is USED makes
 * the invariant self-enforcing.
 *
 * The unstamped carve-out (either term 0) mirrors the submit fences in
 * kraft.c and rpcLeader.c: leaderTerm is 0 only for a role forced
 * outside the election path, where term-based reasoning does not apply.
 *
 * Callers are acts of the state's owner. */
static bool transferStintIsStale(const kraftState *state) {
    if (!IS_LEADER(state->self)) {
        return true;
    }
    const kraftTerm armed = state->transfer.leaderTerm;
    const kraftTerm live = state->self->consensus.leaderTerm;
    return armed != 0 && live != 0 && armed != live;
}

/* THE TERMINAL CLASSIFIER — pure and total; see the header for the
 * meaning of each arm.
 *
 * TOTAL BY CONSTRUCTION: the switch carries no `default:`, so a state
 * added to kraftTransferState without a terminal reading of its own is
 * a compiler diagnostic rather than a silent fold into the most
 * permissive answer.  The return after the switch is unreachable for
 * every value of the enum and exists only because the standard does
 * not let the compiler know that. */
kraftTransferStatus
kraftTransferClassifyTerminal(kraftTransferState stateAtTerminal,
                              bool stintStale, kraftNodeId liveLeader,
                              kraftNodeId target) {
    switch (stateAtTerminal) {
    case KRAFT_TRANSFER_TIMEOUT:
        /* The expiry funnel's marker, set immediately before it
         * cancels — the ONE reading that distinguishes "the deadline
         * passed with the gate unmet" from every other terminal, and
         * unobservable anywhere else because the marker's whole life
         * is inside one critical section. */
        return KRAFT_TRANSFER_STATUS_TIMEOUT;
    case KRAFT_TRANSFER_READY:
        if (!stintStale) {
            /* Still our stint: something retired a frozen transfer
             * deliberately (an operator cancel, a self-removing
             * membership change).  Not a failure and not a
             * succession. */
            return KRAFT_TRANSFER_STATUS_OK;
        }
        if (target != 0 && liveLeader == target) {
            /* TimeoutNow was sent, the stint is gone, and the node now
             * leading IS the one we invited: the transfer did exactly
             * what it was for. */
            return KRAFT_TRANSFER_STATUS_COMPLETE;
        }
        return KRAFT_TRANSFER_STATUS_NOT_LEADER;
    case KRAFT_TRANSFER_CATCHING_UP:
        /* No freeze was ever imposed and no invitation was ever sent,
         * so the only question left is whether we still lead. */
        return stintStale ? KRAFT_TRANSFER_STATUS_NOT_LEADER
                          : KRAFT_TRANSFER_STATUS_OK;
    case KRAFT_TRANSFER_NONE:
        /* No episode: the caller of a terminal with nothing armed.  OK
         * is the same answer kraftTransferLeadershipStatus gives for an
         * idle state, so the two never disagree. */
        return KRAFT_TRANSFER_STATUS_OK;
    }
    return KRAFT_TRANSFER_STATUS_OK;
}

/* Stamp the outcome record for the episode about to be retired.
 *
 * Called from the single freeze-accounting site, BEFORE the live
 * fields are zeroed — which is the entire point: after the zeroing
 * there is nothing left to classify, and a poll arriving one
 * instruction later would read an idle struct and report "nothing in
 * flight", the reading that let seventeen consecutive handoff verbs
 * answer "submitted" while leadership never moved once.
 *
 * `seq` and `last` are the two fields the terminal does NOT clear.
 *
 * Callers are acts of the state's owner. */
static void transferStampLastLocked(kraftState *state) {
    /* A VALUE: the record outlives the target node's lifetime. */
    kraftNodeId liveLeader = 0;
    (void)kraftLeaderIdSnapshot(state, &liveLeader);
    /* NO NODE IS DEREFERENCED HERE.  The id IS the answer: `last.target`
     * is a kraftNodeId, and asking the configuration for a node in order
     * to read back the id this record already holds was the whole of the
     * defect this stamp reported from. */
    const kraftNodeId target = state->transfer.targetId;

    /* THE RESOLVE EXISTS ONLY TO CLASSIFY, and its failure arm IS the
     * classification.  A target the live configuration no longer names
     * has been evicted, removed by a joint-consensus round or rolled
     * back out — the episode cannot complete and its deadline has
     * nothing left to measure.  Under the reader gate because the
     * resolver publishes no hold (kraft.h); nothing escapes the
     * bracket but a boolean.
     *
     * UNCONDITIONAL, and deliberately not guarded by `target != 0`:
     * every caller reaches this inside transferCancelLocked's "a
     * transfer is standing" test, so an episode is always armed here —
     * and an id of 0 is a LEGITIMATE peer in kraft's own simulator, so
     * a zero sentinel would read a real target as absent. */
    kraftStateNodeReadersEnter(state);
    const bool targetDetached =
        (kraftStateNodeByIdLocked(state, target) == NULL);
    kraftStateNodeReadersExit(state);

    state->transfer.last.seq = state->transfer.seq;
    state->transfer.last.target = target;
    state->transfer.last.leaderTerm = state->transfer.leaderTerm;
    state->transfer.last.invitationSent = state->transfer.invitationSends > 0;
    state->transfer.last.invitationOutstanding =
        state->transfer.invitationSends > state->transfer.invitationDeclines;
    /* A REPORTED DECLINE OUTRANKS EVERY INFERENCE.  The classifier
     * below reads local state, and local state cannot tell "the target
     * said no" from "the target has not answered yet" — which is the
     * whole reason the target now says so on the wire.  When it has,
     * that fact IS the verdict.
     *
     * A DETACHED TARGET IS THE SAME SHAPE, one rank down: a resolve that
     * found nothing is a FACT about the configuration, not an inference
     * from local state, so it outranks the classifier — which would
     * otherwise report TIMEOUT, i.e. "the target did not catch up",
     * about a node that had left the cluster.  It ranks BELOW the
     * decline because a target that answered is a stronger reading than
     * one the configuration has since dropped. */
    state->transfer.last.outcome =
        state->transfer.declinedByTarget
            ? (int32_t)KRAFT_TRANSFER_STATUS_DECLINED
        : targetDetached ? (int32_t)KRAFT_TRANSFER_STATUS_TARGET_DETACHED
                         : (int32_t)kraftTransferClassifyTerminal(
                               state->transfer.state,
                               transferStintIsStale(state), liveLeader, target);
    /* THE TALLY SITS WITH THE TERMINAL, not with the detach that caused
     * it: this is the one site every terminal reaches, so it is the one
     * site a verdict — and its count — can be written exactly once per
     * episode. */
    if (!state->transfer.declinedByTarget && targetDetached) {
        kraftNoteTransferTargetDetached();
    }
    state->transfer.last.endedMs = kraftStateNowMs(state);
}

/* THE SINGLE EXPIRY TERMINAL.
 *
 * Three sites detect a passed deadline — the heartbeat driver
 * (kraftTransferLeadershipProcess), the submit-gate lazy check
 * (kraftTransferIsBlocking) and Begin's stale-marker self-heal — and
 * before this funnel each open-coded the retirement differently, with
 * two consequences that the counters could not survive:
 *
 *   - the DRIVER, which is the path that retires almost every expiry
 *     (the heartbeat runs whether or not anything is submitting), set
 *     KRAFT_TRANSFER_TIMEOUT and cancelled without ever calling
 *     kraftNoteTransferExpired.  kraft_transfer_expired_total therefore
 *     under-reported by construction — it could only ever count the
 *     expiries that happened to be discovered by a racing submit — and
 *     "expired == 0" was published as evidence about transfer behaviour
 *     while the primary expiry path was silent;
 *   - the two lazy sites called kraftNoteTransferExpired and then
 *     Cancel with the state still READY, so Cancel ALSO tallied
 *     kraft_transfer_cancelled_at_ready.  A single expiry at READY
 *     double-booked as both terminals, poisoning exactly the
 *     abandonment-vs-deposition comparison those two counters exist to
 *     support.
 *
 * One funnel: tally the expiry, move to TIMEOUT so Cancel reads an
 * expiry (not an at-READY cancel), then cancel.  Expiry and
 * cancellation are DISJOINT terminals in the counters after this, which
 * is the property the readings are interpreted under.
 *
 * Callers are acts of the state's owner. */
static void retireExpiredTransfer(kraftState *state) {
    D("Leadership transfer deadline passed; retiring the stalled "
      "transfer and unblocking writes");
    kraftNoteTransferExpired();
    state->transfer.state = KRAFT_TRANSFER_TIMEOUT;
    transferCancelLocked(state);
}

/* THE DETACHED TERMINAL'S FUNNEL — the expiry funnel's sibling, reached
 * when a reader resolves the id this episode names and the live
 * configuration does not name it: an operator eviction, a
 * joint-consensus removal or a configuration rollback took the target
 * out of the voter set.  The episode cannot complete, so it is retired
 * HERE rather than at its deadline, which is up to two election
 * timeouts of a READY write freeze spent on an election that cannot
 * happen.
 *
 * IT TALLIES NOTHING AND SETS NO MARKER.  The classification and its
 * count belong to the stamp (transferStampLastLocked), which performs
 * the same resolve and is the single site every terminal reaches — so
 * an episode retired this way is counted exactly once, whichever reader
 * noticed first.  What this funnel adds over a bare cancel is the LINE:
 * a retirement caused by a membership change reads as one.
 *
 * Expiry is untouched — a detached episode did not reach its deadline —
 * and a cancel while READY still books cancelled_at_ready, which is
 * named for the FACT (an episode retired at READY) while the detached
 * tally says why.
 *
 * Callers are acts of the state's owner. */
static void transferRetireTargetDetachedLocked(kraftState *state) {
    D("Leadership transfer target is no longer in this state's "
      "configuration; retiring the transfer now rather than at its "
      "deadline");
    transferCancelLocked(state);
}

/* Fill an episode handle from the transfer this act just armed.
 *
 * Called at both arming terminals — the fresh arm and the same-target
 * re-drive — because a caller awaiting THIS target is awaiting the
 * episode that is in flight, whichever of the two put it there.
 *
 * Callers are acts of the state's owner. */
static void transferHandleArmLocked(kraftState *state,
                                    kraftTransferHandle *out) {
    if (!out) {
        return;
    }
    out->state = state;
    /* A FIELD COPY, no resolve and no gate: both sides of this
     * assignment are the target's IDENTITY, which is what the handle
     * has always carried and what the record now carries too. */
    out->targetId = state->transfer.targetId;
    out->armedTerm = state->transfer.leaderTerm;
    out->seq = state->transfer.seq;
    out->deadlineMs = state->transfer.timeout;
    out->active = true;
}

/* THE ONE BEGIN LADDER, one act of the state's owner.
 *
 * `out` (may be NULL) receives the episode handle at the two arming
 * terminals and is left inactive everywhere else. */
static kraftTransferStatus beginImpl(kraftState *state, kraftNode *targetNode,
                                     kraftTransferHandle *out) {
    if (out) {
        *out = (kraftTransferHandle){0};
    }
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): a transfer is an act on
     * the state's leadership, counted here when it runs off the owner. */
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipBegin");

    /* Arming and driving must be enabled TOGETHER: the transfer's
     * progress/expiry driver (kraftTransferLeadershipProcess) runs
     * behind this same flag on the heartbeat path, so an armed
     * transfer with the driver disabled would depend solely on the
     * lazy expiry in the blocking predicate.  Refusing here keeps the
     * pair inseparable. */
    if (!state->config.enableLeadershipTransfer) {
        D("Cannot transfer leadership: transfers disabled by config");
        return KRAFT_TRANSFER_STATUS_DISABLED;
    }

    /* Validate we're the leader */
    if (!IS_LEADER(state->self)) {
        D("Cannot transfer leadership: not the leader");
        return KRAFT_TRANSFER_STATUS_NOT_LEADER;
    }

    /* EVERY read and write of state->transfer below is an act of the
     * state's owner, as is the driver's catch-up gate: Begin's re-drive
     * arm's phase test and its deadline write are one indivisible step
     * with respect to the gate's CATCHING_UP -> READY transition, by
     * program order.
     *
     * kraftRpcSendHeartbeat re-enters kraftTransferLeadershipProcess,
     * so it runs after this ladder's last write (`pushHeartbeat`
     * below). */
    bool pushHeartbeat = false;

    /* THE CALLER'S TARGET, READ ONCE AS AN IDENTITY.  Every question
     * this function asks about the caller's node — the same-target
     * re-drive test below, the silence backstop, the store into the
     * record — is a question about its ID, and the id is a value the
     * node's lifetime cannot invalidate.  Read under the reader gate,
     * which is the only bracket in which the caller-supplied pointer
     * may be dereferenced at all (the caller holds none across Begin).
     *
     * READING IT HERE ALSO CLOSES AN ABA HAZARD in the re-drive test:
     * comparing POINTERS made a freed node's address, handed back by a
     * later kraftNodeNew, compare EQUAL — and re-drove an episode aimed
     * at a different peer. */
    kraftNodeId callerTargetId = 0;
    if (targetNode) {
        kraftStateNodeReadersEnter(state);
        callerTargetId = targetNode->nodeId;
        kraftStateNodeReadersExit(state);
    }

    /* Check if transfer already in progress.
     *
     * Expiry self-heal: the transfer timeout is otherwise enforced only
     * by kraftTransferLeadershipProcess, which runs on the LEADER's
     * heartbeat path — a node that stepped down mid-transfer (or whose
     * config gates Process off) carries the in-flight marker with no
     * driver to expire it.  Role transitions also cancel (see the
     * BECOME sites), but a marker that survived by any path must not
     * veto transfers forever: an in-flight entry whose own deadline has
     * passed is abandoned, so clear it and let this Begin proceed.  The
     * bound is the per-transfer timeout stamped at Begin time — no
     * additional constant. */
    if (state->transfer.state != KRAFT_TRANSFER_NONE) {
        if (kraftStateNowMs(state) >= state->transfer.timeout) {
            D("Stale leadership transfer expired (deadline passed); "
              "clearing and accepting new transfer");
            retireExpiredTransfer(state);
        } else if (targetNode && state->transfer.targetId == callerTargetId) {
            /* SAME TARGET: RE-DRIVE, DO NOT REFUSE.
             *
             * A Begin naming the node we are already driving toward is
             * not a conflicting request — it is the caller doing exactly
             * what the failure terminal told it to do ("Re-run
             * PROMOTE").  Refusing it as ALREADY_IN_PROGRESS made every
             * retry inside the deadline window a guaranteed no-op, so a
             * transfer that needed longer than one window could never be
             * helped by the retries aimed at it: observed as 6x "a
             * leadership transfer is already in flight for this shard"
             * against 4x "leadership never reached the target within the
             * await budget" in one run — the retries colliding with the
             * very transfer they were meant to re-drive.
             *
             * PHASE-AWARE, AND THE DEADLINE REFRESH IS NOT.  Refreshing
             * unconditionally — as the first version of this arm did —
             * is safe in CATCHING_UP, where writes flow and the clock
             * only bounds how long we keep feeding the target.  It is
             * NOT safe at READY: READY freezes writes
             * (kraftTransferIsBlocking), so a re-Begin that pushed the
             * deadline out extended a WRITE OUTAGE, and since the
             * failure terminal invites the caller to "Re-run PROMOTE",
             * a retry loop could hold the freeze open indefinitely —
             * the expiry that is supposed to abort and unfreeze would
             * never fire.  A self-inflicted version of exactly the
             * Begin-time-freeze outage the phase split just removed.
             *
             * So: refresh only while CATCHING_UP.  At READY the correct
             * re-drive is to re-send TimeoutNow against the ORIGINAL
             * deadline — the target may simply have missed it, and
             * TimeoutNow is idempotent (it tells the target to start an
             * election; a target that already did is unaffected) —
             * letting expiry fire on schedule and unfreeze.
             *
             * AND THE CATCHING_UP REFRESH IS EARNED, NOT GRANTED.  An
             * unconditional refresh makes the deadline a function of the
             * CALLER'S RETRY RATE rather than of the transfer, and that
             * is a liveness hole with a name: a caller re-running PROMOTE
             * every 200 ms against a permanently deaf target refreshes a
             * ~1 s deadline five times a second, so the transfer NEVER
             * expires, the in-flight marker never clears, and every
             * Begin for a DIFFERENT target is refused ALREADY_IN_PROGRESS
             * forever.  A transfer that cannot fail cannot be retried
             * elsewhere — the failure terminal that tells the operator to
             * re-run is the very thing that prevents the state machine
             * from reaching one.
             *
             * So the refresh is conditioned on PROOF OF WORK: extend only
             * when the target's matchIndex has advanced past the value
             * observed at the last grant.  transfer.targetMatchIndex is
             * that watermark (it is written here and at Begin, never by
             * the driver, so it answers "has the target moved since we
             * last paid for it?" rather than "where is the target now?").
             *
             * The bound this buys, and it is the invariant the whole
             * machine rests on: a transfer terminates within one deadline
             * span of its last observed replication progress — so a deaf
             * or stalled target expires on schedule no matter how hard
             * the caller retries, while a genuinely catching-up target
             * over a long log still gets the extensions it needs (the
             * case the refresh was introduced for). */
            /* THE STORED ID IS RESOLVED BEFORE ANYTHING IS DRIVEN, and
             * ONE hold covers the resolve and every use of what it
             * answered — the watermark read and the TimeoutNow re-send
             * alike.  A hold re-entered per deref would leave a window
             * between derefs, and a deref of a pointer loaded outside a
             * hold discharges nothing at all (kraft.h, at the gate). */
            bool redriveTargetGone = false;
            {
                KRAFT_NODE_READERS_HOLD(state);
                kraftNode *const redriveTarget =
                    kraftStateNodeByIdLocked(state, state->transfer.targetId);
                if (!redriveTarget) {
                    /* THE TARGET LEFT THE CONFIGURATION between the arm
                     * and this re-drive.  Nothing is re-driven and
                     * nothing is counted as a re-drive: this call is
                     * about to learn, from the fresh ladder below, that
                     * the node it names is not in the cluster. */
                    redriveTargetGone = true;
                } else if (state->transfer.state ==
                           KRAFT_TRANSFER_CATCHING_UP) {
                    kraftNoteTransferRebeginRedriven();
                    const kraftRpcUniqueIndex observedMatch =
                        redriveTarget->consensus.leaderData.matchIndex;
                    if (observedMatch > state->transfer.targetMatchIndex) {
                        state->transfer.targetMatchIndex = observedMatch;
                        state->transfer.timeout = kraftStateNowMs(state) +
                                                  transferDeadlineSpanMs(state);
                        D("Leadership transfer re-driven (catch-up; target "
                          "advanced to matchIndex=%" PRIu64
                          ", deadline refreshed)",
                          (uint64_t)observedMatch);
                    } else {
                        kraftNoteTransferRefreshDeniedNoProgress();
                        D("Leadership transfer re-driven (catch-up) but the "
                          "deadline is NOT refreshed: target matchIndex "
                          "%" PRIu64 " has not advanced past the watermark "
                          "%" PRIu64 " — expiry must stay on schedule",
                          (uint64_t)observedMatch,
                          (uint64_t)state->transfer.targetMatchIndex);
                    }
                    /* Push either way: the re-drive's job is to feed the
                     * target, and a target that is behind needs the
                     * AppendEntries whether or not it earned more clock. */
                    pushHeartbeat = true;
                } else {
                    kraftNoteTransferRebeginRedriven();
                    /* Same spacing as the heartbeat arm: an operator retry
                     * loop must not be able to drive depositions any faster
                     * than the state machine would on its own. */
                    if (timeoutNowResendDue(state)) {
                        D("Leadership transfer re-driven at READY: re-sending "
                          "TimeoutNow on the ORIGINAL deadline (no refresh — "
                          "the freeze must stay bounded)");
                        sendTimeoutNow(state, redriveTarget);
                    } else {
                        D("Leadership transfer re-drive at READY suppressed: "
                          "TimeoutNow spacing not yet elapsed");
                    }
                }
            }
            if (!redriveTargetGone) {
                /* THE HANDLE NAMES THE EPISODE IN FLIGHT, not a new one.
                 * A re-drive is the same episode by definition — it does
                 * not bump `seq` — and a caller awaiting this target is
                 * awaiting exactly that episode's terminal, so it gets a
                 * handle that resolves against it. */
                transferHandleArmLocked(state, out);
                /* Distinct status: success for a caller awaiting THIS
                 * target, but not a fresh initiation — counters that tally
                 * initiated transfers must not count a re-drive. */
                if (pushHeartbeat) {
                    /* The push is this call's own act on the state's
                     * owner: the re-drive's job is to FEED the target. */
                    kraftRpcSendHeartbeat(state);
                }
                return KRAFT_TRANSFER_STATUS_REDRIVEN;
            }
            /* RETIRE AND FALL THROUGH, the same shape as the stale-marker
             * self-heal above: the episode ends on the detached terminal
             * and this Begin proceeds down the fresh ladder, where the
             * membership gate answers the caller TARGET_NOT_FOUND about
             * the very id it asked for.  Two honest answers in one pass,
             * where before there was one deadline of silence. */
            transferRetireTargetDetachedLocked(state);
        } else {
            D("Cannot transfer leadership: transfer already in progress");
            return KRAFT_TRANSFER_STATUS_ALREADY_IN_PROGRESS;
        }
    }

    /* Validate target node exists.
     *
     * Ordered AFTER the in-flight block on purpose: the stale-marker
     * self-heal above must still run for a NULL-target call (it is the
     * only lazy expiry a non-submitting, non-heartbeating node ever
     * gets), while the diagnosis a NULL target deserves is
     * TARGET_NOT_FOUND — not the ALREADY_IN_PROGRESS it used to collect
     * by falling through the re-drive test's `targetNode &&` guard. */
    if (!targetNode) {
        D("Cannot transfer leadership: target node is NULL");
        return KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND;
    }

    /* Don't transfer to ourselves.  READER GATE around every deref of
     * the caller-supplied targetNode in this function: the caller holds
     * no arena gate across Begin, and the node's lifetime is the
     * arena's (a concurrent detach retires it and the free waits only
     * for readers who Entered) — see transferStampLastLocked. */
    kraftStateNodeReadersEnter(state);
    const bool targetIsOurself = targetNode->isOurself;
    kraftStateNodeReadersExit(state);
    if (targetIsOurself) {
        D("Cannot transfer leadership: target is ourselves");
        return KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND;
    }

    /* Validate target is a VOTER of our configuration: a learner
     * member receives the log but can neither campaign nor be elected,
     * so a transfer to it could never complete. */
    bool targetInOld = vecPtrContains(NODES_OLD_NODES(state), targetNode) &&
                       kraftNodeIsVoterIn(targetNode, KRAFT_RUN_OLD);
    bool targetInNew = vecPtrContains(NODES_NEW_NODES(state), targetNode) &&
                       kraftNodeIsVoterIn(targetNode, KRAFT_RUN_NEW);

    if (!targetInOld && !targetInNew) {
        D("Cannot transfer leadership: target not in cluster");
        return KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND;
    }

    /* TARGET LIVENESS — the last gate before arming, and the one the
     * catch-up gate structurally cannot supply.
     *
     * The gate in Process is an INDEX gate: matchIndex >= currentIndex.
     * matchIndex is a monotone ratchet written only when an
     * AppendEntries-OK is accepted, and it is never reset — not by peer
     * death, not at promotion.  So on a QUIET group (nothing appended
     * since the peer went silent) a corpse satisfies the gate BY
     * CONSTRUCTION: the transfer flips to READY on the first Process
     * tick and kraftTransferIsBlocking then refuses every submit on the
     * group for the whole deadline, in exchange for an election the
     * target cannot run.  The index gate attests CAUGHT-UP; it has
     * never attested ALIVE.
     *
     * lastContact does attest alive: it is stamped on every RECEIVED
     * RPC, so it decays for a peer that has stopped answering, and the
     * oracle fails safe (unknown and never-heard both read UINT64_MAX).
     * One election timeout is the bound at which the target provably
     * cannot be relied on to run an election on request.
     *
     * A BACKSTOP, not the policy: Begin cannot pick a different target,
     * so an embedder that wants the group aligned must filter targets
     * itself and treat this status as evidence its filter was bypassed.
     * It must exist anyway, because Begin is also reached from operator
     * verbs and from rebalance, and a six-second write freeze at a node
     * that cannot answer must be impossible at the minting site
     * regardless of who asked. */
    const kraftNodeId target_node_id = callerTargetId;
    const uint64_t target_silence_ms =
        kraftNodeSilenceMs(state, target_node_id);
    const uint64_t target_silence_bound_ms =
        kraftTransferTargetSilenceBoundMsFor(
            state->config.electionTimeoutMaxMs);
    if (target_silence_ms > target_silence_bound_ms) {
        D("Cannot transfer leadership: target silent for %" PRIu64
          " ms (bound %" PRIu64 " ms) — refusing to freeze writes for an "
          "election it cannot run",
          target_silence_ms, target_silence_bound_ms);
        kraftNoteTransferRefusedTargetSilent();
        return KRAFT_TRANSFER_STATUS_TARGET_NOT_LIVE;
    }

    /* Initialize transfer state.  TOTAL over the struct — every field
     * is written here, so a fresh transfer never inherits a byte from
     * the previous one.  lastTimeoutNowMs in particular: Cancel does
     * clear it, so the zero is already implied on every reachable path,
     * but I3 (at most one TimeoutNow per election interval per
     * transfer) then rests on an invariant proved elsewhere instead of
     * on the initialization in front of you.  Writing it makes the rate
     * limit's starting point local and obvious. */
    /* THE IDENTITY, already read under the gate at the top of this
     * call — the record remembers WHICH NODE, never WHERE it is. */
    state->transfer.targetId = callerTargetId;
    state->transfer.state = KRAFT_TRANSFER_CATCHING_UP;
    state->transfer.startTime = kraftStateNowMs(state);
    state->transfer.timeout =
        state->transfer.startTime + transferDeadlineSpanMs(state);
    /* Reader gate around the matchIndex read; the copy below is what
     * the arm's log reports, so the node is not dereferenced again. */
    kraftStateNodeReadersEnter(state);
    const kraftRpcUniqueIndex targetMatchAtArm =
        targetNode->consensus.leaderData.matchIndex;
    kraftStateNodeReadersExit(state);
    state->transfer.targetMatchIndex = targetMatchAtArm;
    state->transfer.lastTimeoutNowMs = 0;
    state->transfer.readyEnteredMs = 0;
    state->transfer.leaderTerm = state->self->consensus.leaderTerm;
    /* THE EPISODE IDENTITY, minted HERE and nowhere else — this is the
     * one site that arms a transfer, so this is the one site that can
     * mint the identity a later poll resolves against.  Monotone and
     * never cleared: the terminal zeroes the live fields around it and
     * leaves this standing, which is what lets the outcome record be
     * read BY IDENTITY after the struct has been recycled. */
    state->transfer.seq += 1;

    D("Starting leadership transfer to node %" PRIu64
      " (current matchIndex: %" PRIu64 ", episode seq=%" PRIu64 ")",
      (uint64_t)callerTargetId, (uint64_t)targetMatchAtArm,
      state->transfer.seq);

    transferHandleArmLocked(state, out);

    /* Immediately send AppendEntries to help target catch up, after the
     * ladder's last write (the send re-enters
     * kraftTransferLeadershipProcess).  The Begin is an act of the
     * state's owner, so the send is made here in its program order. */
    kraftRpcSendHeartbeat(state);

    return KRAFT_TRANSFER_STATUS_OK;
}

/* Initiate leadership transfer to target node: one `beginImpl` pass,
 * handing back the episode handle when `out` is non-NULL. */
kraftTransferStatus kraftTransferLeadershipBegin(kraftState *state,
                                                 kraftNode *targetNode,
                                                 kraftTransferHandle *out) {
    return beginImpl(state, targetNode, out);
}

void kraftTransferLeadershipAbandon(kraftTransferHandle *h) {
    if (!h) {
        return;
    }
    /* The handle owns nothing — no allocation, no registry slot, no
     * reference the transfer can observe — so dropping it is a local
     * clear and the episode continues to be driven and retired by the
     * tick exactly as if nobody had ever held one. */
    *h = (kraftTransferHandle){0};
}

kraftTransferStatus kraftTransferLeadershipPoll(kraftTransferHandle *h) {
    if (!h || !h->active || h->seq == 0 || !h->state) {
        /* A handle naming no episode: never armed (a caller that
         * polled after a refused Begin instead of re-Beginning) or already
         * consumed (a doubled poll).  A counted NO-OP — it consumes
         * nothing and reports no verdict it could invent — kept on its
         * own rail so it can never be mistaken for the episode-
         * boundary rail below, which a fixture holds at zero. */
        kraftNoteTransferPollInactive();
        return KRAFT_TRANSFER_STATUS_SUPERSEDED;
    }

    kraftState *state = h->state;
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipPoll");

    kraftTransferStatus answer;

    if (state->transfer.seq == h->seq &&
        state->transfer.state != KRAFT_TRANSFER_NONE) {
        /* STILL IN FLIGHT.  Deliberately reported WITHOUT consulting
         * the deadline: an expired marker is retired by the driver and
         * by the submit gate, both level-triggered, and a probe that
         * retired it would make the unfreeze a function of the
         * poller's cadence.  See the read-only obligation in the
         * header. */
        answer = KRAFT_TRANSFER_STATUS_IN_PROGRESS;
        h->invitationSent = state->transfer.invitationSends > 0;
        h->invitationOutstanding = state->transfer.invitationSends >
                                   state->transfer.invitationDeclines;
    } else if (state->transfer.last.seq == h->seq) {
        /* OUR OWN VERDICT, stamped at the terminal before the struct
         * was recycled.  The handle is consumed; the invitation bit
         * survives the consumption. */
        answer = (kraftTransferStatus)state->transfer.last.outcome;
        const bool invited = state->transfer.last.invitationSent;
        const bool outstanding = state->transfer.last.invitationOutstanding;
        *h = (kraftTransferHandle){0};
        h->invitationSent = invited;
        h->invitationOutstanding = outstanding;
    } else {
        /* The state has moved past this episode: a LATER one was armed
         * (or the record already names a later one).  Never
         * IN_PROGRESS — that would park this caller on a successor's
         * progress and on an outcome it will never be told about. */
        kraftNoteTransferPollSuperseded();
        answer = KRAFT_TRANSFER_STATUS_SUPERSEDED;
        *h = (kraftTransferHandle){0};
        h->invitationSent = true; /* not knowable: never read as "none" */
        h->invitationOutstanding = true;
    }
    return answer;
}

/* Get current transfer status */
kraftTransferStatus kraftTransferLeadershipStatus(kraftState *state) {
    switch (state->transfer.state) {
    case KRAFT_TRANSFER_NONE:
        return KRAFT_TRANSFER_STATUS_OK;
    case KRAFT_TRANSFER_CATCHING_UP:
    case KRAFT_TRANSFER_READY:
        return KRAFT_TRANSFER_STATUS_IN_PROGRESS;
    case KRAFT_TRANSFER_TIMEOUT:
        return KRAFT_TRANSFER_STATUS_TIMEOUT;
    default:
        return KRAFT_TRANSFER_STATUS_OK;
    }
}

/* Cancel, inside an act of the state's owner.
 *
 * The in-file state machine (Begin, the driver pass, the expiry funnel,
 * the blocking predicate) calls it directly.  Everyone else reaches it
 * through one of the three exported spellings below — CancelLocked for
 * the promotion's backstop and the observed-restart reset, the deferred
 * request plus its drain for every product step-down, and
 * kraftTransferLeadershipCancel for the two test harnesses.  All are acts
 * of the state's owner. */
static void transferCancelLocked(kraftState *state) {
    if (state->transfer.state != KRAFT_TRANSFER_NONE) {
        D("Cancelling leadership transfer to node %" PRIu64,
          (uint64_t)state->transfer.targetId);

        /* CANCELLED-AT-READY is the shape that tells completion from
         * abandonment, and it is recorded as the FACT, not the
         * inference.  A cancel while READY means TimeoutNow had been
         * sent and something retired the transfer before its deadline —
         * overwhelmingly the step-down caused by the target WINNING
         * (succession), since the step-down sites all cancel.  It is
         * not proof of succession (any step-down cancels), so the
         * counter is named for what is observed.
         *
         * Read it against kraft_transfer_expired_total: expiries are
         * abandonment (the deadline passed with the gate unmet), while
         * cancels-at-READY are transfers that got as far as forcing an
         * election.  The build that read expired=0 EVERYWHERE alongside
         * 442 honored TimeoutNows had no way to see that distinction —
         * nothing was expiring because everything was being cancelled by
         * the depositions the re-send arm was manufacturing. */
        if (state->transfer.state == KRAFT_TRANSFER_READY) {
            kraftNoteTransferCancelledAtReady();
        }
        /* THE SINGLE FREEZE-ACCOUNTING SITE.  Every terminal reaches
         * this function — the at-READY cancel above, the expiry funnel
         * (which arrives with state already TIMEOUT), the step-down
         * cancels and the deferred-cancel drain — so folding the READY
         * span here books each freeze exactly once, on every path.  The
         * anchor is read first: non-zero is exactly "a freeze is open",
         * and this terminal is the one that lifts it. */
        const bool freezeLifted = state->transfer.readyEnteredMs != 0;
        transferAccountBlockedSpan(state);
        /* THE OUTCOME RECORD, stamped in the same critical section and
         * BEFORE the zeroing below, for the same reason the freeze
         * ledger is folded here: this is the one function every
         * terminal reaches, so it is the one place a verdict can be
         * written exactly once per episode.
         *
         * Without it the zeroing IS the whole terminal, and everything
         * downstream reads an idle struct — which is how seventeen
         * consecutive handoff verbs could each answer "transfer
         * submitted" while leadership never moved, with no counter,
         * log line or reply field anywhere that said otherwise. */
        transferStampLastLocked(state);
        state->transfer.state = KRAFT_TRANSFER_NONE;
        state->transfer.targetId = 0;
        state->transfer.startTime = 0;
        state->transfer.timeout = 0;
        state->transfer.targetMatchIndex = 0;
        state->transfer.lastTimeoutNowMs = 0;
        state->transfer.readyEnteredMs = 0;
        state->transfer.leaderTerm = 0;
        /* Cleared WITH the episode, and after the stamp above has read
         * it: the flag belongs to the episode that was declined, and a
         * later transfer to the same target must be judged on its own
         * evidence. */
        state->transfer.declinedByTarget = false;
        state->transfer.invitationSends = 0;
        state->transfer.invitationDeclines = 0;
        /* `seq` and `last` are DELIBERATELY not cleared: they are the
         * episode's identity and its verdict, and a reader arriving
         * after this point has nothing else to resolve against. */
        /* THE FREEZE'S END IS PUBLISHED, after the state above reads
         * NONE.  A submit refused TRANSFER_BLOCKED was refused before
         * anything was minted, and what its re-submit needs is the log
         * frontier becoming free again — the log-transaction terminal's
         * own predicate (kraftLogTxnWake.h), so the SAME edge.  Without
         * it a freeze that ends with no leadership change and no append
         * — an expiry, a structural decline, a detached target — leaves
         * a parked consumer to its own deadline.  Every submit and every
         * terminal is an act of this state's owner, so a re-attempt the
         * edge prompts runs after this act and meets no freeze.  Once
         * per lifted freeze. */
        if (freezeLifted) {
            kraftLogTxnWakePublish();
        }
    }
}

/* Cancel an ongoing leadership transfer — THE TEST HARNESS EPISODE
 * TERMINAL; its caller set is closed and contains no product path (the
 * contract is at the declaration in leadershipTransfer.h).  Product
 * step-downs raise the deferred request instead, applied by the drain. */
/* THE TARGET SAID NO — the invitation's return leg, handled, on the
 * state's owner (the frame's run).
 *
 * THREE GUARDS, AND EACH REFUSES A DIFFERENT FORGERY.  The frame is
 * honoured only when
 *
 *   (1) a transfer of OURS is armed and waiting for a campaign
 *       (`KRAFT_TRANSFER_READY`) — otherwise there is no episode this
 *       could be about;
 *   (2) the sender IS that transfer's target — a decline from any
 *       other node is about somebody else's invitation, or nobody's;
 *   (3) the frame echoes the term we invited AT — so a decline from a
 *       previous episode cannot end the current one.
 *
 * Together they make this NOT a remote deposition primitive: the most
 * a peer can do with a forged frame is end a transfer that this node
 * armed, to that peer, at that term — which is a transfer the peer was
 * already being asked to complete and could decline honestly anyway.
 * The frame additionally rides the same keyed envelope and
 * self-declared-sender check as every other kraft RPC.
 *
 * THE ONE ARM, STRUCTURAL: the target will refuse on every tick, so
 * CANCEL and let writes go at once.  Asking again cannot help, and
 * finding that out by waiting for an election timeout is the cost being
 * removed. */
void kraftTransferLeadershipDeclined(kraftState *state, uint64_t senderId,
                                     uint64_t invitationTerm,
                                     kraftTimeoutNowDeclineReason why) {
    if (!state) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipDeclined");
    const kraftTransferState ts = state->transfer.state;
    /* A VALUE COMPARE, and the ungated deref that used to sit here is
     * gone rather than fixed: the question this guard asks is "is the
     * sender the node this episode names", which is a question about
     * IDENTITY and needs no node at all.  A READY episode always names
     * a target, so the NULL test the pointer form needed disappears
     * with it. */
    if (ts != KRAFT_TRANSFER_READY ||
        (uint64_t)state->transfer.targetId != senderId ||
        (uint64_t)state->transfer.leaderTerm != invitationTerm) {
        kraftNoteTransferDeclineIgnored();
        return;
    }
    /* One copy of this episode's invitation answered.  Every decline is
     * STRUCTURAL: the one transient refusal a target had (a vote binding
     * momentarily held by another thread) has no producer now that the
     * binding is its owner's program order, so `why` names one arm. */
    (void)why;
    state->transfer.invitationDeclines++;
    state->transfer.declinedByTarget = true;
    transferCancelLocked(state);
    kraftNoteTransferDeclineStructural();
    kraftLogLine("[KRAFT-TRANSFER] target %" PRIu64
                 " declined STRUCTURALLY at term %" PRIu64
                 " — the episode is ended and writes are unfrozen now "
                 "rather than after an election timeout\n",
                 senderId, invitationTerm);
}

void kraftTransferLeadershipCancel(kraftState *state) {
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipCancel");
    kraftTransferLeadershipCancelLocked(state);
}

void kraftTransferLeadershipCancelLocked(kraftState *state) {
    state->transfer.cancelPending = false;
    transferCancelLocked(state);
}

/* Cancel, DEFERRED: raise the request and return.
 *
 * WHY DEFERRED.  A leader's own append can reach a JOINT_CONSENSUS_END's
 * COMMIT transition mid-append (the single-voter self-commit advance, or
 * the commit funnel), and for an END whose new voter set excludes this
 * node that transition's self-removal arm cancels the in-flight
 * transfer.  Applying the cancel there, in the middle of the append, is
 * a schedule change; the request is applied by
 * kraftTransferLeadershipCancelDrain at the joint END drive, on the
 * next receive pass, and on the transfer driver's next beat.  Requests
 * are idempotent and the applied cancel is idempotent. */
void kraftTransferLeadershipCancelDeferred(kraftState *state) {
    if (!state) {
        return;
    }
    state->transfer.cancelPending = true;
}

/* THE DRAIN — apply a pending deferred cancel; the contract is at the
 * declaration.  TOTAL: an act of the state's owner, it always applies a
 * pending request, and the common case is one load of a flag nothing
 * set.  It answers true: "the pending request is gone". */
bool kraftTransferLeadershipCancelDrain(kraftState *state) {
    if (!state) {
        return true;
    }
    if (!state->transfer.cancelPending) {
        return true;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipCancelDrain");

    const bool pending = state->transfer.cancelPending;
    state->transfer.cancelPending = false;
    if (pending) {
        transferCancelLocked(state);
    }
    return true;
}

/* Minimum spacing between TimeoutNow sends within one transfer.
 *
 * One election-timeout interval: the span after which the target's
 * forced election has provably concluded (won, lost, or timed out), so
 * a re-send is a RETRY of a lost message rather than a fresh
 * deposition.  Derived from live config like the transfer deadline
 * itself — never a constant — and floored at the paper's minimum so a
 * misconfigured tiny upper bound cannot re-open the storm. */
static uint64_t timeoutNowResendSpacingMs(const kraftState *state) {
    const uint32_t election_max = state->config.electionTimeoutMaxMs
                                      ? state->config.electionTimeoutMaxMs
                                      : KRAFT_ELECTION_TIMEOUT_MAX_FALLBACK_MS;
    return election_max > KRAFT_ELECTION_TIMEOUT_MIN_FALLBACK_MS
               ? (uint64_t)election_max
               : (uint64_t)KRAFT_ELECTION_TIMEOUT_MIN_FALLBACK_MS;
}

/* True when a TimeoutNow re-send is DUE for the in-flight transfer.
 * The first send of a transfer (lastTimeoutNowMs == 0) is always due —
 * entering READY must not be delayed; only RE-sends are spaced. */
static bool timeoutNowResendDue(const kraftState *state) {
    if (state->transfer.lastTimeoutNowMs == 0) {
        return true;
    }
    const uint64_t now = kraftStateNowMs(state);
    return now >= state->transfer.lastTimeoutNowMs &&
           (now - state->transfer.lastTimeoutNowMs) >=
               timeoutNowResendSpacingMs(state);
}

/* Send TimeoutNow RPC to target to trigger immediate election.
 * Stamps the send time — this is the single funnel, so every arm that
 * can emit a TimeoutNow is rate-limited by construction rather than by
 * each caller remembering to.
 *
 * THE INVITATION CARRIES ITS JUDGEMENT: this leader's last log entry,
 * as `previousIndex`/`previousTerm` (plain carried values on a
 * non-AppendEntries command), read through the helper the vote sides
 * read.  Under the freeze no mint lands, so the pair is the frontier the
 * caught-up gate judged the target at, on the gate's send, on every
 * READY re-send and on Begin's re-drive alike; the target declines when
 * its own log is behind it (rpc.c, the TimeoutNow arm). */
static void sendTimeoutNow(kraftState *state, kraftNode *target) {
    kraftRpc timeoutNow = {0};
    kraftRpcPopulate(state, &timeoutNow);
    timeoutNow.cmd = KRAFT_RPC_TIMEOUT_NOW;
    if (kraftStateReadLastLogEntry(state, &timeoutNow.previousIndex,
                                   &timeoutNow.previousTerm) != KVIDX_OK) {
        /* The judgement the invitation carries did not read: no
         * invitation goes out this act, and nothing is stamped, so the
         * next re-drive sends it. */
        D("TimeoutNow to node %p skipped: the last log entry did not read",
          (void *)target);
        return;
    }

    D("Sending TimeoutNow to node %p", (void *)target);
    state->transfer.lastTimeoutNowMs = kraftStateNowMs(state);
    /* Raised BEFORE the frame leaves: once it is on the wire it cannot
     * be recalled, so the record must never read "not sent" for an
     * invitation the target may yet act on. */
    state->transfer.invitationSends++;
    kraftRpcSendSingle(state, &timeoutNow, target);
}

/* Process leadership transfer state machine.
 *
 * ONE DECISION REGION, one act of the state's owner: every inspection
 * and mutation of state->transfer below is ordered with Begin, the
 * cancels and the submit gates by the owner's program order, so the
 * driver's view of the struct is a single consistent snapshot.  It
 * answers true. */
bool kraftTransferLeadershipProcess(kraftState *state) {
    /* DEFERRED-CANCEL BACKSTOP.  This driver visits the transfer on a
     * fixed cadence for as long as anything is armed, which makes it
     * the pass that will eventually observe a cancel raised from inside
     * another act's membership transition (see
     * kraftTransferLeadershipCancelDeferred) whether or not any other
     * pass got to it.  The joint-END drive drains its own request one
     * statement later and every inbound frame drains it; this bounds the
     * worst case for a requester that does neither, so the deferral can
     * never become a stranded transfer.  Costs one load when nothing is
     * pending.
     *
     * The drain is total (an act of the same owner). */
    (void)kraftTransferLeadershipCancelDrain(state);

    /* No transfer in progress: the steady-state heartbeat's fast path. */
    if (state->transfer.state == KRAFT_TRANSFER_NONE) {
        return true;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftTransferLeadershipProcess");

    /* Check for timeout */
    uint64_t now = kraftStateNowMs(state);
    if (now >= state->transfer.timeout) {
        D("Leadership transfer timed out after %" PRIu64 " ms",
          kraftElapsed(now, state->transfer.startTime));
        /* Through the shared expiry funnel.  This arm used to set
         * TIMEOUT and cancel WITHOUT tallying, and it is the path that
         * retires nearly every expiry — the heartbeat runs whether or
         * not anything is submitting — so kraft_transfer_expired_total
         * counted only the expiries a racing submit happened to
         * discover first. */
        retireExpiredTransfer(state);
        return true;
    }

    /* Check that we still hold the leadership stint that armed this
     * transfer.  Losing the role is the ordinary, happy reading (the
     * target won the election it was invited to start); leading under a
     * DIFFERENT leaderTerm than the one stamped at Begin means we were
     * deposed and re-elected while a marker survived, which the role
     * test alone reads as healthy. */
    if (transferStintIsStale(state)) {
        D("Leadership stint that armed this transfer is over (role=%s, "
          "armed leaderTerm=%" PRIu64 ", live leaderTerm=%" PRIu64
          ") — target likely won the election; retiring the transfer",
          kraftRoles[kraftNodeRoleRelaxed(state->self)],
          (uint64_t)state->transfer.leaderTerm,
          (uint64_t)state->self->consensus.leaderTerm);
        transferCancelLocked(state);
        return true;
    }

    /* THE TARGET, RESOLVED FROM THE ID THIS EPISODE NAMES — and ONE
     * HOLD over the resolve and every use of what it answered.  The
     * scoped form is used rather than the bare pair because the region
     * below has four exits (the READY return, both CATCHING_UP returns
     * and the totality arm), and a hold that must be released by hand
     * on four paths is a hold that eventually is not.
     *
     * IT SPANS THE UNLOCKED BROADCAST at the not-caught-up arm too.
     * That is deliberate and it costs nothing but gate occupancy: the
     * gate is a depth counter, not a lock, so nothing can queue behind
     * it, and the only consequence of holding it across a bounded send
     * is that an arena row waiting on C2 survives to the drain's next
     * pass.
     *
     * A RESOLVE THAT FINDS NOTHING IS THIS EPISODE'S TERMINAL.  It
     * replaces a NULL test on the stored pointer that could never fire
     * — the only writer of that NULL was the terminal itself, which
     * retired the episode in the same breath — so "the target
     * disappeared" was a diagnosis this driver was structurally unable
     * to make about the one event that produces it: a membership change
     * taking the target out of the configuration. */
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *target =
        kraftStateNodeByIdLocked(state, state->transfer.targetId);
    if (!target) {
        transferRetireTargetDetachedLocked(state);
        return true;
    }

    /* READY: TimeoutNow has been sent and we are waiting for the target
     * to win.  This phase had NO arm at all, so a TimeoutNow that was
     * dropped (peer reconnecting, frame lost, target already a CANDIDATE
     * — rpc.c campaigns only from FOLLOWER or PRE_CANDIDATE, and counts
     * a CANDIDATE's copy without acting on it) was never retried: the
     * transfer simply sat at READY
     * with writes frozen until the deadline expired, and the operator's
     * re-runs could not help because Begin's re-drive is the only other
     * path here.
     *
     * Re-send on each heartbeat tick.  TimeoutNow is idempotent — it
     * tells the target to start an election, and a target that already
     * did is unaffected — and this deliberately does NOT touch the
     * deadline, so the freeze stays bounded and expiry still aborts on
     * schedule. */
    if (state->transfer.state == KRAFT_TRANSFER_READY) {
        /* RATE-LIMITED.  Firing this every heartbeat — the first form of
         * this arm — did not retry a lost TimeoutNow, it manufactured a
         * new deposition per tick: 442 forced elections in 19 minutes,
         * accepted writes 723 -> 92, and zero transfers ever reaching
         * their deadline because each was cancelled by the step-down its
         * own TimeoutNow caused.  Space re-sends by one election-timeout
         * interval so a re-send happens only once the target's election
         * has provably concluded. */
        if (timeoutNowResendDue(state)) {
            D("Transfer at READY: re-sending TimeoutNow "
              "(deadline unchanged, spacing honoured)");
            sendTimeoutNow(state, target);
        }
        return true;
    }

    /* Check if transfer is in catching up state */
    if (state->transfer.state == KRAFT_TRANSFER_CATCHING_UP) {
        /* GATE SERIALIZATION: the caught-up gate and every mint are
         * acts of the state's owner, so every append that precedes this
         * pass has landed.  From READY on, every append passes a freeze
         * judge (kraftTransferIsBlocking) and is refused (retryably): the
         * mint funnel's (kraftRpcPopulateEntryAppend, which the control
         * funnel's no-ops and joint-consensus START and END also pass),
         * the custom submit's (kraftRpcLeaderSendRpcCustomV2Ex), and the
         * RAFT fall-through of kraftRpcLeaderPersistCustomV2Ex.  The
         * currentIndex read below is therefore the FINAL frontier the
         * target must match; no write can lengthen our log between the
         * gate's snapshot and the TimeoutNow-triggered election, which is
         * exactly the race that denied the target's vote and caused the
         * election storm. */
        /* Check if target has caught up to our log */
        /* ACQUIRE both: the transfer gate hands leadership away on this
         * reading, and a stale frontier hands it to a node whose log is
         * not actually caught up. */
        kraftRpcUniqueIndex currentIndex =
            kraftNodeCurrentIndexAcquire(state->self);
        kraftRpcUniqueIndex commitIndex = kraftStateCommitIndexAcquire(state);
        kraftRpcUniqueIndex targetMatch =
            target->consensus.leaderData.matchIndex;

        D("Transfer progress: target matchIndex=%" PRIu64
          ", leader currentIndex=%" PRIu64 ", commitIndex=%" PRIu64,
          targetMatch, currentIndex, commitIndex);

        /* Safety: Target must have all committed entries AND all our current
         * entries. Also, only transfer if we have a stable log (commitIndex > 0
         * OR currentIndex == 0). This prevents transferring leadership before
         * the cluster log has stabilized.
         *
         * THE TARGET RE-CHECKS THIS JUDGEMENT.  targetMatch is this record's
         * belief about the target, and the record can outlive the process
         * it describes (a restart observed after this pass); the
         * TimeoutNow carries our last log entry, the frontier judged here,
         * and a target whose own log is behind it declines instead of
         * campaigning. */
        bool targetHasAllEntries = (targetMatch >= currentIndex);
        bool targetHasAllCommitted = (targetMatch >= commitIndex);
        bool logIsStable =
            (commitIndex > 0) || (currentIndex == 0 && commitIndex == 0);

        /* Target is caught up when all conditions are met */
        if (targetHasAllEntries && targetHasAllCommitted && logIsStable) {
            D("Target caught up! Sending TimeoutNow");
            state->transfer.state = KRAFT_TRANSFER_READY;
            /* Open the freeze ledger at the instant submits start being
             * refused — the gate transition, not the TimeoutNow send,
             * because the send is re-stamped on every spaced re-drive
             * while the freeze runs continuously from here. */
            state->transfer.readyEnteredMs = kraftStateNowMs(state);

            /* Send TimeoutNow RPC to trigger immediate election */
            sendTimeoutNow(state, target);

            /* CRITICAL: Do NOT step down immediately!
             * Per Raft thesis §3.10: "The old leader steps down once it learns
             * that the target has won the election."
             *
             * Stepping down immediately creates a dangerous window where
             * another node might win an election with a stale log, violating
             * safety.
             *
             * Instead, we stay as leader but stop accepting new writes. When we
             * receive an AppendEntries from the new leader (the target), we'll
             * step down then. The transfer state KRAFT_TRANSFER_READY blocks
             * new writes via kraftTransferIsBlocking(). */

            D("Sent TimeoutNow to target - waiting for target to win election");
            D("Leadership transfer initiated - blocking new writes");
        } else {
            /* Target not caught up yet, push more AppendEntries.
             *
             * We must NOT call kraftRpcSendHeartbeat() here: that function
             * re-drives this same transfer state machine, and because the
             * target's matchIndex only advances when an AppendEntries RESPONSE
             * is processed (which happens on a later tick, not inside this call
             * stack), the "not caught up" branch would recurse without a
             * synchronous base case and overflow the stack.
             *
             * Instead, broadcast AppendEntries DIRECTLY (the same payload
             * kraftRpcSendHeartbeat would send). The target catches up across
             * real ticks: each timer tick / AppendEntries-OK reply advances its
             * matchIndex, and the transfer machine re-checks on the next
             * heartbeat tick. */
            D("Target not caught up yet, sending AppendEntries");
            kraftRpc authority = {0};
            kraftRpcPopulate(state, &authority);
            authority.cmd = KRAFT_RPC_APPEND_ENTRIES;
            /* Entry-less and unanchored, same as the periodic heartbeat
             * (the anchor stamp is retired — see rpc.c). */
            kraftRpcSendBroadcast(state, &authority);
        }
        return true;
    }

    /* TOTALITY OVER THE STATE ENUM.  NONE, READY and CATCHING_UP have
     * all returned by here, so the only value that can reach this line
     * is KRAFT_TRANSFER_TIMEOUT — which is unreachable in practice
     * because it exists only as the momentary marker the expiry funnel
     * sets between "tally the expiry" and "cancel", both of which
     * happen in one act of the owner.  It is handled anyway: an
     * impossible case left unhandled is strictly worse than an
     * impossible case that is written down.
     *
     * Retire it rather than leave it: a TIMEOUT marker observed here
     * means some path set it and did not finish, and the transfer has
     * by definition already been judged expired. */
    D("Leadership transfer observed in the transient TIMEOUT marker "
      "state outside the expiry funnel; retiring it");
    transferCancelLocked(state);
    return true;
}

/* Check if transfer is active and blocking new writes.
 *
 * FREEZE AT READY, NOT AT BEGIN — Raft §3.10's actual ordering.  The
 * thesis brings the target up to date FIRST (normal replication, writes
 * still flowing) and only THEN stops accepting client requests before
 * sending TimeoutNow.  This predicate used to return true from Begin,
 * freezing writes for the ENTIRE catch-up, which is both halves of a
 * measured failure:
 *
 *   - catch-up over a long log takes many round trips, while the
 *     transfer deadline is 2x the ELECTION timeout (1 s at defaults) —
 *     a budget sized for winning one election, not for shipping a
 *     20k-entry log.  The gate expired unmet, silently, by construction;
 *   - and for that whole failing window every client write was refused.
 *     Measured at one stall: kraft_submits_refused_transfer_blocked_total
 *     of 1 / 75 / 155 across three nodes against 133 total write
 *     attempts — the freeze WAS the throughput collapse, and the
 *     transfer it was protecting failed anyway.
 *
 * The earlier note here argued the CATCHING_UP freeze was needed
 * because "writes landing between the gate's caught-up snapshot and the
 * target's RequestVote" would lengthen our log and deny the vote.  That
 * hazard is real but is ALREADY closed by a different mechanism the
 * driver acquired since: kraftTransferLeadershipProcess evaluates the
 * caught-up gate and transitions to READY in one act of the state's
 * owner, and this predicate returns true for READY — so the instant the
 * gate is met the frontier is frozen, with no submit able to interleave
 * (every submit is the same owner's act).  Freezing from Begin as well
 * only widens the outage; it adds nothing that transition does not
 * already guarantee.
 *
 * Catch-up still converges under live writes because it is not a race
 * of equals: the catchup pump ships up to 2 MB of entries per
 * AppendEntries-OK, while the writers append single entries, so
 * targetMatch closes on currentIndex by orders of magnitude per round
 * trip.
 *
 * The deadline is enforced IN THIS PREDICATE, not only in the
 * heartbeat-path driver: every minter's freeze judge calls here (the
 * submit door, the mint funnel, the custom submit and the RAFT
 * fall-through of the custom persist), in the owner's act as the
 * driver's gate evaluation is, so an expired marker is lazily retired
 * at the first mint that meets it and the freeze is bounded by the
 * transfer deadline on every path — including configurations or
 * schedules where the driver never runs again. */
bool kraftTransferIsBlocking(kraftState *state) {
    if (state->transfer.state == KRAFT_TRANSFER_NONE) {
        return false;
    }
    if (kraftStateNowMs(state) >= state->transfer.timeout) {
        D("Leadership transfer deadline passed at submit gate; "
          "retiring the stalled transfer and unblocking writes");
        /* Through the shared funnel.  Open-coded, this arm called
         * kraftNoteTransferExpired and then Cancel with the state still
         * READY — so Cancel ALSO tallied cancelled-at-READY and a single
         * expiry double-booked as both terminals, corrupting the very
         * abandonment-vs-deposition comparison the two counters exist
         * to support.  The funnel moves to TIMEOUT first, so the two
         * terminals stay disjoint. */
        retireExpiredTransfer(state);
        return false;
    }
    /* STINT ENFORCEMENT AT THE GATE, not only in the driver.  The
     * driver runs on the LEADER's heartbeat path, so a marker that
     * outlived its stint is exactly a marker the driver has stopped
     * visiting — checking there alone would leave the freeze in place
     * for precisely the case the check exists to catch.  Retiring it
     * here bounds the freeze to the stint on every path, the same way
     * the deadline check above bounds it in time.
     *
     * Cancel, not expire: this transfer did not run out of clock, it
     * lost its owner. */
    if (transferStintIsStale(state)) {
        D("Leadership transfer outlived the stint that armed it; "
          "retiring at the submit gate and unblocking writes");
        transferCancelLocked(state);
        return false;
    }
    /* CATCHING_UP does not freeze: the target is still being fed, and
     * the entries the writers add are exactly what the catchup pump
     * ships onward.  READY (and any post-READY state) does freeze — it
     * is entered by the owner's driver at the moment the gate is met,
     * which is the window §3.10 asks to be quiet. */
    if (state->transfer.state == KRAFT_TRANSFER_CATCHING_UP) {
        return false;
    }
    return true;
}
