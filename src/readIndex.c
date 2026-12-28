#include "readIndex.h"
#include "rpc.h"
#include "rpcLeader.h" /* F(term) gate's §5.4.2 no-op re-append */
#include <stdatomic.h>

/* Free a pending read request, including its per-read arm baseline
 * array.  Centralised so every removal site (Free / Begin-failure /
 * Process-timeout / Complete) releases the heap array and can never
 * leak it or double-free. */
static void readIndexRequestFree_(kraftReadIndexRequest *req) {
    zfree(req);
}

/* ReadIndex Protocol Implementation (Raft thesis §6.4)
 *
 * Background:
 * ===========
 * In basic Raft, even reads must go through the log to ensure linearizability.
 * This is slow and wasteful - reads don't modify state, so why write to disk?
 *
 * ReadIndex solves this with a clever optimization:
 * 1. When leader receives read request, it records current commitIndex
 * 2. Leader sends AppendEntries heartbeat to confirm it's still leader
 * 3. Once majority responds, we KNOW:
 *    - We're still the leader (no newer term exists)
 *    - No committed entries are missing (commitIndex is accurate)
 * 4. Execute read against state machine at that commitIndex
 *
 * Result: Linearizable reads without log writes = 100x throughput improvement!
 *
 * Safety Guarantee:
 * =================
 * The read is linearizable because:
 * - If we get majority confirmation, we're definitely still leader
 * - If another node became leader, they'd have term > ours
 * - That node would reject our AppendEntries, we'd step down
 * - So if majority confirms, no other leader exists
 * - Therefore, executing read at commitIndex is safe
 */

/* The confirmation window — KRAFT_READINDEX_TIMEOUT_MS and
 * KRAFT_READINDEX_TIMEOUT(state) — is declared in readIndex.h, which is
 * the one place it is written: the sweep below, the forward window
 * derived from it, and the self-test that drives a round inside it all
 * read that single definition. */

/* FORWARDED reads run a window strictly BELOW the full timeout.  The
 * remote requester arms its own await against the SAME timeoutMs, and
 * its clock starts at arm time — before the forward's network hop —
 * while ours starts at receive.  With equal windows, a timeout reply
 * from here mathematically cannot arrive before the requester's own
 * deadline expires: it always lands as an unmatchable late reply
 * (registry miss), so the requester learns nothing and burns its full
 * window.  Nesting the service window at two thirds leaves one third of
 * the requester's window for both network hops, turning the timeout into
 * an actionable in-time failure reply.  Same budget-nesting rule the
 * embedder's write-path leader bounce codifies.
 *
 * DERIVED FROM THE ONE CONFIGURED WINDOW, AT EVERY WIDTH.  The service
 * window is that share of KRAFT_READINDEX_TIMEOUT(state) and nothing
 * else: no floor.  A floor above the share would serve a forward past
 * the point where its reply can still reach the requester in time —
 * the unmatchable late reply this nesting exists to prevent — and it
 * buys no confirmation round, because the requester's own await expires
 * at its own window whatever this side serves.  A window too narrow for
 * a round is the configuration's statement, answered in time. */
#define KRAFT_READINDEX_FORWARD_SHARE_NUM 2
#define KRAFT_READINDEX_FORWARD_SHARE_DEN 3
#define KRAFT_READINDEX_FORWARD_TIMEOUT(state)                                 \
    ((KRAFT_READINDEX_TIMEOUT(state) * KRAFT_READINDEX_FORWARD_SHARE_NUM) /    \
     KRAFT_READINDEX_FORWARD_SHARE_DEN)

/* Initialize ReadIndex tracking for a kraftState */
void kraftReadIndexInit(kraftState *state) {
    state->readIndex.pendingReads = vecPtrNewGrowable(32, NULL);
    state->readIndex.forwardedReads = vecPtrNewGrowable(8, NULL);
    state->readIndex.currentRound = 0;
    state->readIndex.lastConfirmedRound = 0;
    /* The mint pre-increments under the lock, so the first round issued
     * is 1 and 0 stays the reserved "no round" value for this state's
     * whole life. */
    state->readIndex.roundSeq = 0;
    /* 0 => use the compile-time default; the embedder may widen it post-init.
     */
    state->readIndex.timeoutMs = 0;

    if (!state->readIndex.pendingReads || !state->readIndex.forwardedReads) {
        D("CRITICAL: Failed to allocate ReadIndex pending reads vector");
        assert(NULL && "Failed to allocate ReadIndex pending reads vector");
    }

    D("ReadIndex initialized");
}

/* Cleanup ReadIndex tracking */
void kraftReadIndexFree(kraftState *state) {
    if (state->readIndex.pendingReads) {
        /* Free all pending requests */
        uint32_t count = vecPtrCount(state->readIndex.pendingReads);
        for (uint32_t i = 0; i < count; i++) {
            void *req = NULL;
            vecError err = vecPtrGet(state->readIndex.pendingReads, i, &req);
            if (err == VEC_OK && req) {
                readIndexRequestFree_((kraftReadIndexRequest *)req);
            }
        }
        vecPtrFree(state->readIndex.pendingReads);
        state->readIndex.pendingReads = NULL;
    }
    if (state->readIndex.forwardedReads) {
        uint32_t fcount = vecPtrCount(state->readIndex.forwardedReads);
        for (uint32_t i = 0; i < fcount; i++) {
            void *fwd = NULL;
            vecError err = vecPtrGet(state->readIndex.forwardedReads, i, &fwd);
            if (err == VEC_OK && fwd) {
                zfree(fwd);
            }
        }
        vecPtrFree(state->readIndex.forwardedReads);
        state->readIndex.forwardedReads = NULL;
    }
}

/* THIS READ'S ARM STAMP IS OWED, NOT TAKEN.
 *
 * A peer counts toward a read's confirmation only once its
 * lastEchoedSendStamp EXCEEDS the read's baseline — i.e. it has
 * PROCESSED (accepted, current-term) an AppendEntries the leader
 * stamped strictly after the arm.  Send-identity semantics make the
 * comparison drift-free: sends that die unprocessed (peer restart /
 * pause / partition) simply never echo, and the first processed
 * post-arm heartbeat confirms — unlike the retired cumulative
 * ack-vs-send-count pigeonhole, where every lost send permanently
 * widened the gap acks had to close and reads starved while
 * replication stayed healthy.
 *
 * WHY THE ARMING THREAD MUST NOT READ THE SEQUENCE.  The baseline and
 * the sends it is compared against have to be totally ordered, and
 * only ONE THREAD can order them.  An arming worker reading S while
 * frames stamped S+1 were already on the wire FROM BEFORE THE ARM
 * confirms the round on evidence about a pre-arm send — clause (d) of
 * INV-READINDEX-ROUND violated exactly, and clause (b) with it, since
 * the existential's lower bound was read at the wrong instant.  So the
 * round is published UNSTAMPED and the state's owner stamps it in the
 * same act as the broadcast that follows
 * (kraftReadIndexArmPendingStamps). */
static void kraftReadIndexArmSendSnapshot(kraftState *state,
                                          kraftReadIndexRequest *req) {
    (void)state;
    req->armStamp = 0;
    req->armPending = true;
}

/* THE OWNER'S HALF OF THE ARM.  Runs on the state's owner, immediately
 * before a broadcast, in that broadcast's own act: the owner's confirming
 * broadcast (kraftReadIndexConfirmArmed) or a heartbeat
 * (kraftRpcSendHeartbeat).
 *
 * THE PROOF, stated where it is discharged.  Every increment
 * of `sendStampSeq` happens inside a send on THIS thread, and this
 * read happens on THIS thread too, so one thread's program order
 * totally orders them: every send that carries a stamp <= S was issued
 * before this call returned, and every send issued after it carries a
 * stamp > S.  A peer's echo is written only from an accepted
 * current-term AE-OK, and it echoes the stamp of the frame it
 * processed.  Therefore `echo > armStamp` implies the peer processed a
 * frame this leader sent AFTER the round armed — the round's own
 * evidence, which is clause (d); and the instant of that processing is
 * a valid lower bound for clause (b)'s existential.  Neither statement
 * was available while the read and the increments lived on different
 * threads, at any memory order.
 *
 * Every round still unstamped is stamped at the SAME value, which is
 * right: they are all about to be confirmed by the same broadcast, and
 * a round armed after this pass keeps its own later baseline.
 *
 * THE UNSTAMPED ROUNDS ARE THE POOL'S TAIL: rounds are pushed in arm
 * order, every pass stamps all of them at once, and a removal never
 * reorders the pool, so the walk runs back from the tail and stops at
 * the first round already stamped. */
uint32_t kraftReadIndexArmPendingStamps(kraftState *state) {
    if (!state) {
        return 0;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexArmPendingStamps");
    const uint64_t stamp = state->readIndex.sendStampSeq;
    uint32_t stamped = 0;
    for (uint32_t i = vecPtrCount(state->readIndex.pendingReads); i > 0; i--) {
        kraftReadIndexRequest *req = NULL;
        if (vecPtrGet(state->readIndex.pendingReads, i - 1, (void **)&req) !=
                VEC_OK ||
            !req) {
            continue;
        }
        if (!req->armPending) {
            break;
        }
        req->armStamp = stamp;
        req->armPending = false;
        stamped++;
    }
    return stamped;
}

/* THE OWNER'S CONFIRMING BROADCAST — contract in readIndex.h.
 *
 * OWED: the newest round is unstamped (the unstamped rounds are the
 * pool's tail).  IN FLIGHT: the newest STAMPED round is not confirmed —
 * the last confirming broadcast has not drawn its majority — so the
 * rounds armed since wait for its answer (the AppendEntries OK that
 * completes it makes the next confirming broadcast in its own act,
 * processAppendEntriesOk), or for the next heartbeat, which stamps them
 * itself.  One broadcast in flight is what bounds the broadcasts by
 * confirmation round trips rather than by reads.
 *
 * THE PROOF is the stamp's (kraftReadIndexArmPendingStamps): the stamp
 * and the broadcast are one act on this thread, after every arm they
 * stamp, so an echo above the stamp names a send made after each of
 * those arms.  Which act stamps a round changes WHEN it confirms, never
 * WHAT confirms it. */
bool kraftReadIndexConfirmArmed(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexConfirmArmed");
    if (!IS_LEADER(state->self)) {
        return false;
    }
    bool owed = false;
    bool inFlight = false;
    for (uint32_t i = vecPtrCount(state->readIndex.pendingReads); i > 0; i--) {
        kraftReadIndexRequest *req = NULL;
        if (vecPtrGet(state->readIndex.pendingReads, i - 1, (void **)&req) !=
                VEC_OK ||
            !req) {
            continue;
        }
        if (req->armPending) {
            owed = true;
            continue;
        }
        inFlight = !req->confirmed;
        break;
    }
    if (!owed || inFlight || kraftReadIndexArmPendingStamps(state) == 0) {
        return false;
    }
    kraftRpc confirm = {0};
    kraftRpcPopulate(state, &confirm);
    confirm.cmd = KRAFT_RPC_APPEND_ENTRIES;
    kraftRpcSendBroadcast(state, &confirm);
    kraftNoteReadIndexRoundConfirmInline();
    /* A sole voter's majority is its own membership: its rounds confirm
     * here, with no reply to wait for. */
    kraftReadIndexProcess(state);
    return true;
}

/* Begin a new read round (leader only) — see readIndex.h for the
 * contract, the `nonblocking` try-lock policy and the round-handle
 * form.  On any non-OK status *out is left zeroed, so a caller that
 * ignores the status still holds "no round" rather than a number that
 * looks like an index.
 */
kraftReadIndexStatus kraftReadIndexBeginRound(kraftState *state,
                                              bool nonblocking,
                                              kraftReadIndexRound *out) {
    if (out) {
        *out = (kraftReadIndexRound){0};
    }
    if (!state || !state->self) {
        return KRAFT_READINDEX_INVALID_REQUEST;
    }
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): a round's arm. */
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexBeginRound");

    /* Verify we're the leader (read outside the lock — leadership
     * role is owned by the same thread that mutates it, and a stale
     * read just causes a benign retry).  Same shape as Process. */
    if (!IS_LEADER(state->self)) {
        D("ReadIndex failed: not the leader (role=%s)",
          kraftRoles[kraftNodeRoleRelaxed(state->self)]);
        return KRAFT_READINDEX_NOT_LEADER;
    }

    /* Check if ReadIndex is enabled */
    if (!state->config.enableReadIndex) {
        D("ReadIndex disabled in config");
        return KRAFT_READINDEX_INVALID_REQUEST;
    }

    /* F(term) GATE (Raft §6.4's current-term-commit clause): the
     * confirmation round below proves no NEWER leader exists — it can
     * never prove this leader's commitIndex covers the previous
     * leader's commits.  Until an entry of the CURRENT term commits,
     * commitIndex is not a sound read frontier; defer.  Satisfied ⇔
     * termCommitTerm == currentTerm (latched in the commit funnel;
     * stamped vacuously at promote when the winner's log is empty). */
    if (atomic_load_explicit(&state->termCommitTerm, memory_order_acquire) !=
        kraftNodeTermRelaxed(state->self)) {
        /* LIVENESS BACKSTOP: the promote-time §5.4.2 no-op can fail
         * encode/broadcast (a logged warning, nothing retries it) —
         * without a re-append an idle leader would defer forever.
         * Idempotent: append only while the log tail is NOT already a
         * current-term entry, so repeated deferred Begins nudge at
         * most one no-op per term (a rare racing double-append is a
         * harmless extra no-op). */
        kraftRpcUniqueIndex tailIdx = 0;
        kraftTerm tailTerm = 0;
        /* NON-BLOCKING policy: decline to queue behind a committed-entry
         * reader off the owner that holds this lock (kraftCommitAwait's
         * identity reads).  Nothing has been allocated or registered at
         * this point, so returning is free and the caller re-attempts. */
        if (nonblocking) {
            /* Three facts, not two: a HELD lock is the caller's
             * deadline (re-attempt), an UNUSABLE one is this state's
             * construction (no re-attempt can find it free). */
            const kraftLogReadLockTryResult taken =
                kraftLogReadLockTry(state, NULL);
            if (taken == KRAFT_LOG_READ_LOCK_INVALID) {
                return KRAFT_READINDEX_INVALID_REQUEST;
            }
            if (taken != KRAFT_LOG_READ_LOCK_TAKEN) {
                D("ReadIndex would block: logReadLock held");
                return KRAFT_READINDEX_WOULD_BLOCK;
            }
        } else {
            pthread_mutex_lock(&state->logReadLock);
        }
        /* The tail's term, READ: an empty body is term 0, a failed read
         * names none and skips the re-drive below (the deferral stands,
         * and the next Begin reads again). */
        bool tailTermRead = true;
        const kvidxError tailMax =
            kvidxReadMaxKey(KRAFT_ENTRIES(state), &tailIdx);
        if (tailMax == KVIDX_OK && tailIdx > 0) {
            const uint8_t *tDummy;
            size_t tDummyLen;
            uint64_t tDummyCmd;
            tailTermRead =
                kvidxRead(KRAFT_ENTRIES(state), tailIdx, &tailTerm, &tDummyCmd,
                          &tDummy, &tDummyLen) == KVIDX_OK;
        } else if (tailMax != KVIDX_ERROR_NOT_FOUND) {
            tailTermRead = false;
        }
        pthread_mutex_unlock(&state->logReadLock);
        /* Through the one own-term no-op re-drive, an act of the state's
         * owner like every mint: this no-op is the ONLY thing that clears
         * the no-current-term-commit deferral returned below.  Idempotent
         * (its tail-term test), every later Begin re-attempts it, and like
         * every re-drive it waits out a leadership transfer's frozen
         * frontier rather than lengthen it.  Its outcome is read by the
         * next Begin's own deferral test, not here. */
        if (tailTermRead) {
            (void)kraftRpcLeaderRedriveOwnTermNoop(
                state, kraftNodeTermRelaxed(state->self), tailTerm);
        }
        D("ReadIndex deferred: no current-term commit yet "
          "(term=%" PRIu64 " tailTerm=%" PRIu64 ")",
          kraftNodeTermRelaxed(state->self), tailTerm);
        return KRAFT_READINDEX_NO_TERM_COMMIT;
    }

    /* Record current commitIndex as the readIndex for this request.
     * This is the index at which we'll execute the read once confirmed. */
    /* ACQUIRE: this is the READ FRONTIER a linearizable read is served
     * at, so it must carry the apply loop's release edge. */
    kraftRpcUniqueIndex currentCommitIndex =
        kraftStateCommitIndexAcquire(state);

    /* Create new read request */
    kraftReadIndexRequest *req = zcalloc(1, sizeof(*req));
    if (!req) {
        D("CRITICAL: Failed to allocate ReadIndex request");
        return KRAFT_READINDEX_INVALID_REQUEST;
    }

    req->readIndex = currentCommitIndex;
    req->armTerm = kraftNodeTermRelaxed(state->self);
    req->requestTime = kraftStateNowMs(state);
    req->confirmationRound = 0; /* Will be set when confirmed */
    req->confirmed = false;

    /* Arm THIS read's per-peer freshness baseline BEFORE it is published to
     * the pending set and BEFORE any broadcast stamps it, so a peer confirms
     * this read only by acking an AppendEntries sent after its stamp.
     * Capturing before the push keeps req thread-local here — no data race
     * with a concurrent Process that walks the pending set under lock. */
    kraftReadIndexArmSendSnapshot(state, req);

    /* MINT AND PUBLISH IN ONE ACQUISITION — concurrent Process /
     * CompleteRound / IsReadyRound / RetireAllRounds from other threads
     * take this same lock.  The id is stamped INSIDE the critical
     * section that pushes the request, so there is no window in which
     * a request is visible to a lookup without its identity, and no
     * two live requests can ever carry the same id. */
    req->roundId = ++state->readIndex.roundSeq;
    vecError err = vecPtrPush(state->readIndex.pendingReads, req);
    if (err != VEC_OK) {
        D("CRITICAL: Failed to add ReadIndex request: error=%d", err);
        readIndexRequestFree_(req);
        return KRAFT_READINDEX_INVALID_REQUEST;
    }

    D("ReadIndex round created: round=%" PRIu64 " readIndex=%" PRIu64
      " armTerm=%" PRIu64 ", pending=%u",
      req->roundId, (uint64_t)currentCommitIndex, (uint64_t)req->armTerm,
      vecPtrCount(state->readIndex.pendingReads));

    /* The arm generation; Process records it as lastConfirmedRound. */
    state->readIndex.currentRound++;
    if (out) {
        out->roundId = req->roundId;
        out->readIndex = req->readIndex;
        out->armTerm = req->armTerm;
    }
    /* THE ROUND IS PUBLISHED UNSTAMPED, AND NOTHING IS SENT HERE.  Its
     * baseline and its confirming broadcast are the owner's next
     * kraftReadIndexConfirmArmed, or the next heartbeat, which stamps
     * every round armed before it: rounds armed between two confirming
     * broadcasts share ONE stamp and ONE broadcast, so broadcasts,
     * replies and follower frames are bounded by confirmation round
     * trips, never by reads, and no read evaluates check-quorum.  A sole
     * voter's rounds confirm inside that call or inside the beat that
     * stamped them (its majority is its own membership).  The arm
     * remains a NON-WAIT: the consumer's poll is what waits. */
    return KRAFT_READINDEX_OK;
}

/* THE ONE exact-id locator (defined with the readiness gate below, which
 * is its hottest caller).  Forward-declared here because the hold's
 * read-only probe answers for a single round and must go through the
 * same lookup — a second walk would be a second matching rule. */
static kraftReadIndexRequest *readIndexFindRoundLocked(kraftState *state,
                                                       uint64_t roundId);

/* THE CONFIRMATION HOLD's predicate — contract in readIndex.h.  An act
 * of the state's owner.
 *
 * NEW rounds only.  A round that armed BEFORE the hold did has been
 * accumulating its evidence unheld the whole time, and withholding a
 * verdict it may already have earned would make the hold retroactive —
 * which is a different instrument (withdrawing a certificate) and not
 * one any schedule here wants.  `requestTime` is the arm instant in the
 * same clock the hold's window is expressed in, so the comparison is
 * exact rather than approximated from a sequence number. */
static bool readIndexConfirmHeldLocked_(const kraftState *state,
                                        const kraftReadIndexRequest *req,
                                        uint64_t nowMs) {
    if (state->readIndex.confirmHoldUntilMs == 0) {
        return false; /* unarmed — the production state */
    }
    if (nowMs >= state->readIndex.confirmHoldUntilMs) {
        return false; /* expired; the pass below clears the fields */
    }
    return req->requestTime >= state->readIndex.confirmHoldFromMs;
}

void kraftReadIndexConfirmHoldSet(kraftState *state, bool armed,
                                  uint64_t fromMs, uint64_t budgetMs) {
    if (!state) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexConfirmHoldSet");
    if (armed) {
        /* THE WINDOW BEGINS AT THE CALLER'S INSTANT, not at this call:
         * the caller's verdict is when the hold came into force, and a
         * round armed between that verdict and this application is a
         * round armed under the hold. */
        state->readIndex.confirmHoldFromMs = fromMs;
        /* THE EXPIRY IS MANDATORY: a zero budget is a release, never a
         * hold with no end.  The caller owns the clamp to its own
         * operator-visible ceiling; this only refuses the unbounded
         * form. */
        state->readIndex.confirmHoldUntilMs = budgetMs ? fromMs + budgetMs : 0;
    } else {
        state->readIndex.confirmHoldFromMs = 0;
        state->readIndex.confirmHoldUntilMs = 0;
    }
}

bool kraftReadIndexRoundConfirmHeld(kraftState *state, uint64_t roundId) {
    if (!state || roundId == 0) {
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexRoundConfirmHeld");
    const kraftReadIndexRequest *req = readIndexFindRoundLocked(state, roundId);
    const bool held =
        req && readIndexConfirmHeldLocked_(state, req, kraftStateNowMs(state));
    return held;
}

/* Process pending ReadIndex requests (called after AppendEntries responses)
 *
 * This should be called after receiving AppendEntries responses to check
 * if we've achieved quorum confirmation for any pending reads.
 */
void kraftReadIndexProcess(kraftState *state) {
    /* Only leader can confirm reads */
    if (!IS_LEADER(state->self)) {
        return;
    }

    /* Confirm each pending read against ITS OWN arm stamp (Raft
     * thesis §6.4 ReadIndex, send-identity form).
     *
     * A read is linearizable only if a MAJORITY still recognises this
     * leader at THIS term at a point AT OR AFTER that read was armed —
     * proving no newer leader has committed entries this leader has
     * not seen.  Established per peer via send IDENTITY:
     *
     *   req->armStamp — the state's monotone AE send-stamp sequence
     *     read on the owner after THIS read armed, immediately before
     *     the broadcast that stamps it (a confirming broadcast or a
     *     heartbeat), so that broadcast's stamps already exceed it.
     *   lastEchoedSendStamp — the highest send stamp peer p has
     *     ECHOED in an accepted current-term AE-OK (the reply copies
     *     the request's timestamp; see processAppendEntriesOk).
     *
     * Peer p counts toward this read iff
     * lastEchoedSendStamp > armStamp.  Soundness: stamps are strictly
     * monotone per state, so an echo above armStamp can only come
     * from an AppendEntries STAMPED (hence sent) after the arm, and
     * only an accepted current-term AE-OK records an echo — the peer
     * recognised this leader at a post-arm instant.  A partitioned /
     * superseded leader's post-arm sends are never processed, so no
     * echo exceeds the stamp and the read expires into the consumer's
     * bounded refusal.  Liveness: identity semantics are drift-free —
     * sends that die unprocessed (peer restart / pause / partition)
     * never echo and are simply irrelevant; the FIRST processed
     * post-arm heartbeat confirms.  The retired cumulative
     * ack-count-vs-send-count comparison was safe but starved after
     * any loss window: every lost send permanently widened the gap
     * the ack count had to close, so confirms took gap-many extra
     * heartbeat rounds and out-lived every read window while
     * replication itself stayed healthy. */

    /* ONE clock reading for the whole pass: the hold's window, the
     * per-round hold predicate and the timeout sweep below all judge
     * against the same instant, so a round cannot be held by one test
     * and swept by another inside a single pass. */
    const uint64_t nowMs = kraftStateNowMs(state);

    /* THE HOLD'S MANDATORY EXPIRY, evaluated ONCE per pass so every
     * round sees the same end of the window rather than each timing its
     * own — the same discipline the accept+parse park's expiry keeps.
     * Cleared before the emptiness early-out: an expired hold must not
     * outlive the pool being empty. */
    if (state->readIndex.confirmHoldUntilMs != 0 &&
        nowMs >= state->readIndex.confirmHoldUntilMs) {
        state->readIndex.confirmHoldFromMs = 0;
        state->readIndex.confirmHoldUntilMs = 0;
    }

    /* No reads to process.  Tested INSIDE the lock: kraft.h's
     * kraftReadIndex.lock contract states every public op holds the
     * lock for the duration of any pendingReads access, and an
     * unlocked count read against a concurrent push under the lock is
     * exactly the access the contract forbids. */
    if (vecPtrCount(state->readIndex.pendingReads) == 0) {
        return;
    }

    /* THE quorum sets for the current configuration phase: both
     * majorities inside a joint window, C_new alone once the round's END
     * is appended, the baseline otherwise (rpc.h).  A confirmation must
     * hold in every set the phase names — reading the vecs directly here
     * would confirm against C_old for a configuration the log already
     * replaced. */
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    kraftQuorumViewRun runs[2];
    const uint32_t runCount = kraftQuorumViewSets(hold.view, runs);

    uint32_t confirmedCount = 0;
    const uint32_t pendingCount = vecPtrCount(state->readIndex.pendingReads);
    for (uint32_t r = 0; r < pendingCount; r++) {
        kraftReadIndexRequest *req = NULL;
        if (vecPtrGet(state->readIndex.pendingReads, r, (void **)&req) !=
                VEC_OK ||
            !req || req->confirmed) {
            continue;
        }

        /* Count peers (per config set) whose echoed send stamp has
         * overtaken THIS read's arm stamp.  A peer that joined after
         * the arm confirms naturally once it processes any post-arm
         * AE — its first echo already exceeds the stamp — and can
         * never spuriously confirm from pre-arm traffic (stamps are
         * monotone; pre-arm sends carry stamps <= armStamp). */
        bool everySetConfirms = true;
        for (uint32_t s = 0; s < runCount; s++) {
            uint32_t upToDate = 0;
            const uint32_t n = runs[s].count;
            if (n == 0) {
                /* No published view: nothing can confirm. */
                everySetConfirms = false;
                break;
            }
            for (uint32_t i = 0; i < n; i++) {
                const kraftMembershipMember *row = &runs[s].rows[i];
                if (row->isSelf) {
                    continue;
                }
                const kraftNode *node = kraftMembershipRowNode(&hold, row);
                if (!node) {
                    continue;
                }
                /* AN UNSTAMPED ROUND COUNTS NOTHING.  Its baseline
                 * is still owed to the state's owner, so there is
                 * no instant for an echo to be fresher THAN, and
                 * admitting one would be admitting evidence about an
                 * unknown arm.  The conservative direction is the safe
                 * one, and it costs nothing where no send is involved:
                 * a sole voter's majority is its own membership, which
                 * this peer walk never reaches. */
                if (!req->armPending &&
                    node->consensus.leaderData.lastEchoedSendStamp >
                        req->armStamp) {
                    upToDate++;
                }
            }
            if (!((upToDate + 1) > (n / 2))) {
                everySetConfirms = false;
                break;
            }
        }

        if (everySetConfirms) {
            /* THE CONFIRMATION HOLD (readIndex.h).  The quorum evidence
             * above was gathered and is not discarded; only the verdict
             * is withheld, and only for rounds that armed at or after
             * the hold.  Nothing parks here — the pass simply declines
             * to mark this round and moves on, so no kraft thread is
             * ever blocked by the instrument. */
            if (readIndexConfirmHeldLocked_(state, req, nowMs)) {
                continue;
            }
            req->confirmed = true;
            /* THE ROUND'S OWN ID, not the state's live generation.  A
             * generation number attributes one round's confirmation to
             * whatever happened to be current when it landed, which is
             * meaningless the moment more than one round is in flight. */
            req->confirmationRound = req->roundId;
            /* PER ROUND.  This used to advance once per Process pass
             * that confirmed anything, so a pass confirming five
             * rounds counted one — the number could not be used as a
             * denominator against the expiry count it sits beside. */
            state->readIndex.roundsConfirmedFresh++;
            kraftNoteReadIndexRoundConfirmedFresh();
            confirmedCount++;
        }
    }

    if (confirmedCount > 0) {
        state->readIndex.lastConfirmedRound = state->readIndex.currentRound;
        D("Confirmed %u ReadIndex requests", confirmedCount);
    }

    /* Clean up timed out requests, against the pass's own clock reading
     * (above) so the hold test and the expiry test cannot disagree
     * about "now" inside one pass. */
    const uint64_t now = nowMs;
    uint32_t removeCount = 0;

    for (int32_t i = (int32_t)vecPtrCount(state->readIndex.pendingReads) - 1;
         i >= 0; i--) {
        kraftReadIndexRequest *req = NULL;
        vecError err = vecPtrGet(state->readIndex.pendingReads, (uint32_t)i,
                                 (void **)&req);
        if (err != VEC_OK || !req) {
            continue;
        }

        /* Remove if timed out */
        if (kraftElapsed(now, req->requestTime) >
            KRAFT_READINDEX_TIMEOUT(state)) {
            D("ReadIndex round timed out: round=%" PRIu64 " readIndex=%" PRIu64
              ", age=%" PRIu64 "ms",
              req->roundId, (uint64_t)req->readIndex,
              kraftElapsed(now, req->requestTime));
            /* An unconfirmed read reaching the timeout is the
             * partitioned/superseded-leader path: it never gathered a
             * post-arm majority and is now correctly declined (the consumer
             * turns this into a retryable refusal).
             *
             * The number is a trustworthy denominator only because a
             * round now leaves this pool through exactly one of {its
             * OWN release, this sweep, the role-transition
             * retirement} — never through a PEER round's release. */
            if (!req->confirmed) {
                state->readIndex.roundsExpiredUnconfirmed++;
                kraftNoteReadIndexRoundExpiredUnconfirmed();
            }
            readIndexRequestFree_(req);
            void *removed = NULL;
            vecPtrRemove(state->readIndex.pendingReads, (uint32_t)i, &removed);
            removeCount++;
        }
    }

    if (removeCount > 0) {
        D("Removed %u timed out ReadIndex requests", removeCount);
    }
    /* Wake edge AFTER unlock: an embedder waiter parked on "readIndex
     * not yet confirmed" re-checks level-triggered; firing outside the
     * lock keeps the DAG acyclic against the embedder's own waiter
     * locks (contract mirrors notify_materialized in kraft.h). */
    if (confirmedCount > 0 && state->internals.data.notify_read_confirmed) {
        state->internals.data.notify_read_confirmed(state);
    }
}

/* THE ROUNDS ARE ONE ORDERED SEQUENCE.  A round is pushed by the Begin
 * that mints its id, on the state's owner, so the pool is in ascending
 * roundId order; its readIndex is the commit index that Begin read,
 * which never decreases inside the one leadership stint every pooled
 * round belongs to (kraftReadIndexRetireAllRounds empties the pool at
 * every departure); and a removal shifts, never swaps (vecPtrRemove).
 * Both keys are non-decreasing along the pool, so a lookup by either is
 * a binary search for the first position whose key is at or above
 * `key`, never a walk of every pending round.  Every pushed request is a
 * live allocation (Begin pushes only after its zcalloc succeeded). */
static uint32_t readIndexLowerBoundLocked_(const kraftState *state,
                                           const bool byReadIndex,
                                           const uint64_t key) {
    uint32_t lo = 0;
    uint32_t hi = vecPtrCount(state->readIndex.pendingReads);
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        kraftReadIndexRequest *req = NULL;
        (void)vecPtrGet(state->readIndex.pendingReads, mid, (void **)&req);
        const uint64_t at =
            byReadIndex ? (uint64_t)req->readIndex : req->roundId;
        if (at < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* Locate the UNIQUE pending request bearing `roundId`, on the state's
 * owner.  NULL when the round has no slot — swept, retired, or never
 * armed.  Ids are minted monotone by the same owner and never reused,
 * so "unique" is a construction property, not a search assumption. */
static kraftReadIndexRequest *readIndexFindRoundLocked(kraftState *state,
                                                       uint64_t roundId) {
    if (roundId == 0) {
        return NULL;
    }
    const uint32_t pos = readIndexLowerBoundLocked_(state, false, roundId);
    kraftReadIndexRequest *req = NULL;
    if (vecPtrGet(state->readIndex.pendingReads, pos, (void **)&req) !=
            VEC_OK ||
        !req || req->roundId != roundId) {
        return NULL;
    }
    return req;
}

/* Is THIS round safe to execute?  See readIndex.h for the contract. */
bool kraftReadIndexIsReadyRound(kraftState *state, uint64_t roundId) {
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexIsReadyRound");
    /* Not leader? Can't execute reads. */
    if (!IS_LEADER(state->self)) {
        return false;
    }
    if (roundId == 0) {
        return false;
    }

    /* Hot path — see kraft.h:kraftReadIndex.lock docblock re: future
     * lock-free upgrade if mutex contention proves a throughput
     * bottleneck. */
    const kraftReadIndexRequest *req = readIndexFindRoundLocked(state, roundId);
    bool ready = false;
    bool miss = false;
    bool certificateReused = false;
    if (!req) {
        miss = true;
    } else {
        /* CONFIRMED is sufficient: the confirmation's proof (a
         * majority recognised this leader at a post-arm instant)
         * does not expire with the round's age — the CALLER's own
         * bounded deadline governs how long it is willing to wait,
         * and the Process cleanup governs slot lifetime.  The old
         * `confirmed && !timedOut` refused reads whose confirm
         * landed late-but-before-poll (see the forward drain's
         * matching fix). */
        ready = req->confirmed;
        if (!ready) {
            /* THE SHADOW MEASUREMENT — INFORMATIONAL, and it counts
             * OPPORTUNITIES, never admissions.
             *
             * Run the RETIRED index-keyed lookup — forward scan, first
             * match wins — beside the round-keyed answer, and count the
             * cases where the two DISAGREE ABOUT SOMETHING THAT
             * MATTERS: the index-keyed lookup would have answered READY
             * from a slot whose certificate cannot discharge THIS
             * round's obligation.  The number is "how often exact-id
             * readiness mattered".  NOTHING is served from it: the
             * answer returned below is `req->confirmed`, read off the
             * slot located BY ROUND ID, and kraftReadIndexProcess sets
             * that field on each round from its OWN slot gated on
             * echoes above its OWN armStamp — no round is ever marked
             * from a sibling's evidence.
             *
             * IT IS EXPECTED TO MOVE, and a permanent zero on a node
             * serving concurrent reads at an unmoved commit watermark
             * is the suspicious reading.  The state's owner stamps
             * pending rounds in BATCHES, so rounds sharing a readIndex
             * necessarily carry different baselines and confirm in
             * waves while consumers poll before the older rounds are
             * released.  That co-residency is the ordinary steady
             * state of the design, not a defect, and no predicate over
             * it could be held at zero without forbidding the batching
             * the single-writer send path exists for.  The
             * round-identity invariant's zero rails are the
             * ADMISSION-side checks in the embedder's await layer
             * (certificate_request_mismatch, certificate_responder_
             * round_mismatch, serve_admitted_stale_term).
             *
             * THE TEST IS SOUNDNESS, NOT MERE OTHERNESS.  A round is
             * admissible iff a majority recognised this leader at an
             * instant at or after the round armed, and the evidence of
             * that is `echo > armStamp`.  So `other`'s certificate
             * discharges `req` exactly when
             *
             *     other->armStamp >= req->armStamp
             *
             * because `echo > other->armStamp` then implies
             * `echo > req->armStamp`.  Only a STRICTLY OLDER BASELINE
             * would have been a reuse of evidence predating this
             * round's arm, so that, and only that, is counted — a
             * co-stamped sibling's certificate would have been a
             * CORRECT answer, and counting it would say nothing about
             * why exact-id matching is needed.
             *
             * WHY THE EQUAL CASE IS SOUND AND NOT A SUPPRESSION.  The
             * state's owner stamps every unstamped round at ONE
             * value and then broadcasts, on one thread, as one act
             * (kraftReadIndexArmPendingStamps).  Two rounds carrying
             * the same armStamp were therefore both ALREADY ARMED at
             * the single instant that value was read, and the echoes
             * that exceed it name sends issued after that instant —
             * after BOTH arms.  Sharing a certificate between them is
             * not a round being admitted on another round's evidence;
             * it is one piece of evidence that genuinely answers both
             * questions.  The bare otherness test predates the
             * single-writer send path, when every round took its own
             * baseline off a racing sequence and no two could be
             * proven co-armed; it now reports a disagreement that
             * cannot exist.
             *
             * AND AN UNSTAMPED ROUND IS OUTSIDE THE DOMAIN.  A round
             * whose baseline is still owed to the owner has no
             * obligation expressed yet, so "would a certificate
             * discharge it" has no truth value — and the live path
             * cannot admit it from ANY certificate either, because
             * readiness is `req->confirmed` and the confirmation pass
             * counts no peer evidence for an unstamped round.
             * Counting it would report a decision that could not be
             * taken. */
            /* THE RETIRED LOOKUP'S FIRST MATCH is the first round at
             * this index, found by the pool's order, never by a walk. */
            const uint32_t at = readIndexLowerBoundLocked_(
                state, true, (uint64_t)req->readIndex);
            const kraftReadIndexRequest *other = NULL;
            if (vecPtrGet(state->readIndex.pendingReads, at, (void **)&other) ==
                    VEC_OK &&
                other && other->readIndex == req->readIndex) {
                certificateReused = (other != req) && other->confirmed &&
                                    !req->armPending &&
                                    other->armStamp < req->armStamp;
            }
        }
    }
    if (miss) {
        kraftNoteReadIndexRoundLookupMiss();
    }
    if (certificateReused) {
        kraftNoteReadIndexConfirmCertificateReused();
    }

    return ready;
}

/* Release THIS round's slot.  See readIndex.h for the contract. */
void kraftReadIndexCompleteRound(kraftState *state, uint64_t roundId) {
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexCompleteRound");
    if (roundId == 0) {
        /* "No round" — unambiguous, because no live round is ever
         * minted with id 0.  Not a miss: nothing was expected. */
        return;
    }

    /* Find and remove the request under the lock so a concurrent
     * Process / IsReadyRound doesn't observe a freed slot. */
    bool removedOne = false;
    const uint32_t i = readIndexLowerBoundLocked_(state, false, roundId);
    kraftReadIndexRequest *req = NULL;
    if (vecPtrGet(state->readIndex.pendingReads, i, (void **)&req) == VEC_OK &&
        req && req->roundId == roundId) {
        D("ReadIndex round released: round=%" PRIu64 " readIndex=%" PRIu64,
          roundId, (uint64_t)req->readIndex);
        readIndexRequestFree_(req);
        void *removed = NULL;
        vecPtrRemove(state->readIndex.pendingReads, i, &removed);
        removedOne = true;
    }
    if (!removedOne) {
        /* Legitimate: the timeout sweep or the role-transition
         * retirement got there first.  It is no longer possible for a
         * PEER round's release to have taken this slot — that is the
         * whole point of matching on identity. */
        kraftNoteReadIndexRoundLookupMiss();
    }
}

/* ===================================================================
 * Forwarded ReadIndex (KRAFT_RPC_READ_INDEX / _RESP)
 * =================================================================== */

/* Resolve a peer kraftNode by its nodeId across the current configuration
 * (old + new during joint consensus).  Returns NULL if not found. */
static kraftNode *kraftReadIndexFindNode(kraftState *state,
                                         kraftNodeId nodeId) {
    vecPtr *arrays[2] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (int a = 0; a < 2; a++) {
        if (!arrays[a]) {
            continue;
        }
        uint32_t count = vecPtrCount(arrays[a]);
        for (uint32_t i = 0; i < count; i++) {
            kraftNode *node = NULL;
            if (vecPtrGet(arrays[a], i, (void **)&node) != VEC_OK || !node) {
                continue;
            }
            if (node->nodeId == nodeId) {
                return node;
            }
        }
    }
    return NULL;
}

/* Build + send a KRAFT_RPC_READ_INDEX_RESP carrying {requestId, readIndex,
 * success} in the generic `entry` flex.  Sent after the round's own
 * bookkeeping is complete, as every confirming broadcast is
 * (kraftReadIndexConfirmArmed).
 *
 * Returns true when a reply was actually emitted toward the requester,
 * false when there was nobody to emit it to.  The return exists so a
 * caller's "replied" counter can be stamped on the emission instead of
 * on the decision to emit — see the forwarded drain below. */
static bool kraftReadIndexSendResp(kraftState *state, kraftNode *requester,
                                   uint64_t requestId,
                                   kraftRpcUniqueIndex readIndex, bool success,
                                   uint64_t responderRoundId) {
    if (!requester) {
        /* UNROUTABLE RESPONSE.  Two ways to get here: the request
         * arrived with no resolvable source, or the requester left this
         * group's configuration during the confirmation window and the
         * drain's re-resolve came back empty.
         *
         * Silence is SAFE — the requester runs its own park budget and
         * refuses the read when it expires — but it must not be counted
         * as a reply.  The drain used to increment fwdOkReplied for a
         * CONFIRMED round BEFORE calling here, so a round whose reply
         * never left this node was booked as "replied"; it now stamps
         * on this function's return.  The drop keeps its own name so
         * the two numbers stay separable. */
        kraftNoteForwardRespUnroutable();
        kraftLogLine("[KRAFT-INTEGRITY] forwarded ReadIndex response DROPPED: "
                     "requester is unresolvable (left the configuration, or "
                     "arrived without a source) — requestId=%" PRIu64
                     " readIndex=%" PRIu64 " success=%d; the requester will "
                     "fall back on its own timeout\n",
                     (uint64_t)requestId, (uint64_t)readIndex, (int)success);
        return false;
    }
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    reply.cmd = KRAFT_RPC_READ_INDEX_RESP;
    reply.entry = flexNew();
    flexPushUnsigned(&reply.entry, requestId, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, (uint64_t)readIndex, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, success ? 1u : 0u, FLEX_ENDPOINT_TAIL);
    /* [3] THE RESPONDER'S TERM.  A readIndex certificate asserts that a
     * majority recognised THIS node as leader; the assertion is only
     * checkable against a leadership view, so the view travels with it.
     * Read from our own consensus state at reply time — the same instant
     * the confirmation is being claimed for. */
    flexPushUnsigned(&reply.entry,
                     state->self ? (uint64_t)kraftNodeTermRelaxed(state->self)
                                 : 0,
                     FLEX_ENDPOINT_TAIL);
    /* [4] THE RESPONDER'S OWN ROUND ID.  A certificate names the round
     * that produced it, so a requester can tell a second answer to ONE
     * round (idempotent) from an answer naming a DIFFERENT round of the
     * responder's (a responder answering twice, or an id collision) —
     * a distinction the index value could never carry, because two
     * live rounds share it by construction.  A REFUSAL states 0: it
     * carries no certificate, so there is nothing to attribute, and a
     * value beside it would invite a reader to treat the refusal as
     * evidence about leadership. */
    flexPushUnsigned(&reply.entry, responderRoundId, FLEX_ENDPOINT_TAIL);
    reply.len = flexBytes(reply.entry);
    kraftRpcSendSingle(state, &reply, requester);
    flexFree(reply.entry);
    return true;
}

void kraftReadIndexForwardReceive(kraftState *state, kraftRpc *rpc) {
    /* Read the requester's correlation id (first entry field). */
    uint64_t requestId = 0;
    if (rpc->entry) {
        flexEntry *cur = flexHead(rpc->entry);
        if (cur) {
            flexGetUnsigned(cur, &requestId);
        }
    }

    /* Not the leader (or readIndex disabled / alloc fail): reply failure so the
     * requester re-resolves the leader and retries, rather than hanging. */
    if (!IS_LEADER(state->self)) {
        state->readIndex.fwdFailNotLeader++;
        kraftReadIndexSendResp(state, rpc->src, requestId, 0, false,
                               /*responderRoundId=*/0);
        return;
    }

    kraftReadIndexRound round = {0};
    if (kraftReadIndexBeginRound(state, /*nonblocking=*/false, &round) !=
        KRAFT_READINDEX_OK) {
        state->readIndex.fwdFailBegin++;
        kraftReadIndexSendResp(state, rpc->src, requestId, 0, false,
                               /*responderRoundId=*/0);
        return;
    }

    /* Track for a deferred reply once the readIndex confirms.  Store the
     * requester's nodeId (re-resolved at drain) rather than a raw kraftNode*
     * that could be freed across the confirmation window. */
    kraftReadIndexForwarded *fwd = zcalloc(1, sizeof(*fwd));
    if (!fwd) {
        state->readIndex.fwdFailAllocOrPush++;
        kraftReadIndexCompleteRound(state, round.roundId);
        kraftReadIndexSendResp(state, rpc->src, requestId, 0, false,
                               /*responderRoundId=*/0);
        return;
    }
    fwd->requesterNodeId = rpc->nodeId;
    fwd->requestId = requestId;
    fwd->roundId = round.roundId;
    fwd->readIndex = round.readIndex;
    fwd->requestTime = kraftStateNowMs(state);
    vecError err = vecPtrPush(state->readIndex.forwardedReads, fwd);
    if (err != VEC_OK) {
        state->readIndex.fwdFailAllocOrPush++;
        zfree(fwd);
        kraftReadIndexCompleteRound(state, round.roundId);
        kraftReadIndexSendResp(state, rpc->src, requestId, 0, false,
                               /*responderRoundId=*/0);
    }
}

void kraftReadIndexForwardDrain(kraftState *state) {
    if (!state->readIndex.forwardedReads) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexForwardDrain");

    /* Process one ready/timed-out forward per pass: the entry is taken
     * out of the pendingReads/forwardedReads vectors first, and the reply
     * and the requester re-resolve run after, on a captured copy — the
     * vectors are never walked across a send (the same shape as the
     * confirming broadcast, which walks the pool before it sends). */
    for (;;) {
        kraftReadIndexForwarded captured = {0};
        bool found = false;
        bool success = false;
        const uint64_t now = kraftStateNowMs(state);
        uint32_t fcount = vecPtrCount(state->readIndex.forwardedReads);
        for (uint32_t i = 0; i < fcount; i++) {
            kraftReadIndexForwarded *fwd = NULL;
            if (vecPtrGet(state->readIndex.forwardedReads, i, (void **)&fwd) !=
                    VEC_OK ||
                !fwd) {
                continue;
            }
            const bool timedOut = kraftElapsed(now, fwd->requestTime) >
                                  KRAFT_READINDEX_FORWARD_TIMEOUT(state);
            /* EXACT ROUND MATCH.  The old inner scan stopped at the
             * first pending request bearing the same index VALUE,
             * which on a busy leader is routinely a different round —
             * so a forward could be answered success on a co-resident
             * local round's certificate.  A round with no slot (swept
             * or retired) reads as not-confirmed and the forward's own
             * window renders the in-time negative. */
            const kraftReadIndexRequest *req =
                readIndexFindRoundLocked(state, fwd->roundId);
            const bool confirmed = req ? req->confirmed : false;
            /* THE CONFIRMATION HOLD, OBSERVED ON THE ARM THAT SERVES A
             * FORWARDED ROUND (readIndex.h).  The SAME predicate the
             * requester's local readiness poll evaluates, evaluated
             * here because this is the one place a forwarded round's
             * request is in hand: this node holds no consumer handle
             * for it, and the requester's handle returns at its remote
             * arm without reaching a hold test.  COUNTED, NEVER ACTED
             * ON — the decision below is unchanged, and the hold's only
             * effect on a round is still that `confirmed` stays false.
             * The embedder differences this field and fires the level's
             * marker once per advance. */
            if (req && !confirmed &&
                readIndexConfirmHeldLocked_(state, req, now)) {
                state->readIndex.fwdHeldObserved++;
            }
            if (confirmed || timedOut) {
                captured = *fwd;
                /* A CONFIRMED round is a success REGARDLESS of how long
                 * it took: the confirmation proves a majority
                 * recognised this leader at a post-arm instant, which
                 * is the entire linearizability requirement — the
                 * clock does not weaken it.  timedOut's ONLY job is
                 * bounding how long an UNCONFIRMED round may sit before
                 * the requester gets its in-time negative (the nested
                 * forward window).  The old `confirmed && !timedOut`
                 * failed reads whose confirm arrived after the window
                 * but before this drain visit — post-restart 2-node
                 * catch-up confirms routinely land there, and every
                 * such read refused despite being legitimately
                 * confirmable. */
                success = confirmed;
                zfree(fwd);
                void *removed = NULL;
                vecPtrRemove(state->readIndex.forwardedReads, i, &removed);
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
        kraftNode *requester =
            kraftReadIndexFindNode(state, captured.requesterNodeId);
        /* The certificate names the round that produced it; a refusal
         * names none (0), because it carries no certificate. */
        const bool emitted = kraftReadIndexSendResp(
            state, requester, captured.requestId, captured.readIndex, success,
            success ? captured.roundId : 0);
        /* STAMP AFTER THE EMISSION, not before it.  fwdOkReplied is
         * read as "confirmed rounds this node answered"; incrementing
         * it on the confirm and then discovering there was nobody to
         * answer booked a reply that never left.  An unroutable drop
         * now raises only kraft_readindex_forward_resp_unroutable_total
         * (bumped inside SendResp), so the two populations stay
         * separable in a diff.
         *
         * fwdFailTimeout is a ROUND outcome, not a send outcome — an
         * unconfirmed round expired here whether or not its negative
         * reached the requester — so it is stamped unconditionally. */
        if (!success) {
            state->readIndex.fwdFailTimeout++;
        } else if (emitted) {
            state->readIndex.fwdOkReplied++;
        }
        /* RELEASE THIS FORWARD'S OWN ROUND.  The slot was minted by
         * this forward's Begin and is held by nobody else — round ids
         * are unique per state, so a release naming it cannot reach a
         * co-resident LOCAL read's slot.  That hazard is what used to
         * force the slot to sit until the full timeout swept it; with
         * exact-id matching the pool is freed at the round's real end. */
        kraftReadIndexCompleteRound(state, captured.roundId);
    }
}

/* LEADERSHIP-STINT RETIREMENT — see readIndex.h for the contract.
 *
 * Sited here, after the forward helpers, because retiring a round also
 * owes its FORWARD an in-time negative, and the emit must not run
 * across a walk of the pool.  Two passes: collect, then emit. */
void kraftReadIndexRetireAllRounds(kraftState *state) {
    if (!state || !state->self || !state->readIndex.pendingReads) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftReadIndexRetireAllRounds");
    /* Resolves live nodes (kraftReadIndexFindNode) and sends to them; its
     * callers include the commit step and the step-down funnel off the
     * tick, so the walk holds the gate. */
    KRAFT_NODE_READERS_HOLD(state);
    const kraftTerm nowTerm = kraftNodeTermRelaxed(state->self);

    kraftReadIndexForwarded *doomed = NULL;
    uint32_t doomedCount = 0;
    uint32_t retired = 0;
    uint32_t retiredTermChange = 0;
    uint32_t retiredSameTermDeparture = 0;
    for (int32_t i = (int32_t)vecPtrCount(state->readIndex.pendingReads) - 1;
         i >= 0; i--) {
        kraftReadIndexRequest *req = NULL;
        if (vecPtrGet(state->readIndex.pendingReads, (uint32_t)i,
                      (void **)&req) != VEC_OK ||
            !req) {
            continue;
        }
        /* WHICH BOUNDARY this round crossed, read off the round rather
         * than off the call site: a caller cannot know whether the term
         * moved, and the round can. */
        if (req->armTerm == nowTerm) {
            retiredSameTermDeparture++;
        } else {
            retiredTermChange++;
        }
        /* This round armed under a stint this state has LEFT.  Only a
         * leader confirms, and only against echoes of its own term, so
         * the round can never confirm again.  Retiring it now — rather
         * than leaving it for a Process pass this state may never run
         * (Process early-returns for a non-leader, and a paused node
         * skips its tick entirely) — is what turns a slot that rots
         * for the node's uptime into one that is released at the
         * instant its premise died. */
        const uint64_t doomedRound = req->roundId;
        readIndexRequestFree_(req);
        void *removed = NULL;
        vecPtrRemove(state->readIndex.pendingReads, (uint32_t)i, &removed);
        retired++;

        /* Any FORWARD gated on that round gets an in-time negative
         * rather than the forward window's silence — the requester
         * re-resolves the leader immediately instead of burning its
         * own budget waiting for an answer that can never come. */
        for (int32_t f =
                 (int32_t)vecPtrCount(state->readIndex.forwardedReads) - 1;
             f >= 0; f--) {
            kraftReadIndexForwarded *fwd = NULL;
            if (vecPtrGet(state->readIndex.forwardedReads, (uint32_t)f,
                          (void **)&fwd) != VEC_OK ||
                !fwd) {
                continue;
            }
            if (fwd->roundId != doomedRound) {
                continue;
            }
            kraftReadIndexForwarded *grown =
                zrealloc(doomed, (size_t)(doomedCount + 1) * sizeof(*doomed));
            if (grown) {
                doomed = grown;
                doomed[doomedCount++] = *fwd;
            }
            zfree(fwd);
            void *fRemoved = NULL;
            vecPtrRemove(state->readIndex.forwardedReads, (uint32_t)f,
                         &fRemoved);
        }
    }
    for (uint32_t i = 0; i < retiredTermChange; i++) {
        kraftNoteReadIndexRoundRetiredTermChange();
    }
    for (uint32_t i = 0; i < retiredSameTermDeparture; i++) {
        kraftNoteReadIndexRoundRetiredSameTermDeparture();
    }
    if (retired > 0) {
        kraftLogLine("[KRAFT] READINDEX rounds retired on stint boundary:"
                     " group=%" PRIu64 " term=%" PRIu64 " rounds=%" PRIu32
                     " term_change=%" PRIu32 " same_term_departure=%" PRIu32
                     " forwards_answered=%" PRIu32 "\n",
                     (uint64_t)(uintptr_t)state->userData, (uint64_t)nowTerm,
                     retired, retiredTermChange, retiredSameTermDeparture,
                     doomedCount);
    }
    for (uint32_t i = 0; i < doomedCount; i++) {
        kraftNode *requester =
            kraftReadIndexFindNode(state, doomed[i].requesterNodeId);
        (void)kraftReadIndexSendResp(state, requester, doomed[i].requestId, 0,
                                     false, /*responderRoundId=*/0);
        /* A retired forward is a ROUND outcome in the negative bucket,
         * exactly like the window expiry it replaces — every received
         * forward still lands in exactly one bucket. */
        state->readIndex.fwdFailTimeout++;
    }
    zfree(doomed);
}

void kraftReadIndexForwardRespReceive(kraftState *state, kraftRpc *rpc) {
    uint64_t requestId = 0;
    uint64_t readIndexU = 0;
    uint64_t successU = 0;
    /* 0 = "the responder stated no term", which leaves the requester's
     * term arm inert for this certificate rather than fabricating a
     * verdict from a number nobody sent. */
    uint64_t responderTerm = 0;
    /* 0 = "the responder named no round", which every refusal does. */
    uint64_t responderRoundId = 0;
    uint32_t fields = 0;
    if (rpc->entry) {
        flexEntry *cur = flexHead(rpc->entry);
        if (cur) {
            flexGetUnsigned(cur, &requestId);
            cur = flexNext(rpc->entry, cur);
            fields++;
        }
        if (cur) {
            flexGetUnsigned(cur, &readIndexU);
            cur = flexNext(rpc->entry, cur);
            fields++;
        }
        if (cur) {
            flexGetUnsigned(cur, &successU);
            cur = flexNext(rpc->entry, cur);
            fields++;
        }
        if (cur) {
            flexGetUnsigned(cur, &responderTerm);
            cur = flexNext(rpc->entry, cur);
            fields++;
        }
        if (cur) {
            flexGetUnsigned(cur, &responderRoundId);
            fields++;
        }
    }
    /* A SUCCESS IS A PAIR: the requester serves only when its log holds
     * (readIndex, responder term) — the responder's entry at its commit
     * index carries its term under the F(term) gate — so a certificate
     * that states no term certifies nothing.  A short success frame (the
     * paired encoder always writes all five) is refused by name, as a
     * failure, never decoded into a pair of zeros. */
    if (successU != 0 && fields < 5u) {
        kraftLogLine("[KRAFT-INTEGRITY] forwarded ReadIndex response "
                     "REFUSED: a success of %" PRIu32 " elements states no "
                     "responder term (requestId=%" PRIu64
                     ") — answered to the requester as a failure\n",
                     fields, requestId);
        successU = 0;
        responderTerm = 0;
        responderRoundId = 0;
    }

    if (state->internals.readIndexForward.on_read_index_resp) {
        state->internals.readIndexForward.on_read_index_resp(
            state, requestId, (kraftRpcUniqueIndex)readIndexU, successU != 0,
            responderTerm, responderRoundId);
    } else {
        D("ReadIndex RESP (no embedder hook): requestId=%" PRIu64
          " readIndex=%" PRIu64 " success=%" PRIu64 " term=%" PRIu64
          " responderRound=%" PRIu64,
          requestId, readIndexU, successU, responderTerm, responderRoundId);
    }
}

bool kraftReadIndexForwardRequest(kraftState *state, uint64_t requestId) {
    /* No known leader, or we ARE the leader (caller should arm locally).
     * Leader snapshotted ONCE (kraftLeaderSnapshot contract): callers
     * run on read-arming threads while the rpc-processing thread NULLs
     * state->leader on term adoption — re-loading at the send below
     * could hand kraftRpcSendSingle a NULL this check passed. */
    KRAFT_NODE_READERS_HOLD(state); /* snapshot and send, one hold */
    kraftNode *leader =
        kraftLeaderSnapshot(state, "kraftReadIndexForwardRequest");
    if (!leader || IS_LEADER(state->self)) {
        return false;
    }

    kraftRpc req = {0};
    kraftRpcPopulate(state, &req);
    req.cmd = KRAFT_RPC_READ_INDEX;
    req.entry = flexNew();
    flexPushUnsigned(&req.entry, requestId, FLEX_ENDPOINT_TAIL);
    req.len = flexBytes(req.entry);
    /* The send outcome is the answer: a refused frame never left, so the
     * caller's not-shipped arm is true for it. */
    const bool sent = kraftRpcSendSingle(state, &req, leader);
    flexFree(req.entry);
    return sent;
}
