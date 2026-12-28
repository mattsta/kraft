#include "rpc.h"
#include "../deps/datakit/deps/xxHash/xxhash.h"
#include "kraftLogTxnWake.h"
#include <stdatomic.h>
#include <stdio.h>

#include "leadershipTransfer.h"
#include "proposalForward.h"
#include "readIndex.h"
#include "rpcCandidate.h"
#include "rpcFollower.h"
#include "rpcLeader.h"

#include "serverKit.h"

#define FMTIPPORT "%s:%d"
#define ipport(node) (node)->client->ip.ip, (node)->client->ip.port

/* Per-file joint-consensus tracing.  JC_LOG_ENABLE lives in kraft.h so
 * rpcFollower.c shares the same compile-time gate (default OFF). */
#if JC_LOG_ENABLE
#define JC_LOG(fmt, ...)                                                       \
    do {                                                                       \
        fprintf(stderr, "[JC] %s:%d node=%u " fmt "\n", __func__, __LINE__,    \
                (state) ? (state)->self->nodeId : 0, ##__VA_ARGS__);           \
        fflush(stderr);                                                        \
    } while (0)
#else
#define JC_LOG(...) ((void)0)
#endif

/* Vote-path tracing — compile-time switchable per-file logging
 * for the election/vote credit machinery.  Flip
 * KRAFT_VOTE_TRACE_ENABLE to 1 at build time (or set in this
 * file) when investigating split-vote, missing-vote, or
 * stuck-candidate scenarios in N-node clusters.  Default OFF
 * (zero runtime cost). */
/* Flip 0 → 1 locally to investigate split-vote / election limbo
 * scenarios.  Default OFF — zero runtime cost. */
#ifndef KRAFT_VOTE_TRACE_ENABLE
#define KRAFT_VOTE_TRACE_ENABLE 0
#endif
#if KRAFT_VOTE_TRACE_ENABLE
#define KRAFT_VOTE_TRACE(fmt, ...)                                             \
    do {                                                                       \
        kraftLogLine("[KRAFT-VOTE] %s:%d " fmt "\n", __func__,                 \
                     __LINE__, ##__VA_ARGS__);                                 \
        fflush(stderr);                                                        \
    } while (0)
#else
#define KRAFT_VOTE_TRACE(...) ((void)0)
#endif

/* ====================================================================
 * Election-timing truth + the single step-down funnel
 *
 * The counter accessors used below, and kraftStepDownToFollower's
 * prototype, are declared in kraft.h beside every other Note/Total
 * counter pair.
 * ==================================================================== */

/* EVERY elapsed-time comparison on the election path reads the state's
 * clock (kraftStateNowMs: monotonic, process-local; contract at
 * kraftInternals.clock).  A wall stamp compared against a later wall
 * "now" would make an NTP step a consensus input: a BACKWARD step pins
 * timeSinceContact at 0 and freezes the §9.6 refusal ON for the width of
 * the step (no node can pre-vote); a FORWARD step ages every contact
 * instantly and opens the refusal for every disruptor at once.  Nothing
 * derived from the clock is ever serialised to a peer or compared
 * against a peer's stamp. */

/* The §9.6 refusal bound: "a server refuses a pre-vote if it has heard
 * from a current leader within the MINIMUM election timeout".
 *
 * kraft is told only the embedder's election-timeout UPPER bound
 * (config.electionTimeoutMaxMs — the embedder owns the timers, so the
 * bound has to be handed in).  The paper's canonical range is [T, 2T]
 * (150-300 in §5.2) and an embedder may ship e.g. [1500, 3000], so the
 * embedder's minimum is max/2 in both — a derivation from the one
 * election-scale quantity kraft actually holds, not a second constant
 * guessing at the first.
 *
 * WHY THE FIXED 150 THAT STOOD HERE WAS A DEFECT, quantified: the
 * refusal only bites while `now - lastLeaderContact < bound`, and a
 * follower's contact is refreshed every heartbeat interval (200 ms at
 * such defaults).  With bound=150 the contact age exceeds the bound
 * for 50 of every 200 ms, so a healthy follower GRANTS a disruptive
 * pre-vote about a quarter of the time; in a 3-voter group a disruptor
 * needs one peer grant, so it clears the §9.6 gate within a couple of
 * retries and campaigns for real against a live leader.  §9.6 exists to
 * make that impossible, and at 150 ms against a 200 ms heartbeat it did
 * not even damp it.  With the bound at the true minimum election
 * timeout (1500 ms >> 200 ms heartbeat) a follower in contact with a
 * live leader refuses with probability 1, and a follower whose leader
 * is genuinely gone stops refusing at exactly the moment its own
 * election timer becomes eligible to fire.
 *
 * Floored at the paper constant so an embedder that never supplies a
 * bound keeps today's behaviour rather than collapsing to 0. */
static uint64_t preVoteRefusalWindowMs(const kraftState *state) {
    return kraftElectionTimeoutMinMs(state);
}

/* THE ONE SPELLING of "this node heard a current-term leader within the
 * §9.6 refusal window".  The pre-vote refusal arm and the embedder's
 * LEADER_HEARD both read it, so the two can never disagree. */
static bool leaderContactFresh_(const kraftState *state, uint64_t *outAgeMs) {
    if (outAgeMs) {
        *outAgeMs = UINT64_MAX;
    }
    const uint64_t lastContact = atomic_load_explicit(
        &((kraftState *)state)->lastLeaderContactMs, memory_order_relaxed);
    if (lastContact == 0) {
        return false;
    }
    /* On the intake clock: an AppendEntries still waiting in the
     * embedder's queue keeps its age where its arrival put it. */
    const uint64_t now = kraftStateIntakeMs(state);
    const uint64_t age = now > lastContact ? now - lastContact : 0;
    if (outAgeMs) {
        *outAgeMs = age;
    }
    return age < preVoteRefusalWindowMs(state);
}

/* FIGURE 2's OTHER RESTART: "If election timeout elapses without
 * receiving AppendEntries from current leader OR GRANTING VOTE TO
 * CANDIDATE: convert to candidate."  True while this node's vote at its
 * current term is bound to ANOTHER candidate by a grant younger than one
 * minimum election timeout — the timeout that candidate is owed.  A vote
 * bound to nobody or to self owes nothing.
 *
 * THE CALLER IS THE STATE'S OWNER: the stamp and `votedFor` are written
 * by the grant section and read here as one pair.  The window is the
 * §9.6 refusal's own (`preVoteRefusalWindowMs`), so the two rules that
 * measure "recently" measure it alike, on the state's clock — virtual
 * under a simulator, so the rule runs there exactly as in production. */
bool kraftVoteGrantOwesTimeout(const kraftState *state, uint64_t *outAgeMs) {
    if (outAgeMs) {
        *outAgeMs = UINT64_MAX;
    }
    if (!state || !state->self) {
        return false;
    }
    const kraftRunId bound = KRAFT_VOTED_FOR((kraftState *)state);
    if (bound == 0 || bound == state->self->runId) {
        return false;
    }
    const uint64_t grantedAt = KRAFT_VOTE(state).voteGrantedAtMs;
    if (grantedAt == 0) {
        /* A binding with no grant stamp is the boot-restored record: the
         * timeout it owed ran out while this process was not running. */
        return false;
    }
    /* On the intake clock, never ahead of now: the timeout a grant owes
     * its candidate ends no earlier than it would on now. */
    const uint64_t now = kraftStateIntakeMs(state);
    const uint64_t age = now > grantedAt ? now - grantedAt : 0;
    if (outAgeMs) {
        *outAgeMs = age;
    }
    return age < preVoteRefusalWindowMs(state);
}

bool kraftStateLeaderHeard(kraftState *state, uint64_t *outAgeMs) {
    if (outAgeMs) {
        *outAgeMs = UINT64_MAX;
    }
    if (!state || !state->self) {
        return false;
    }
    if (IS_LEADER(state->self)) {
        if (outAgeMs) {
            *outAgeMs = 0;
        }
        return true;
    }
    return leaderContactFresh_(state, outAgeMs);
}

void kraftStateLeaderContactStampForTest(kraftState *state, uint64_t ageMs) {
    if (!state) {
        return;
    }
    const uint64_t now = kraftStateNowMs(state);
    const uint64_t stamp = ageMs < now ? now - ageMs : 0;
    atomic_store_explicit(&state->lastLeaderContactMs, (kraftTimestamp)stamp,
                          memory_order_relaxed);
}

/* THE SINGLE STEP-DOWN FUNNEL — role AND timers together.
 *
 * Every §5.1 deposition used to change the ROLE and leave the TIMERS
 * belonging to the abandoned role armed (or, worse, disarmed with no
 * successor).  A leader arms its heartbeat slot and STOPS both election
 * slots at promotion (kraftRpcPromoteToLeader), so a leader deposed by
 * a RequestVote — or by any of the forward channels, which return
 * before the dispatcher's arm site — became a FOLLOWER with:
 *
 *   - the heartbeat slot still armed (harmless today only because
 *     kraftRpcSendHeartbeat happens to return early for a non-leader
 *     via the leadership-transfer branch; with transfers disabled that
 *     slot fires an AppendEntries from a FOLLOWER), and
 *   - NO election slot and NO backoff slot armed at all.
 *
 * The second one is the wedge: that node cannot campaign, cannot time
 * out, and cannot re-arm itself.  Its ONLY rescue is an inbound
 * AppendEntries at its own term — i.e. it depends on the very election
 * it is no longer able to participate in driving.  A group in which two
 * voters reach that state has no election driver left and stays
 * leaderless until an external restart.
 *
 * "The follower election timer re-arms through the normal follower
 * flow" is what kraftStepDownIfLeader's comment claimed; there is no
 * such flow.  Timers move only where code moves them, so the role
 * transition owns its timers here, once, for every deposition path. */
void kraftStepDownToFollower(kraftState *state) {
    if (IS_FOLLOWER(state->self)) {
        return;
    }
    const bool led = IS_LEADER(state->self);
    BECOME(FOLLOWER, state->self);
    /* A SHIP BELONGS TO THE STINT WE JUST LEFT: every slot holding one is
     * retired and its payload released (internals.snapshot.ship_end), so
     * no spool outlives the leadership that produced it.  The records
     * themselves are seeded at the next promotion. */
    if (led) {
        kraftLeaderShipsEndAll(state);
    }
    /* A transfer marker belongs to the stint we just left: only the
     * LEADER's heartbeat path drives the transfer state machine, so a
     * marker carried across a step-down sits undriven while blocking
     * writes.  No-op when no transfer is pending.
     *
     * REQUESTED HERE, APPLIED BY THE OWNER'S NEXT DRAIN.  This funnel
     * is reached from inside other acts of the state's owner — the two
     * §5.1 higher-term adoptions below, rpcCandidate's fresh-stint
     * path, and check-quorum's step-down through kraftStepDownIfLeader
     * — and applying the cancel there would rewrite the transfer's
     * fields in the middle of whatever act deposed us.  The deferred
     * form writes ONE flag and returns; the request is idempotent and
     * is drained, in the owner's program order, by the next receive
     * pass (kraftRpcProcess below), by the transfer driver's
     * per-heartbeat backstop, or by the promotion barrier's
     * fresh-stint cancel — whichever runs first.
     *
     * SAFE BECAUSE NO TimeoutNow CAN FOLLOW THE STEP-DOWN.  BECOME()
     * above has ALREADY made this node a FOLLOWER, and both emitters of
     * the invitation read that role in the same owner act that would
     * send it: the transfer driver retires the marker on
     * transferStintIsStale (!IS_LEADER ⇒ stale) at the top of the same
     * decision region its two sendTimeoutNow arms live in, and Begin's
     * READY re-drive refuses NOT_LEADER before it arms anything.  So a
     * deferral can delay the marker's retirement by one pass; it cannot
     * let a deposed leader invite an election, which is the only
     * externally visible act the marker authorises.
     *
     * The rest is the struct's own contract (kraft.h,
     * transfer.cancelPending): "Deferral is bounded by one heartbeat in
     * the worst case and is semantically free: a transfer whose leader
     * has stepped down blocks nothing (its submit gates refuse on role,
     * not on the transfer marker) and its own deadline retires it
     * regardless."  And it is doubly covered — transferStintIsStale
     * retires the marker at the SUBMIT GATE too, so a drain that never
     * runs still cannot leave a freeze standing on a lost stint. */
    kraftTransferLeadershipCancelDeferred(state);
    /* We are not the leader: stop announcing authority, and start
     * counting down to the election that replaces whoever deposed us.
     * NULL-guarded because a STANDALONE (non-replicating) state leaves
     * every timer slot unwired — a persistence-only init does — and a
     * step-down must never be the thing that faults such a state. */
    if (state->internals.timer.heartbeatTimer) {
        state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_STOP);
    }
    if (state->internals.timer.leaderContactTimer) {
        state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_START);
    }
    /* READ ROUNDS BELONG TO THE STINT WE JUST LEFT, exactly as the
     * transfer marker above does.  EVERY round this state holds is
     * retired here — not only the ones whose arm term differs from the
     * current one — and every forward gated on one gets its in-time
     * negative.  Sited in the funnel for the same reason the timers
     * are: it is the only place every deposition path passes through.
     * The timeout sweep cannot do this job: it runs solely inside
     * kraftReadIndexProcess, which early-returns for a non-leader, so a
     * deposed leader's rounds otherwise sit until it is elected again
     * (and a PAUSEd node, which skips its tick, never sweeps at all). */
    kraftReadIndexRetireAllRounds(state);
    kraftNoteStepDownTimersRearmed();
    /* LAST, after every stint-owned thing above is retired: a waiter
     * woken here must find the role written and the rounds gone, so its
     * re-read answers "stepped down" and not "still leading". */
    if (state->internals.data.notify_stepped_down) {
        state->internals.data.notify_stepped_down(state);
    }
}

/* ====================================================================
 * THE two configuration-set families — and the ONE place the difference
 * between them is written down.
 *
 * A server uses the latest configuration in its LOG, committed or not
 * (Ongaro §4.1).  Kraft carries that rule in the two joint indices, so
 * a state is always in exactly one of three phases:
 *
 *   startIndex != 0  JOINT      C_old ∪ C_new.  OLD holds C_old, NEW
 *                               holds C_new; both must agree.
 *   endIndex   != 0  NEW        the JOINT_CONSENSUS_END is APPENDED and
 *                               its index has not committed yet.  The
 *                               configuration is C_new ALONE, and the
 *                               vecs still hold (OLD = C_old, NEW =
 *                               C_new) because the OLD<-NEW swap rides
 *                               the END's COMMIT.
 *   neither          BASELINE   OLD is the configuration.
 *
 * QUORUM — commit counting, elections, readIndex confirmation and the
 * reachability oracle — follows the configuration exactly: JOINT needs
 * both majorities, NEW needs C_new alone, BASELINE needs OLD.  That is
 * the Raft rule, unchanged by anything below.  Every quorum reader
 * takes it from `kraftQuorumViewSets` over a HELD published view (the
 * phase, the denominators and the rows from one object at one
 * instant); there is no live-container quorum helper.
 *
 * REPLICATION — the AppendEntries fan-out and its catch-up siblings —
 * is deliberately WIDER in the NEW phase: it keeps C_old u C_new until
 * the END's index commits.  A member the round REMOVES has to RECEIVE
 * the END and learn that it committed before it can run its own
 * retirement, and the leader is the only source of both.  Narrowing the
 * send set at END APPEND made that unreachable by construction: the
 * removed voter sat with an uncommitted START, a frozen voter count and
 * a permanent pre-candidate campaign against a group it had left.
 * Widening the SEND set alone cannot violate
 * anything: a departing member is a follower of the current term, and
 * extra AppendEntries affect neither election safety nor log matching.
 * The window is bounded by the END's own commit — the transition that
 * swaps the vecs is also what narrows the fan-out.
 *
 * THE EVERY-VOTER RULE — the acknowledgement an embedder gives only once
 * every voter reported an index store-visible — is neither family.  It
 * must cover every voter of the latest COMMITTED configuration, and in
 * the NEW phase that is still the joint one (the END is appended, not
 * committed), so it reads the voter prefixes of BOTH runs from the START's
 * append until the END's commit swaps the vecs (kraftEveryVoterViewSets):
 * the replication family's window, the quorum family's rows.  Folding
 * C_new alone from the END's append acknowledged a write a voter of the
 * committed configuration did not hold.
 *
 * The replication helper writes NULL into any unused slot and returns
 * how many leading slots are live.
 * ==================================================================== */
kraftQuorumViewShape
kraftQuorumViewShapeOf(const struct kraftMembershipView *view) {
    /* THE SAME THREE PHASES, in the same order, off the same two
     * indices — read from ONE published object instead of from two
     * fields another thread may be between.  A NULL view is a state
     * that has published nothing yet, which is the BASELINE answer for
     * the same reason an empty `NODES_NEW` is. */
    if (!view) {
        return KRAFT_QUORUM_VIEW_BASELINE;
    }
    if (view->jointStartIndex != 0) {
        return KRAFT_QUORUM_VIEW_JOINT;
    }
    if (view->jointEndIndex != 0) {
        return KRAFT_QUORUM_VIEW_NEW;
    }
    return KRAFT_QUORUM_VIEW_BASELINE;
}

uint32_t kraftQuorumViewSets(const struct kraftMembershipView *view,
                             kraftQuorumViewRun out[2]) {
    out[0] = (kraftQuorumViewRun){.rows = NULL, .count = 0};
    out[1] = (kraftQuorumViewRun){.rows = NULL, .count = 0};
    if (!view) {
        return 1; /* one empty run: a fold over it approves nothing */
    }
    /* THE VOTER PREFIXES, never the whole runs: each run of the view is
     * ordered voters first (kraft.h, kraftMembershipView), so a quorum
     * fold over `[rows, voters)` counts exactly the members a majority
     * is taken over, and a learner — present in the run, absent from
     * the prefix — is never a numerator or a denominator here. */
    const kraftQuorumViewRun oldRun = {.rows = view->members,
                                       .count = view->oldVoters};
    const kraftQuorumViewRun newRun = {.rows = view->members + view->oldCount,
                                       .count = view->newVoters};
    switch (kraftQuorumViewShapeOf(view)) {
    case KRAFT_QUORUM_VIEW_JOINT:
        /* TWO RUNS, ALWAYS.  A view is published once per configuration
         * entry, with every member it names already seated (THE ENTRY IS
         * THE ELECTORATE, kraftRpcJointConsensusFold), so a JOINT
         * view with no NEW voter is never a configuration half-built: it
         * is a START this state could not name (the fold's refusal),
         * and its empty run approves nothing. */
        out[0] = oldRun;
        out[1] = newRun;
        return 2;
    case KRAFT_QUORUM_VIEW_NEW:
        out[0] = newRun;
        return 1;
    case KRAFT_QUORUM_VIEW_BASELINE:
    default:
        out[0] = oldRun;
        return 1;
    }
}

uint32_t kraftEveryVoterViewSets(const struct kraftMembershipView *view,
                                 kraftQuorumViewRun out[2]) {
    const uint32_t runs = kraftQuorumViewSets(view, out);
    if (!view || kraftQuorumViewShapeOf(view) != KRAFT_QUORUM_VIEW_NEW) {
        return runs;
    }
    /* NEW: quorum handed C_new alone.  The view still carries C_old (the
     * swap rides the END's commit), and it goes first, as in JOINT. */
    out[1] = out[0];
    out[0] =
        (kraftQuorumViewRun){.rows = view->members, .count = view->oldVoters};
    return 2;
}

/* IS THIS NODE THE WHOLE QUORUM — of EVERY run the held view names?
 * True iff each run `kraftQuorumViewSets` returns holds exactly one voter
 * and that voter's row is this node's own.
 *
 * WHY SELF-COMMIT IS THEN EXACTLY THE GUARDED VERDICT.  `commitVerdict`
 * (rpcLeader.c) commits N iff a majority of every run logged N and N is
 * in this leader's term.  With every voter prefix equal to {self},
 * MAJORITY(1) is 1 and the leader's own append is that one logged row in
 * every run, and the entry the submit just minted carries the leader's
 * term — so committing at submit decides nothing the verdict, run later
 * on a reply, would refuse.  It covers the joint window too: a round that
 * adds only LEARNERS to a sole-voter group has C_old = C_new = {self} as
 * voter prefixes, two runs of one, and no reply can ever arrive to drive
 * its commit (a learner acks nothing that counts; a member being
 * re-admitted may refuse every frame until it is installed).  A run with
 * more than one voter — a C_new that adds a VOTER, the OldNew window of a
 * singleton growing — never satisfies the predicate and still waits for
 * its acks, so "the both-configurations rule" is never short-cut.  A run
 * of one voter that is NOT this node (a leader the round removes, in the
 * C_new-only phase) is not a quorum this node forms alone either. */
bool kraftQuorumViewSoleVoter(kraftState *state) {
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    kraftQuorumViewRun runs[2];
    const uint32_t n = kraftQuorumViewSets(hold.view, runs);
    if (n == 0) {
        return false;
    }
    for (uint32_t s = 0; s < n; s++) {
        if (runs[s].count != 1 || !runs[s].rows || !runs[s].rows[0].isSelf) {
            return false;
        }
    }
    return true;
}

uint32_t kraftReplicationNodeSets(kraftState *state, kraftNodes *out[2]) {
    out[0] = NULL;
    out[1] = NULL;
    if (kraftOperatingUnderJointConsensusAny(state)) {
        out[0] = _NODES_OLD(state);
        out[1] = _NODES_NEW(state);
        return 2;
    }

    out[0] = _NODES_OLD(state);
    return 1;
}

/* ====================================================================
 * Common Voting Actions
 * ==================================================================== */

/* Does `nodes` name the requester behind `rpc`?  THREE identities are
 * accepted, and the breadth is the point: this predicate exists to
 * decide whether to ACCUSE a peer of not belonging, so every arm that
 * could be a false accusation must resolve to "member".
 *
 * Pointer identity alone is NOT the question.  An embedder running one
 * kraftState per group holds a DISTINCT kraftNode object per group for
 * the same physical peer, and its receive path may legally hand a
 * sibling state's object through as rpc->src when its own per-group
 * lookup misses.  Refusing on a pointer miss would have accused every
 * such peer of being a stranger. */
static bool rpcNodesNameRequester(vecPtr *nodes, const kraftRpc *rpc) {
    if (!nodes) {
        return false;
    }

    const uint32_t n = vecPtrCount(nodes);
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(nodes, i, &raw) != VEC_OK || !raw) {
            continue;
        }
        kraftNode *node = (kraftNode *)raw;
        if (node == rpc->src) {
            return true;
        }
        /* By node id only: every constructor writes runId == nodeId and
         * every in-tree sender fills the wire runId from self, so a
         * runId arm could only ever agree with this one — or, for a
         * frame whose two ids differ, name a DIFFERENT node than the
         * nodeId names, which is a misidentification, never a match. */
        if (rpc->nodeId != 0 && node->nodeId == rpc->nodeId) {
            return true;
        }
        if (rpc->src && rpc->src->nodeId != 0 &&
            node->nodeId == rpc->src->nodeId) {
            return true;
        }
    }
    return false;
}

/* The run's member the requester resolves to, by the identity rule
 * rpcNodesNameRequester applies (the source pointer, the frame's node
 * id, the source's node id; self excluded), or NULL. */
static const kraftNode *rpcRunMemberForRequester(vecPtr *nodes,
                                                 const kraftRpc *rpc) {
    if (!nodes) {
        return NULL;
    }
    const uint32_t n = vecPtrCount(nodes);
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(nodes, i, &raw) != VEC_OK || !raw) {
            continue;
        }
        const kraftNode *node = (const kraftNode *)raw;
        if (node->isOurself) {
            continue;
        }
        if (rpc->src && node == rpc->src) {
            return node;
        }
        if (rpc->nodeId != 0 && node->nodeId == rpc->nodeId) {
            return node;
        }
        if (rpc->src && rpc->src->nodeId != 0 &&
            node->nodeId == rpc->src->nodeId) {
            return node;
        }
    }
    return NULL;
}

bool kraftRpcRequesterIsLearnerMember(kraftState *state, const kraftRpc *rpc) {
    if (!state || !rpc || !state->self) {
        return false;
    }
    /* BOTH RUNS IN ONE SECTION, so a promotion round materialising
     * C_new is not read half-way: the member it promotes is a voter of
     * C_new the moment it is seated there. */
    kraftMembershipReadBegin(state);
    const kraftNode *inOld =
        rpcRunMemberForRequester(NODES_OLD_NODES(state), rpc);
    const kraftNode *inNew =
        rpcRunMemberForRequester(NODES_NEW_NODES(state), rpc);
    const bool voterSomewhere =
        (inOld && kraftNodeIsVoterIn(inOld, KRAFT_RUN_OLD)) ||
        (inNew && kraftNodeIsVoterIn(inNew, KRAFT_RUN_NEW));
    kraftMembershipReadEnd(state);
    return (inOld || inNew) && !voterSomewhere;
}

bool kraftRpcRequesterIsNonMemberAtBaseline(kraftState *state,
                                            const kraftRpc *rpc) {
    if (!state || !rpc || !state->self) {
        return false;
    }

    /* THE BASELINE GATE, and it is the whole false-positive argument.
     * A state holding an open joint window is mid-decision about who
     * its voters are: its NEW set may not yet name a node the round is
     * ADDING (a joiner campaigning inside that window is legitimate),
     * and its OLD set may already be superseded.  Only a BASELINE
     * configuration is a committed answer, and only for a requester
     * whose log does not run past it (rpcConfigurationDecidesBallot_),
     * which is exactly what makes the refusal actionable at the other
     * end; and the name it gives rides every refusal
     * (rpcBallotRefused_). */
    if (kraftOperatingUnderJointConsensusAny(state)) {
        return false;
    }

    /* An empty baseline knows nothing about anybody — an unattached or
     * not-yet-seeded group must never accuse a peer. */
    if (vecPtrCount(NODES_OLD_NODES(state)) == 0) {
        return false;
    }

    /* A requester we cannot identify at all is not accused: with no
     * src, no runId and no nodeId there is nothing to compare. */
    if (!rpc->src && rpc->runId == 0 && rpc->nodeId == 0) {
        return false;
    }

    if (rpcNodesNameRequester(NODES_OLD_NODES(state), rpc) ||
        rpcNodesNameRequester(NODES_NEW_NODES(state), rpc)) {
        return false;
    }

    return true;
}

/* A BALLOT IS JUDGED BY THE LOG.  Does this state's configuration decide
 * `rpc`'s ballot on membership grounds — the non-member arm and the
 * learner arm of both requests?  Only when the requester's advertised
 * last entry (`previousTerm`, `previousIndex`, its log's last entry in
 * both requests) is NOT newer than the entry this state's configuration
 * came from: then the requester holds no configuration newer than this
 * one, and this one's answer about it is current.  A requester whose
 * log runs past that entry may hold a configuration this state has not
 * seen — the one that names it a voter — so its ballot is judged on the
 * log like any other.  Raft's safety never consults a voter's
 * membership: the lift only lets more requesters reach the vote
 * binding, which still grants at most one candidate per term. */
static bool rpcConfigurationDecidesBallot_(const kraftState *state,
                                           const kraftRpc *rpc) {
    const kraftViewConfigEpoch last = {
        .term = rpc->previousTerm,
        .index = rpc->previousIndex,
    };
    return !kraftViewConfigEpochNewer(last, kraftStateViewConfigEpoch(state));
}

/* Raft's order on log entries (§5.4.1), applied to two configuration
 * epochs: the higher term is newer, and at an equal term the higher
 * index.  Two COMMITTED entries are ordered by it exactly as the one
 * committed lineage orders them, because a log's terms never decrease
 * along its indices. */
bool kraftViewConfigEpochNewer(const kraftViewConfigEpoch a,
                               const kraftViewConfigEpoch b) {
    if (a.term != b.term) {
        return a.term > b.term;
    }
    return a.index > b.index;
}

/* COMMITTED HERE: the commit index, or a CUT bound, which sits on a
 * committed applied index.  A SEAT's bound is a vote floor: it names
 * nobody.  The commit is seeded at boot from the embedder's applied
 * watermark (kraftStateApplySeedFromDurable), so a restarted member
 * attests no less than it applied.  The evidence's reading. */
static uint64_t rpcCommittedThrough_(kraftState *state) {
    const uint64_t commit = (uint64_t)kraftStateCommitIndexAcquire(state);
    kraftRpcUniqueIndex bound = 0;
    kraftSnapshotBoundShape shape = KRAFT_BOUND_SHAPE_NONE;
    kraftStateSnapshotBoundRead(state, &bound, NULL, &shape);
    if (shape == KRAFT_BOUND_SHAPE_CUT && (uint64_t)bound > commit) {
        return (uint64_t)bound;
    }
    return commit;
}

/* COVERED HERE: what this log need not place.  A SEAT holds no body at
 * or below its bound, and a requester there decides nothing from a name
 * it cannot place.  The commit index or the bound of either shape, the
 * larger; the requester's guard's reading. */
static uint64_t rpcCoveredThrough_(kraftState *state) {
    const uint64_t commit = (uint64_t)kraftStateCommitIndexAcquire(state);
    kraftRpcUniqueIndex bound = 0;
    kraftStateSnapshotBoundRead(state, &bound, NULL, NULL);
    return (uint64_t)bound > commit ? (uint64_t)bound : commit;
}

/* AN OLDER NAME DECIDES ONLY WHAT THIS LOG LACKS.  Every configuration
 * this state holds newer than an entry it lacks is one no leader can
 * commit: a log holding it would hold the committed entry (Log
 * Matching).  So a committed exclusion this log does not hold outranks
 * them, as a newer one does; an older one it holds is a refuser lagging
 * a round that re-admitted it, and decides nothing.  Read from the
 * published chain only, under logReadLock: an unfolded chain proves
 * nothing, and nothing at or below the commit or a bound of either
 * shape is lacked.  Folded, the pair read answers stated or not stated
 * and never reads the store; a failed read, possible only unfolded,
 * decides nothing. */
static bool rpcRequesterLacksEntry_(kraftState *state,
                                    const kraftViewConfigEpoch excluding) {
    if ((uint64_t)excluding.index <= rpcCoveredThrough_(state)) {
        return false;
    }
    pthread_mutex_lock(&state->logReadLock);
    const bool lacks =
        kraftLogChainFolded(state) &&
        kraftLogReadStatesPairLocked(state, excluding.index, excluding.term) ==
            KVIDX_ERROR_NOT_FOUND;
    pthread_mutex_unlock(&state->logReadLock);
    return lacks;
}

bool kraftStateExcludedByRefusal(kraftState *state,
                                 const kraftViewConfigEpoch excluding,
                                 const uint64_t excludingDigest,
                                 const kraftTerm committedTerm) {
    if (!state || !state->self ||
        (excluding.term == 0 && excluding.index == 0)) {
        return false;
    }
    /* A LOST DERIVATION DECIDES NO EXCLUSION: while either latch stands,
     * this state's epoch, digest and self naming are a fold its log may
     * not hold, so no refusal is judged against them; the self-retire
     * level and its open-END fold decide only after the release. */
    if (kraftStateLogDerivationLost(state)) {
        return false;
    }
    const kraftViewConfigEpoch own = kraftStateViewConfigEpoch(state);
    if (own.term == 0 && own.index == 0) {
        return false;
    }
    if (kraftViewConfigEpochNewer(excluding, own)) {
        return true;
    }
    /* A COMMITTED TERM ABOVE OUR OWN DECIDES: no configuration of an
     * older term can commit once the lineage holds a newer one, unless
     * the committed prefix holds it, and the refuser's view shows it does
     * not (INV-A-NEWER-COMMITTED-TERM-DECIDES).  Own is newer than the
     * name here, so the refuser's view names no configuration above it
     * through its committed-through, and a committed entry of a term
     * above own's places own off the lineage.  Strict: a pending own
     * reads at most its own term from every refuser. */
    if (excluding.term != own.term || excluding.index != own.index) {
        return committedTerm > own.term ||
               rpcRequesterLacksEntry_(state, excluding);
    }

    /* AN EQUAL EPOCH DECIDES ONLY ON THE REQUESTER'S OWN ENTRY.  The
     * refuser attested the entry committed (rpcCommittedExcludingEpoch_)
     * and stated the digest its epoch record kept there; an equal
     * recorded digest here names the same entry over the same prefix
     * (INV-A-LOG-POSITION-IS-ITS-PREFIX), so this state's own entry at
     * its epoch is the committed one.  A digest unstated on either side
     * proves nothing, and neither does a different one: two entries at
     * one pair arise only under a force quorum. */
    if (excludingDigest == 0 ||
        excludingDigest != state->viewConfigEpochDigest) {
        return false;
    }

    /* THE CONFIGURATION THAT ENTRY INSTALLS HERE must not name self.  An
     * open START decides nothing (its round may still be undone); the END
     * phase that entry opened installs C_new; a baseline is itself. */
    if (state->jointConsensusStartIndex != 0) {
        return false;
    }
    if (state->jointConsensusEndIndex != 0) {
        return state->jointConsensusEndIndex == excluding.index &&
               !kraftStateSelfIsInJointNew(state);
    }
    return !kraftStateSelfIsNamed(state);
}

/* THE EVIDENCE A NOT_A_MEMBER REFUSAL CARRIES: the epoch of this state's
 * configuration entry, when that entry is COMMITTED here, else (0, 0).
 *
 * Committed is read as "at or below the larger of the commit index and
 * a CUT bound" (rpcCommittedThrough_): every entry a CUT covers is
 * committed; a SEAT's bound is a vote floor and attests nothing, so a
 * seat at its bound, whose commit is 0 over an empty body, names nobody.
 * A baseline whose epoch is above both — a genesis or forced entry this
 * state appended and has not yet seen commit, or a seat's configuration
 * — is one a later leader may still truncate or no commit proved, so it
 * carries nothing, and the requester decides nothing from it.
 *
 * WITH ITS DIGEST: the entry the epoch names is stated as one log
 * position, its digest the one this state's epoch record kept beside the
 * pair (viewConfigEpochDigest) — never read from the chain, which a cut
 * past the entry no longer holds.  0 where the record states none, and
 * with the (0, 0) epoch.
 *
 * WITH THE COMMITTED TERM: the term of this state's entry at its
 * committed-through, read ONCE with the gate's own reading of
 * rpcCommittedThrough_, so the epoch and the term are one instant on
 * the owner.  It rides `leaderCommit` on the named reply (kraft.h, the
 * field's per-command list) and lets the requester see the committed
 * lineage pass a configuration of an older term it holds
 * (INV-A-NEWER-COMMITTED-TERM-DECIDES).  0 beside the (0, 0) epoch, and
 * when the read answers anything but KVIDX_OK or the chain is unfolded:
 * the folded gate is a conservative choice, not a proof step (an
 * unfolded success would state the store's pair, which is committed
 * too), and 0 decides nothing at the requester.  At a CUT bound the
 * read answers the bound's own recorded term, which is committed.
 *
 * Called by the refusal sink only, after kraftRpcRequesterIsNonMember-
 * AtBaseline answered true for `rpc`; the assertion below is that
 * predicate's own conclusion restated where the evidence is attached. */
typedef struct rpcExcludingEntry_ {
    kraftViewConfigEpoch epoch;
    uint64_t digest;
    kraftTerm committedTerm;
} rpcExcludingEntry_;

static rpcExcludingEntry_ rpcCommittedExcludingEpoch_(kraftState *state,
                                                      const kraftRpc *rpc) {
    /* A SEAT ATTACHES (0, 0) WHATEVER IT NAMES, and a refuser whose
     * configuration still names the requester never accuses.  A seat at
     * its snapshot bound holds the END that removed THIS node, a frozen
     * past: its bound is a vote floor, never a commit.  When that END
     * still names the requester, the requester was removed AFTER this
     * node, so the seat refuses on log currency alone (the bound is its
     * last entry in rpcLogReadIsEqualOrGreaterThanSelf), never
     * NOT_A_MEMBER. */
    assert(!rpcNodesNameRequester(NODES_OLD_NODES(state), rpc) &&
           !rpcNodesNameRequester(NODES_NEW_NODES(state), rpc));
    (void)rpc;

    const uint64_t through = rpcCommittedThrough_(state);
    const kraftViewConfigEpoch epoch = kraftStateViewConfigEpoch(state);
    if (epoch.index == 0 || (uint64_t)epoch.index > through) {
        return (rpcExcludingEntry_){0};
    }
    kraftTerm committedTerm = 0;
    pthread_mutex_lock(&state->logReadLock);
    if (kraftLogChainFolded(state)) {
        kraftTerm t = 0;
        uint64_t d = 0;
        if (kraftLogReadPositionAtLocked(state, (kraftRpcUniqueIndex)through,
                                         &t, &d) == KVIDX_OK) {
            committedTerm = t;
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    return (rpcExcludingEntry_){
        .epoch = epoch,
        .digest = kraftStateViewConfigEpochDigest(state),
        .committedTerm = committedTerm,
    };
}

static void rpcReplyNoBody_(kraftState *state, kraftRpcCmd cmd, kraftRpc *rpc,
                            const rpcExcludingEntry_ *named);

/* THE NAME OF A REFUSAL, DECIDED ONCE.  Every refusal of a ballot returns
 * through here, and its name is membership's alone.  A requester this
 * state's baseline does not name is answered NOT_A_MEMBER with the
 * evidence epoch, whichever arm decided the verdict, so a removed node
 * learns it left while a leader lives.  A member's refusal is the plain
 * denial.  The verdict is the caller's, counted by the arm that took it;
 * a grant never comes here.
 *
 * `nonMember` is the receiver's one read of
 * kraftRpcRequesterIsNonMemberAtBaseline for this request.  `verdict` is
 * the arm's status, read only for a member's RequestVote: its
 * REJECTED_VOTE_*, sent as the error reply, the receiver answering false.
 * A pre-vote arm passes OK, since its anonymous refusal is the DENIED
 * reply with status OK (the receiver answering true), and so does the
 * membership arm, which refuses only a requester the sink names.  A
 * named refusal answers OK and true for both requests.  While this state's
 * log derivation is lost the sink sends nothing and answers false. */
static bool rpcBallotRefused_(kraftState *state, kraftRpc *rpc,
                              kraftRpcStatus *status, const bool nonMember,
                              const kraftRpcStatus verdict) {
    const bool vote = rpc->cmd == KRAFT_RPC_REQUEST_VOTE;
    assert(vote || rpc->cmd == KRAFT_RPC_REQUEST_PREVOTE);
    assert(vote || verdict == KRAFT_RPC_STATUS_OK);
    /* A LOST DERIVATION ANSWERS NO BALLOT (kraftStateLogDerivationLost):
     * this state's configuration, epoch and digest may be a fold its log
     * does not hold, so it names no one NOT_A_MEMBER and sends no verdict
     * at all — no reply, as the receivers' own withhold above answers
     * false.  The single gate of both receivers' one exit; the requester
     * reads the silence as a crashed voter's. */
    if (kraftStateLogDerivationLost(state)) {
        return false;
    }
    if (nonMember) {
        const rpcExcludingEntry_ named =
            rpcCommittedExcludingEpoch_(state, rpc);
        rpcReplyNoBody_(
            state,
            (kraftRpcCmd)(vote ? KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER
                               : KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER),
            rpc, &named);
        *status = KRAFT_RPC_STATUS_OK;
        return true;
    }
    if (!vote) {
        *status = KRAFT_RPC_STATUS_OK;
        kraftRpcReplyNoBody(state, KRAFT_RPC_PREVOTE_REPLY_DENIED, rpc);
        return true;
    }
    assert(verdict != KRAFT_RPC_STATUS_OK);
    *status = verdict;
    kraftRpcReplyError(state, verdict, rpc, 0);
    return false;
}

/* THE ELECTION RESTRICTION'S ONE COMPARISON (Raft §5.4.1): is a log whose
 * last entry is (`index`, `term`) at least as up-to-date as one whose last
 * entry is (`otherIndex`, `otherTerm`)?  TERM FIRST: the later last term
 * is the more up-to-date log, and only on an equal last term does the
 * longer log win, so a longer log of an older term is behind.  Pure.  The
 * vote grant, the forced electorate's denial report and the TimeoutNow
 * arm all read it, so a target declines an invitation exactly when its
 * inviter would deny that target's vote. */
static bool rpcLogPairAtLeast_(const kraftRpcUniqueIndex index,
                               const kraftTerm term,
                               const kraftRpcUniqueIndex otherIndex,
                               const kraftTerm otherTerm) {
    return term > otherTerm || (term == otherTerm && index >= otherIndex);
}

/* THE HELD POSITIONS' DENIAL, named once per candidate term: a ballot this
 * voter's log alone would grant is denied because the state stands for a
 * position the embedder holds (kraftStateHoldPosition), or acknowledged
 * one its log no longer holds (the acknowledged floor), above the
 * candidate's last entry or at an unstated term.  Every pair is named, so
 * a group that elects nobody while a member holds a position no surviving
 * log holds says why. */
static void rpcHeldPositionDenialNamed_(kraftState *state,
                                        const kraftRpc *rpc) {
    if (state->heldDenialTerm == rpc->term) {
        return;
    }
    state->heldDenialTerm = rpc->term;
    kraftLogLine(
        "[KRAFT] HELD POSITION group=%" PRIu64 " node=%" PRIu64
        ": the ballot of node %" PRIu64 " at term %" PRIu64
        " (last entry %" PRIu64 ",%" PRIu64 ") is denied — this "
        "state stands for (%" PRIu64 ",%" PRIu64 ")%s and "
        "acknowledged (%" PRIu64 ",%" PRIu64 "), which its log "
        "does not hold yet; a candidate whose log holds them is "
        "granted\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)rpc->nodeId, (uint64_t)rpc->term,
        (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm,
        (uint64_t)state->heldIndex, (uint64_t)state->heldTerm,
        state->heldIndex != 0 && state->heldTerm == 0 ? " at an unstated term"
                                                      : "",
        (uint64_t)state->ackFloorIndex, (uint64_t)state->ackFloorTerm);
}

/* THE VOTE'S LOG VERDICT: GRANT when the candidate's last entry is at
 * least this voter's, DENY when this voter's log is more up-to-date, and
 * UNREAD when this voter's own last entry could not be read — never a
 * grant: a voter whose tail is unknown cannot prove the candidate holds
 * what it holds (Leader Completeness), so UNREAD is denied, through the
 * sink, without moving either log-not-current counter (that counter says
 * "this voter's log is ahead", which a failed read never shows). */
typedef enum rpcLogCurrency_ {
    RPC_LOG_CURRENCY_GRANT = 0,
    RPC_LOG_CURRENCY_DENY,
    RPC_LOG_CURRENCY_UNREAD,
} rpcLogCurrency_;

[[nodiscard]] static rpcLogCurrency_
rpcLogReadIsEqualOrGreaterThanSelf(kraftState *state, const kraftRpc *rpc) {
    /* "RPC includes information about the candidate's log,
     * and the voter denies its vote if its own log is more
     * up-to-date than that of the candidate." */

    /* "Raft determines which of two logs is more up-to-date by comparing the
     * index and term of the last entries in the logs. If the logs have last
     * entries with different terms, then the log with the later term is more
     * up-to-date. If the logs end with the same term, then whichever log is
     * longer is more up-to-date." */

    /* CRITICAL: Query ACTUAL log state, not the restated log tail.
     * Bug fix: Previously this function compared against
     * the restated log tail, a cached value that can
     * become stale after operations like log truncation, crash recovery, or
     * network partitions. Using a stale restated tail causes voters to
     * incorrectly grant votes to candidates with less complete logs, violating
     * Leader Completeness (Raft Safety Property #4).
     *
     * Fix: Query the actual log directly to get fresh index/term values.
     *
     * THE SNAPSHOT BOUND IS THE LOG'S LAST ENTRY WHEN THE BODY DOES NOT
     * PASS IT (kraftStateReadLastLogEntry; Raft §7: the last entry a log holds
     * includes the one its snapshot covers).  A forgotten seat keeps its
     * removing configuration's (index, term) as its bound over an EMPTY
     * body, and a cut or installed member may hold nothing above its
     * bound; read from the body alone either would answer (0, 0) and
     * grant any candidate at a higher term — the stale founder's campaign
     * that committed a second lineage.  With the bound it answers what its
     * log covers, so a candidate older than that is denied here even when
     * the NOT_A_MEMBER arm does not decide it.  The candidate's own
     * advertisement reads the same helper (rpcCandidate.c), so the two
     * sides of the comparison are one rule.  Serves the grant and the
     * pre-vote alike. */
    kraftRpcUniqueIndex selfLastIndex = 0;
    kraftTerm selfLastTerm = 0;
    const kvidxError selfRead =
        kraftStateReadLastLogEntry(state, &selfLastIndex, &selfLastTerm);
    if (selfRead != KVIDX_OK) {
        D("  -> UNREAD: self's last entry did not read (%s); no grant",
          kvidxErrorString(selfRead));
        return RPC_LOG_CURRENCY_UNREAD;
    }

    D("LOG COMPARISON: candidate[term=%" PRIu64 ", index=%" PRIu64
      "] vs self[term=%" PRIu64 ", index=%" PRIu64
      "] (actualLog vs cached[term=%" PRIu64 ", index=%" PRIu64 "])",
      rpc->previousTerm, rpc->previousIndex, selfLastTerm, selfLastIndex,
      kraftNodeCurrentTermRelaxed(state->self),
      kraftNodeCurrentIndexRelaxed(state->self));

    /* THE HELD POSITIONS VOTE AS THE LOG'S LAST ENTRY (kraft.h,
     * kraftState.heldIndex and .ackFloorIndex): this state stands for a
     * position the embedder holds, or acknowledged one its log no longer
     * holds, so a candidate below either by §5.4.1's order — the later
     * last term first, then the longer log (rpcLogPairAtLeast_) — is
     * denied: its log may lack an entry only that position's lineage
     * holds.  An unstated held term (0) can be shown held by no candidate:
     * every ballot is denied.  The floor's term is always stated.  Serves
     * the grant and the pre-vote alike. */
    const bool belowHeld =
        state->heldIndex != 0 &&
        (state->heldTerm == 0 ||
         !rpcLogPairAtLeast_(rpc->previousIndex, rpc->previousTerm,
                             state->heldIndex, state->heldTerm));
    const bool belowFloor =
        state->ackFloorIndex != 0 &&
        !rpcLogPairAtLeast_(rpc->previousIndex, rpc->previousTerm,
                            state->ackFloorIndex, state->ackFloorTerm);
    if (belowHeld || belowFloor) {
        rpcHeldPositionDenialNamed_(state, rpc);
        D("  -> DENY: the candidate's last entry is below a held position");
        return RPC_LOG_CURRENCY_DENY;
    }

    if (rpcLogPairAtLeast_(rpc->previousIndex, rpc->previousTerm, selfLastIndex,
                           selfLastTerm)) {
        D("  -> GRANT: the candidate's last entry is at least self's (a "
          "later last term, or the same term and an index at least self's)");
        return RPC_LOG_CURRENCY_GRANT;
    }

    D("  -> DENY: self log is more up-to-date");
    return RPC_LOG_CURRENCY_DENY;
}

/* IS A TimeoutNow'S JUDGEMENT AHEAD OF THIS LOG?  The invitation carries
 * the inviter's last log entry as `previousIndex`/`previousTerm`
 * (sendTimeoutNow); this log's own last entry is read through the helper
 * both vote sides read, and the frame is ahead exactly when the inviter,
 * as a voter, would deny this node's vote.  True is named on the log with
 * both pairs, once per frame (the inviter's re-sends are spaced by an
 * election timeout). */
static bool rpcTimeoutNowJudgementAhead_(kraftState *state,
                                         const kraftRpc *rpc) {
    kraftRpcUniqueIndex selfLastIndex = 0;
    kraftTerm selfLastTerm = 0;
    const kvidxError selfRead =
        kraftStateReadLastLogEntry(state, &selfLastIndex, &selfLastTerm);
    if (selfRead != KVIDX_OK) {
        /* This log's last entry did not read: whether it holds what the
         * inviter credited is unknown, so the invitation is declined on
         * the return leg and the inviter keeps leading. */
        kraftLogLine("[KRAFT-TRANSFER] TimeoutNow DECLINED: this log's last "
                     "entry could not be read (%s) — declined on the return "
                     "leg, no campaign\n",
                     kvidxErrorString(selfRead));
        return true;
    }
    if (rpcLogPairAtLeast_(selfLastIndex, selfLastTerm, rpc->previousIndex,
                           rpc->previousTerm)) {
        return false;
    }
    kraftLogLine("[KRAFT-TRANSFER] TimeoutNow DECLINED: this log's last "
                 "entry (index %" PRIu64 ", term %" PRIu64
                 ") is behind the inviter's (index %" PRIu64 ", term %" PRIu64
                 ") the invitation was judged at — the entries the "
                 "inviter credited are not here (a restart with a shorter "
                 "log, or an acknowledgement of entries never held); "
                 "declined on the return leg, no campaign\n",
                 (uint64_t)selfLastIndex, (uint64_t)selfLastTerm,
                 (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm);
    return true;
}

/* A TimeoutNow REFUSED, answered on the return leg: the shared refusal
 * count, then a STRUCTURAL decline to the inviter at the invitation's
 * term (the one disposition a target sends; the inviter ends the episode
 * and lifts its freeze).  Every refusal arm that can answer goes
 * through here; each arm's own count and log line stay at the arm. */
static void rpcTimeoutNowDeclineStructural_(kraftState *state,
                                            const kraftRpc *rpc) {
    kraftNoteTimeoutNowRefused();
    kraftSendTimeoutNowDeclined(state, (uint64_t)rpc->nodeId,
                                (uint64_t)rpc->term,
                                KRAFT_TIMEOUT_NOW_DECLINE_STRUCTURAL);
}

/* All roles are capable of voting */
static bool allowVote(kraftState *state, const kraftRpc *rpc) {
    /* If we already voted in this term *and* the matching vote isn't
     * for this requesting client, deny vote. */
    /* "Receiver implementation:
     * 1. Reply false if term < currentTerm (§5.1)
     * 2. If votedFor is null or candidateId, and candidate's log is at
     * least as up-to-date as receiver's log, grant vote (§5.2, §5.4)" */

    /* If requested vote is from the past, ignore. */
    if (rpc->term < kraftNodeTermRelaxed(state->self)) {
        D("ALLOW_VOTE: NO - rpc term %" PRIu64 " < self term %" PRIu64,
          rpc->term, kraftNodeTermRelaxed(state->self));
        return false;
    }

    /* If already voted this term for *another* node, don't allow other vote.
     * NOTE: votedFor == 0 means "haven't voted yet" (equivalent to null),
     * so we must check for that case explicitly. */
    if (rpc->term == kraftNodeTermRelaxed(state->self) &&
        KRAFT_VOTED_FOR(state) != 0 &&          /* Have voted for someone */
        rpc->runId != KRAFT_VOTED_FOR(state)) { /* Not the same candidate */
        D("ALLOW_VOTE: NO - already voted in term %" PRIu64
          " for runId %" PRIu64 " (not %" PRIu64 ")",
          kraftNodeTermRelaxed(state->self), KRAFT_VOTED_FOR(state),
          rpc->runId);
        return false;
    }

    D("ALLOW_VOTE: YES - term %" PRIu64, rpc->term);
    return true;
}

/* All roles reply to RequestVote RPC */
bool kraftRpcProcessRequestVote(kraftState *state, kraftRpc *rpc,
                                kraftRpcStatus *status) {
    KRAFT_VOTE_TRACE(
        "RV-RECV self=%" PRIu64 " from=%" PRIu64 " rpc_term=%" PRIu64
        " self_term=%" PRIu64 " votedFor=%" PRIu64 " role=%d src=%p",
        (uint64_t)state->self->runId, (uint64_t)rpc->runId, (uint64_t)rpc->term,
        (uint64_t)kraftNodeTermRelaxed(state->self),
        (uint64_t)KRAFT_VOTED_FOR(state),
        (int)kraftNodeRoleRelaxed(state->self), (void *)rpc->src);
    /* CRITICAL (Raft §5.1): "If RPC request or response contains term T >
     * currentTerm: set currentTerm = T, convert to follower (§5.1)" This MUST
     * happen BEFORE any other processing to maintain safety invariants.
     *
     * Bug fix: The previous code checked kraftHasLeader() before updating term,
     * which violated Raft's term update rule and caused Leader Completeness
     * violations. Nodes would stay stuck in old terms when they had a leader,
     * preventing them from participating in new elections. */
    if (rpc->term > kraftNodeTermRelaxed(state->self)) {
        D("RequestVote from higher term %" PRIu64 " > %" PRIu64
          " - updating term and converting to follower",
          rpc->term, kraftNodeTermRelaxed(state->self));
        /* THE ADOPTION IS A BINDING (kraft.h, the vote binding): it
         * moves `term`, clears `votedFor` and makes the pair durable as
         * ONE act of the state's owner — the grant below and the
         * campaign are the same thread's acts, so program order makes
         * the binding one act.
         *
         * THE LEADER POINTER IS CLEARED FIRST, before the term's release
         * store — the same leader hygiene as the AE-path adoption: the
         * old term's leader is invalid for the new term, NULL until the
         * new leader's first AppendEntries restamps.  In this order a
         * reader on another thread that acquires the new term also sees
         * the clear, so it never pairs the new term with the old leader;
         * the pairing it can see instead, the old term with no leader, is
         * the campaign's own (cleared before its term store) and every
         * same-term step-down's. */
        state->leader = NULL;
        kraftNodeTermStore(state->self, rpc->term);
        KRAFT_VOTED_FOR(state) = 0; /* Clear vote when term changes */
        /* Through the single step-down funnel: role, transfer marker AND
         * timers.  This site used to assign the role directly and leave
         * the timers alone, and it is the WORST place to do that — a
         * RequestVote returns from this function long before the
         * dispatcher's timer-arm site, so a leader deposed here became a
         * follower with its election and backoff slots still STOPPED
         * from promotion and no code path left that would arm them. */
        kraftStepDownToFollower(state);
        /* Raft Figure 2: the adopted term is persistent state and must
         * be on stable storage before we respond to this RPC.  On a
         * store failure, drop the request unanswered — the candidate
         * retries, and we have not yet voted or replied under the
         * unpersisted term. */
        if (!kraftStatePersistTermVote(state)) {
            return false;
        }
        /* Same adoption edge as the AppendEntries path: resolve the
         * embedder's older-term commit awaiters before anything can
         * proceed under the new term (hook contract in kraft.h). */
        if (state->internals.election.on_term_adopted) {
            state->internals.election.on_term_adopted(state, rpc->term);
        }
    }

    /* THE NAME, READ ONCE (rpcBallotRefused_): after §5.1's adoption,
     * which moves term and role only, and before every refusing arm, each
     * of which returns through the sink with it. */
    const bool nonMember = kraftRpcRequesterIsNonMemberAtBaseline(state, rpc);

    /* A LOST DERIVATION WITHHOLDS EVERY BALLOT, grant and refusal alike,
     * before any arm counts or decides: the sink answers nothing while it
     * stands, and this is the same refusal read earlier. */
    if (kraftStateLogDerivationLost(state)) {
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    /* A LEARNER MEMBER (Ongaro §4.2.1) — after §5.1's adoption, which
     * stays unconditional, and BEFORE the non-member arm: a member of
     * this configuration whose role is LEARNER in every run that names
     * it.  It receives the log and never votes, so it never leads;
     * refused by its ROLE, anonymously, because it has not left the
     * group and NOT_A_MEMBER would feed its self-retire level a wrong
     * diagnosis.  Ahead of the log-currency arm because a learner
     * holding a full log would otherwise win the grant.  Declining to
     * grant can never elect a wrong leader.
     *
     * A LEARNER, REFUSED BY ITS ROLE ONLY WHERE THIS CONFIGURATION IS
     * PROVABLY CURRENT: a requester whose log runs past our
     * configuration's entry may hold the promotion we have not seen.
     * Past it the ballot is judged on the log; the requester's own
     * learner rule still keeps it from campaigning while its newest
     * configuration names it a learner. */
    if (kraftRpcRequesterIsLearnerMember(state, rpc) &&
        rpcConfigurationDecidesBallot_(state, rpc)) {
        D("DENYING VOTE: requester (runId=%" PRIu64 " nodeId=%" PRIu64
          ") is a learner member of this configuration",
          (uint64_t)rpc->runId, (uint64_t)rpc->nodeId);
        kraftNoteVoteRefusedLearner();
        /* `nonMember` is false here: a run names the learner. */
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_REJECTED_VOTE_LEARNER);
    }

    /* NOT A MEMBER (Ongaro §4.2.3) — after §5.1's adoption, which is
     * unconditional, and before every other arm.
     *
     * A campaign from a node our BASELINE configuration does not name
     * cannot be answered on log currency: whatever its log holds, it is
     * not part of the electorate this node's committed configuration
     * describes.  Say so by name rather than denying anonymously, so
     * the requester's embedder can tell "you lost this round" from "you
     * are not in this group any more" — the two look identical through
     * an ordinary DENIED and only the second is permanent.
     *
     * NOT A MEMBER DECIDES THE VERDICT ONLY WHERE THIS CONFIGURATION IS
     * PROVABLY CURRENT: the requester's last entry is not newer than the
     * entry this configuration came from, so it holds no configuration
     * newer than ours, and ours does not name it.  A requester whose log
     * runs past that entry may hold one we have not seen; its ballot is
     * judged by the arms below like any other, and the sink still names
     * whichever of them refuses it, with the evidence epoch, so a removed
     * requester learns it left.
     *
     * Nothing about our configuration moves here.  This is a REPLY. */
    if (nonMember && rpcConfigurationDecidesBallot_(state, rpc)) {
        D("DENYING VOTE: requester (runId=%" PRIu64 " nodeId=%" PRIu64
          ") is in neither voter set of our baseline configuration",
          (uint64_t)rpc->runId, (uint64_t)rpc->nodeId);
        kraftNoteVoteRefusedNonMember();
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    /* ANNOUNCED PAUSE — after §5.1's adoption, which is unconditional
     * and stays so: adopting a higher term is passive and is what keeps
     * a paused node's replies honest.
     *
     * A node whose embedder stood it down WITHHOLDS ITS VOTE.  It is
     * REJECTED rather than dropped, because a refusal is CONTACT and
     * silence is not: the candidate learns its answer now instead of
     * waiting out its own election timeout, and this node's peers keep
     * reading it as alive.  Declining to grant is unconditionally
     * Raft-safe — it can never elect a WRONG leader, only decline to
     * elect this one. */
    if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
        D("DENYING VOTE: this node has ANNOUNCED participation PAUSED "
          "(term %" PRIu64 ")",
          (uint64_t)kraftNodeTermRelaxed(state->self));
        kraftNoteParticipationPausedVoteRefused();
        return rpcBallotRefused_(
            state, rpc, status, nonMember,
            KRAFT_RPC_STATUS_REJECTED_VOTE_PARTICIPATION_PAUSED);
    }

    /* "Each server will vote for at most one candidate in a given term, on a
     * first-come-first-served basis
     * (note: Section 5.4 adds an additional restriction on votes)." */

    /* "Reply false if term < currentTerm (§5.1)" */
    if (rpc->term < kraftNodeTermRelaxed(state->self)) {
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_REJECTED_VOTE_TERM_TOO_OLD);
    }

    if (rpc->src && rpc->src->client) {
        D("Vote request from " FMTIPPORT, ipport(rpc->src));
    } else {
        D("Vote request from <node without client: src=%p>", (void *)rpc->src);
    }
    /* ── THE VOTE BINDING, ONE ACT (kraft.h, the vote binding) ───────
     *
     * Test, log-currency compare, bind and persist are ONE act of the
     * state's owner: the frame that carries this request and the
     * campaign that could self-vote at the same term are the same
     * thread's acts, so no binding can interleave between the test and
     * the durable write. */

    /* "If votedFor is null or candidateId, and candidate's log is at
     * least as up-to-date as receiver's log, grant vote (§5.2, §5.4)" */
    if (allowVote(state, rpc)) {
        const rpcLogCurrency_ currency =
            rpcLogReadIsEqualOrGreaterThanSelf(state, rpc);
        if (currency == RPC_LOG_CURRENCY_UNREAD) {
            /* This voter's tail did not read: denied as every currency
             * denial is, moving no log-not-current counter. */
            return rpcBallotRefused_(
                state, rpc, status, nonMember,
                KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT);
        }
        if (currency == RPC_LOG_CURRENCY_GRANT) {
            /* A GRANT BY §5.4.1 IS A GRANT OVER AN ELECTED TERM.  Every
             * entry's term is one an election gave (a forced
             * configuration is written by the winner of its term, rpc.h),
             * so a candidate whose last term is higher holds every entry
             * this voter committed (Leader Completeness) — a commit index
             * above the candidate's last index is not a risk to diagnose
             * here. */

            /* Record who we voted for to prevent multiple votes (§5.2) */
            KRAFT_VOTED_FOR(state) = rpc->runId;
            /* AND WHEN — Figure 2's election timeout restarts at this
             * grant.  The conversion reads this stamp in the owner's
             * program order (kraftVoteGrantOwesTimeout), so the restart
             * the grant owes its candidate cannot be lost. */
            KRAFT_VOTE(state).voteGrantedAtMs = kraftStateStampMs(state);

            /* Persist-then-reply (Raft Figure 2): the grant must be on
             * stable storage BEFORE the reply leaves this node.  A
             * granted-but-unpersisted vote is the restart double-vote
             * hole: this voter reboots with a zeroed votedFor and
             * grants the same term to a second candidate — two leaders
             * in one term committing different entries at the same
             * (term, index).  On persist failure: revert the in-memory
             * grant and stay silent; a lost reply is a handled Raft
             * case (the candidate retries or the election times out). */
            if (!kraftStatePersistTermVote(state)) {
                KRAFT_VOTED_FOR(state) = 0;
                return false;
            }

            /* Figure 2, "Rules for Servers / Followers": the election
             * timeout is restarted on receiving AppendEntries from the
             * current leader OR ON GRANTING A VOTE TO A CANDIDATE.  Only
             * the first half existed here, and the missing half is a
             * split-vote engine rather than a nicety: a voter that grants
             * at term T and then times out microseconds later campaigns
             * at T+1, which strands the candidate it just endorsed
             * (T < T+1, so the grant it is still collecting can no
             * longer win) and forces another round.  Under transfer
             * churn — where several voters' election timers are already
             * bunched inside one timeout window by a common step-down —
             * this converts nearly every election into at least two.
             *
             * Restarting here is also what makes the grant MEAN
             * something: having voted for a candidate, we owe it one
             * full election timeout to finish winning. */
            state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_AGAIN);
            kraftNoteElectionTimerRearmedOnGrant();

            if (rpc->src && rpc->src->client) {
                D("GRANTING VOTE TO " FMTIPPORT " FOR TERM [%" PRIu64 "]",
                  ipport(rpc->src), kraftNodeTermRelaxed(state->self));
            } else {
                D("GRANTING VOTE TO <node without client: src=%p> FOR TERM "
                  "[%" PRIu64 "]",
                  (void *)rpc->src, kraftNodeTermRelaxed(state->self));
            }
            KRAFT_VOTE_TRACE("RV-GRANT-SEND self=%" PRIu64 " to=%" PRIu64
                             " term=%" PRIu64 " src=%p",
                             (uint64_t)state->self->runId, (uint64_t)rpc->runId,
                             (uint64_t)kraftNodeTermRelaxed(state->self),
                             (void *)rpc->src);
            kraftNoteElectionVoteGranted();
            kraftOKReply(KRAFT_RPC_VOTE_REPLY_GRANTED);
        } else {
            /* COUNTED: this is the refusal that decides a group whose
             * only up-to-date member is not the one campaigning, and the
             * requester's higher term was already adopted above, so it
             * is the one reading that says "received, adopted, refused
             * on the log" rather than "never received". */
            kraftNoteVoteRefusedLogNotCurrent();
            if (rpc->src && rpc->src->client) {
                D("DENYING VOTE TO " FMTIPPORT, ipport(rpc->src));
            } else {
                D("DENYING VOTE TO <node without client: src=%p>",
                  (void *)rpc->src);
            }
            return rpcBallotRefused_(
                state, rpc, status, nonMember,
                KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT);
        }
    } else {
        /* Double-vote fork tripwire: this refusal is attributable to
         * the DURABLE record exactly when the binding vote survived a
         * restart (boot-restored provenance), the request is for the
         * SAME term, and the rival is a DIFFERENT candidate — the
         * precise schedule where a volatile votedFor would have
         * re-granted and elected two leaders in one term. */
        if (KRAFT_VOTE(state).votedForFromBootRestore &&
            rpc->term == kraftNodeTermRelaxed(state->self) &&
            KRAFT_VOTED_FOR(state) != 0 &&
            rpc->runId != KRAFT_VOTED_FOR(state)) {
            atomic_fetch_add_explicit(
                &KRAFT_VOTE(state).votesRefusedByDurableRecord, 1,
                memory_order_relaxed);
            kraftLogLine("[KRAFT-INTEGRITY] vote REFUSED by durable record: "
                         "term=%" PRIu64 " already granted to runId=%" PRIu64
                         " (restored at boot); refusing rival runId=%" PRIu64
                         " — the restart double-vote fork this record "
                         "exists to prevent\n",
                         (uint64_t)kraftNodeTermRelaxed(state->self),
                         (uint64_t)KRAFT_VOTED_FOR(state),
                         (uint64_t)rpc->runId);
        }
        KRAFT_VOTE_TRACE("RV-ALREADY-VOTED self=%" PRIu64 " from=%" PRIu64
                         " term=%" PRIu64 " votedFor=%" PRIu64,
                         (uint64_t)state->self->runId, (uint64_t)rpc->runId,
                         (uint64_t)rpc->term, (uint64_t)KRAFT_VOTED_FOR(state));
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_REJECTED_VOTE_ALREADY_VOTED);
    }
}

/* Pre-Vote Request Processing (Raft thesis §9.6)
 *
 * KEY DIFFERENCES from regular RequestVote:
 * 1. Does NOT update term
 * 2. Does NOT update votedFor
 * 3. Grants pre-vote if candidate's log is up-to-date
 * 4. Can grant pre-vote even if already voted in current term
 *
 * This prevents disruption from partitioned nodes while still
 * allowing them to check if they could win an election.
 */
bool kraftRpcProcessRequestPreVote(kraftState *state, kraftRpc *rpc,
                                   kraftRpcStatus *status) {
    /* Per Raft thesis §9.6: Only deny pre-vote if we have a leader AND
     * we've heard from them within the MINIMUM election timeout.
     *
     * The thesis specifically says "within the minimum election timeout"
     * not the maximum. This allows pre-votes to succeed more quickly
     * after leader failure, while still preventing disruption when a
     * leader is actively sending heartbeats. */
    /* THE CLOCK IS CONTACT FRESHNESS, NOT A LEADER POINTER.
     *
     * This gate used to be guarded by `kraftHasLeader(state) &&
     * state->leader->lastContact > 0`, and kraftRpcProcess NULLs
     * `state->leader` on EVERY term adoption — so during a term storm,
     * the one condition §9.6's refusal exists to damp, the guard was
     * false and the entire refusal was skipped.  Peers then granted
     * pre-votes to any up-to-date log while a healthy leader was
     * heartbeating, letting a disruptive server inflate the term
     * without bound (measured: a voter campaigning at term 134 against
     * a live leader at 113, whose AppendEntries the campaigner then
     * rejected as stale — a self-sustaining storm).
     *
     * `state->lastLeaderContactMs` is stamped whenever an AppendEntries
     * arrives at our own term (and by our own heartbeat send while we
     * lead), so it survives the adoption that clears the pointer and
     * states the fact §9.6 asks about: "have I heard from a current-term
     * leader recently". */

    /* A LEADER IS ITS OWN PROOF, and this arm is the one that decides
     * whether §9.6 damps anything at all.
     *
     * The freshness test below reads `lastLeaderContactMs`, which the
     * dispatcher stamps only on the `!IS_LEADER` branch — so while a
     * node LEADS, its own contact clock ages without bound and the
     * freshness arm always fell through to a grant.  The consequence is
     * structural, not statistical: in a 3-voter group a disruptor needs
     * exactly ONE peer grant to clear the pre-vote gate, and the sitting
     * leader — the node holding the strongest possible evidence that a
     * current-term leader is alive — was a guaranteed grant.  §9.6's
     * entire damping was therefore defeated by the single voter it was
     * most obviously meant to enlist, and every disruptive pre-vote
     * round succeeded, converted to a real election, and deposed the
     * leader that had just endorsed it.
     *
     * Refuse unconditionally while we lead.  This is not a heuristic:
     * "I have heard from a current leader within the minimum election
     * timeout" is trivially true of a node that IS the current leader.
     * It does not block coordinated failover — §3.10's TimeoutNow
     * bypasses the pre-vote round entirely, by design — and it does not
     * strand a superseded leader, because a real RequestVote (which,
     * unlike a pre-vote, DOES carry §5.1 adoption) deposes us the
     * moment any peer campaigns at a higher term. */
    /* NOT A MEMBER (Ongaro §4.2.3) — the NAME of every refusal, and the
     * VERDICT ahead of the §9.6 dampers where this configuration is
     * provably current, because it answers a different question.  The
     * dampers say "not now"; this says "not you, and not ever under
     * this configuration".  A node in neither of our voter sets could,
     * until this arm existed, be GRANTED a pre-vote on log currency
     * alone — the disruptive-server hole — and a node that has been
     * REMOVED from a group has no other way to learn it left once the
     * leader's one catch-up and GOAWAY have gone to a dead socket.
     *
     * THE NAME IS READ ONCE, below, and every refusing arm returns
     * through the sink with it (rpcBallotRefused_), so a dampers', the
     * term's or the log's refusal of a non-member is named too: a
     * removed node learns it left while a leader lives.  The membership
     * arm itself decides only where the requester's log does not run
     * past this configuration's entry.
     *
     * Authored only from a BASELINE configuration: see the predicate's
     * contract for why a mid-round responder must never accuse.
     *
     * PRECEDED BY THE LEARNER ARM, for the RequestVote twin's reason:
     * a learner member must not reach the dampers and the log-currency
     * grant below it.  Pre-vote carries no term adoption, so this arm
     * stops the probe before any term moves. */
    const bool nonMember = kraftRpcRequesterIsNonMemberAtBaseline(state, rpc);

    /* A LOST DERIVATION WITHHOLDS EVERY BALLOT: the RequestVote twin's
     * gate, before any arm counts or decides. */
    if (kraftStateLogDerivationLost(state)) {
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    /* A LEARNER MEMBER: the RequestVote arm's twin, before the dampers
     * and the log-currency grant, for the same reason.
     *
     * A LEARNER, REFUSED BY ITS ROLE ONLY WHERE THIS CONFIGURATION IS
     * PROVABLY CURRENT: a requester whose log runs past our
     * configuration's entry may hold the promotion we have not seen. */
    if (kraftRpcRequesterIsLearnerMember(state, rpc) &&
        rpcConfigurationDecidesBallot_(state, rpc)) {
        D("DENYING PRE-VOTE: requester (runId=%" PRIu64 " nodeId=%" PRIu64
          ") is a learner member of this configuration",
          (uint64_t)rpc->runId, (uint64_t)rpc->nodeId);
        kraftNotePreVoteRefusedLearner();
        /* `nonMember` is false here: a run names the learner. */
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    /* NOT A MEMBER DECIDES THE VERDICT ONLY WHERE THIS CONFIGURATION IS
     * PROVABLY CURRENT: the requester's last entry is not newer than the
     * entry this configuration came from, so it holds no configuration
     * newer than ours, and ours does not name it.  A requester whose log
     * runs past that entry may hold one we have not seen; its ballot is
     * judged by the arms below like any other, and the sink still names
     * whichever of them refuses it, with the evidence epoch, so a removed
     * requester learns it left. */
    if (nonMember && rpcConfigurationDecidesBallot_(state, rpc)) {
        D("DENYING PRE-VOTE: requester (runId=%" PRIu64 " nodeId=%" PRIu64
          ") is in neither voter set of our baseline configuration",
          (uint64_t)rpc->runId, (uint64_t)rpc->nodeId);
        kraftNotePreVoteRefusedNonMember();
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    /* ANNOUNCED PAUSE — the pre-vote twin of the RequestVote arm, and it
     * has to exist separately: a pre-vote never reaches that function,
     * so gating only the real vote would leave a stood-down node
     * endorsing the probe round that PRECEDES every election.  DENIED is
     * a REPLY, so the prober learns its answer at once and this node's
     * CONTACT level stays fresh. */
    if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
        D("DENYING PRE-VOTE: this node has ANNOUNCED participation PAUSED "
          "(term %" PRIu64 ")",
          (uint64_t)kraftNodeTermRelaxed(state->self));
        kraftNoteParticipationPausedVoteRefused();
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    if (IS_LEADER(state->self)) {
        D("DENYING PRE-VOTE: we are the leader of term %" PRIu64
          " — a leader is its own proof of current-term leadership (§9.6)",
          (uint64_t)kraftNodeTermRelaxed(state->self));
        kraftNotePreVoteRefusedSelfLeader();
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    uint64_t timeSinceContact = UINT64_MAX;
    const bool leaderFresh = leaderContactFresh_(state, &timeSinceContact);
    if (timeSinceContact != UINT64_MAX) {
        const uint64_t minElection = preVoteRefusalWindowMs(state);
        (void)minElection; /* read only by the trace lines below */
        if (leaderFresh) {
            D("DENYING PRE-VOTE: heard from a current-term leader %" PRIu64
              "ms ago (< %" PRIu64 "ms)",
              timeSinceContact, minElection);
            kraftNotePreVoteRefusedLeaderLive();
            return rpcBallotRefused_(state, rpc, status, nonMember,
                                     KRAFT_RPC_STATUS_OK);
        }
        /* Contact is stale by at least one minimum election timeout —
         * the leader may genuinely be gone, so let the pre-vote run. */
        D("ALLOWING PRE-VOTE: last current-term leader contact was %" PRIu64
          "ms ago (>= %" PRIu64 "ms)",
          timeSinceContact, minElection);
    }

    /* Deny pre-vote if requester's term is stale */
    if (rpc->term < kraftNodeTermRelaxed(state->self)) {
        D("DENYING PRE-VOTE: term %" PRIu64 " < currentTerm %" PRIu64,
          rpc->term, kraftNodeTermRelaxed(state->self));
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }

    if (rpc->src && rpc->src->client) {
        D("Pre-vote request from " FMTIPPORT, ipport(rpc->src));
    } else {
        D("Pre-vote request from <node without client: src=%p>",
          (void *)rpc->src);
    }

    /* Grant pre-vote if candidate's log is at least as up-to-date as ours.
     * CRITICAL: We do NOT check votedFor here - pre-votes can be granted
     * even if we've already voted in this term. This is safe because
     * pre-votes don't affect the actual election. */
    const rpcLogCurrency_ currency =
        rpcLogReadIsEqualOrGreaterThanSelf(state, rpc);
    if (currency == RPC_LOG_CURRENCY_UNREAD) {
        /* This voter's tail did not read: the anonymous DENIED, moving no
         * log-not-current counter. */
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }
    if (currency == RPC_LOG_CURRENCY_GRANT) {
        if (rpc->src && rpc->src->client) {
            D("GRANTING PRE-VOTE TO " FMTIPPORT " FOR TERM [%" PRIu64 "]",
              ipport(rpc->src), rpc->term);
        } else {
            D("GRANTING PRE-VOTE TO <node without client: src=%p> FOR TERM "
              "[%" PRIu64 "]",
              (void *)rpc->src, rpc->term);
        }
        kraftOKReply(KRAFT_RPC_PREVOTE_REPLY_GRANTED);
    } else {
        /* COUNTED, as the RequestVote twin is: this is the refusal that
         * holds a behind voter's probe at its term, and since every
         * election entry is a probe it is the one reading that says
         * "a prober is standing and being refused on the log". */
        kraftNotePreVoteRefusedLogNotCurrent();
        if (rpc->src && rpc->src->client) {
            D("DENYING PRE-VOTE TO " FMTIPPORT ": log not current",
              ipport(rpc->src));
        } else {
            D("DENYING PRE-VOTE TO <node without client: src=%p>: log not "
              "current",
              (void *)rpc->src);
        }
        return rpcBallotRefused_(state, rpc, status, nonMember,
                                 KRAFT_RPC_STATUS_OK);
    }
}

/* ====================================================================
 * Event Loop Sending
 * ==================================================================== */
static bool encodeAndSend(kraftState *state, kraftRpc *rpc, kraftNode *node);

/* ====================================================================
 * THE STATE'S OWNER — contract at `ownerId` in kraftState (kraft.h).
 * ==================================================================== */
static _Thread_local kraftOwnerId kraftOwnerThreadSelf_ = 0;
static _Atomic uint64_t g_kraft_off_owner_entry_total = 0;
static _Atomic bool g_kraft_off_owner_abort = true;

void kraftOwnerThreadBind(const kraftOwnerId owner) {
    kraftOwnerThreadSelf_ = owner;
}

kraftOwnerId kraftOwnerThreadSelf(void) {
    return kraftOwnerThreadSelf_;
}

bool kraftStateOwnerSet(kraftState *state, const kraftOwnerId owner) {
    if (!state || state->constructed != KRAFT_STATE_CONSTRUCTED) {
        return false;
    }
    atomic_store_explicit(&state->ownerId, owner, memory_order_release);
    atomic_store_explicit(&state->offOwnerNamed, false, memory_order_relaxed);
    return true;
}

kraftOwnerId kraftStateOwner(const kraftState *state) {
    if (!state) {
        return 0;
    }
    return atomic_load_explicit(&((kraftState *)state)->ownerId,
                                memory_order_acquire);
}

bool kraftStateOnOwner(const kraftState *state) {
    const kraftOwnerId owner = kraftStateOwner(state);
    /* No owner registered ⇒ every caller is the owner (kraft.h). */
    return owner == 0 || owner == kraftOwnerThreadSelf_;
}

bool kraftStateOwnerNoteEntry(kraftState *state, const char *site) {
    if (!state || kraftStateOnOwner(state)) {
        return true;
    }
    atomic_fetch_add_explicit(&g_kraft_off_owner_entry_total, 1,
                              memory_order_relaxed);
    if (!atomic_exchange_explicit(&state->offOwnerNamed, true,
                                  memory_order_relaxed)) {
        kraftLogLine(
            "[KRAFT-OWNER] OFF-OWNER ENTRY site=%s group=%" PRIu64
            ": the state's owner is %" PRIu64 " and this thread is %" PRIu64
            " — counted on kraftOffOwnerEntryTotal (MUST STAY "
            "ZERO); the first per state is named, every one is "
            "counted\n",
            site ? site : "(unnamed)", (uint64_t)(uintptr_t)state->userData,
            (uint64_t)kraftStateOwner(state), (uint64_t)kraftOwnerThreadSelf_);
    }
    if (atomic_load_explicit(&g_kraft_off_owner_abort, memory_order_relaxed)) {
        assert(!"a state was entered off its owner (kraftStateOnOwner)");
    }
    return false;
}

uint64_t kraftOffOwnerEntryTotal(void) {
    return atomic_load_explicit(&g_kraft_off_owner_entry_total,
                                memory_order_relaxed);
}

void kraftOffOwnerAbortSet(const bool abortOnEntry) {
    atomic_store_explicit(&g_kraft_off_owner_abort, abortOnEntry,
                          memory_order_relaxed);
}

kraftOwnerId kraftOwnerNameOfSlot(const uint64_t slot,
                                  const uint32_t poolSize) {
    if (poolSize == 0) {
        return 0;
    }
    return (kraftOwnerId)(slot % (uint64_t)poolSize) + 1;
}

uint32_t kraftOwnerPoolClamp(const uint32_t wanted, const uint64_t slotCount) {
    uint64_t p = wanted == 0 ? 1 : (uint64_t)wanted;
    if (slotCount != 0 && p > slotCount) {
        p = slotCount;
    }
    return (uint32_t)p;
}

/* THE ONE AppendEntries send-stamp increment.  Contract in rpc.h. */
uint64_t kraftLeaderSendStampNext(kraftState *state) {
    return ++state->readIndex.sendStampSeq;
}

bool kraftRpcSendSingle(kraftState *state, kraftRpc *rpc, kraftNode *node) {
    if (node->isOurself) {
        /* Nothing to send: the frame's addressee is this node. */
        return true;
    }

    /* ReadIndex freshness accounting: count every AppendEntries that asks
     * an answer of this peer so a later AE-OK can be proven post-arm (see the
     * leaderData appendSendTotal docstring).  This single-target send path
     * carries catchup AppendEntries (kraftRpcLeaderCatchupShip) and the
     * leader-authority AE; the fan-out heartbeat/entries paths increment in
     * eventLoopSendOneNode.  Every AE send site whose frame is answered
     * MUST increment — a missed one would let an ack outrun its counted
     * sends and confirm falsely.
     *
     * THE RESIDUAL, AND WHY IT IS EXACTLY THIS SHAPE.  This function is
     * ALSO the reply path: an AppendEntries rejection, a vote grant, a
     * forwarded-proposal verdict, a TimeoutNow, a forwarded-readIndex
     * response.  Every one is sent inline, in the owner act that
     * decoded the request it answers, as every frame is — a reply is
     * point-to-point to the peer that asked and has no fan-out.  The
     * condition below is what keeps a reply out of the leader send
     * path's bookkeeping, rather than a convention: every piece of it —
     * the per-state stamp sequence, the per-peer send stamps,
     * appendSendTotal — lives INSIDE this AppendEntries test, so a
     * reply touches none of it.  A non-AE frame's only state is its own
     * stack rpc and the embedder's send callback.  Adding a shared
     * write to a non-AE path would break that, which is why the
     * partition is stated here and not left to be re-derived. */
    if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES) {
        node->consensus.leaderData.appendSendTotal++;
        /* Send-identity stamp: the AE-OK echoes this back and the
         * readIndex confirm compares echoes against per-read arm
         * stamps (see kraftReadIndexProcess).  Every AE send site
         * stamps — a missed site would only DELAY confirms (its echo
         * carries an older stamp), never fabricate one.
         *
         * A NON-MEMBER IS NOT STAMPED.  The stamp is the readIndex
         * round's single-writer sequence, compared against the echoes of
         * members whose acks can confirm a read.  A node outside BOTH
         * runs — the departing member the END's commit transition sends
         * its last catch-up to, on whichever thread committed the END —
         * can confirm nothing: no quorum walk reads it, so its echo is
         * never matched against an arm.  Its frame therefore carries no
         * stamp and takes none from the owner's sequence.  A frame that
         * asks no answer (a farewell, a commit notice) never comes
         * through here at all (kraftRpcSendUnasked). */
        if (kraftNodeIsMember(state, (uint64_t)node->nodeId)) {
            rpc->timestamp = kraftLeaderSendStampNext(state);
        } else {
            rpc->timestamp = 0;
        }
        /* THE PER-PEER SEND RECORD (time beside the stamp just minted),
         * the latency histograms' input: the embedder's reply-OK
         * handler samples the frame whose stamp the reply echoes.  This
         * helper is the chokepoint every catch-up batch ships through
         * (kraftRpcLeaderDrainDeferredCatchup), so an entry-bearing
         * frame that leaves here unrecorded is a commit the replication
         * histogram never sees — it once read empty for exactly that
         * reason while only the fan-out broadcast branch recorded.  An
         * empty AE (a heartbeat or the leader-authority frame) is the
         * heartbeat class. */
        if (rpc->entry && rpc->len > 0) {
            kraftNodeRealAppendSendRecord(node, kraftStateNowUs(state),
                                          rpc->timestamp);
        } else {
            kraftNodeHeartbeatSendRecord(node, kraftStateNowUs(state),
                                         rpc->timestamp);
        }
    }

    return encodeAndSend(state, rpc, node);
}

/* Contract in rpc.h: the AppendEntries that takes no send stamp. */
void kraftRpcSendUnasked(kraftState *state, kraftRpc *rpc, kraftNode *node) {
    if (!state || !rpc || !node || node->isOurself) {
        return;
    }
    rpc->timestamp = 0;
    (void)encodeAndSend(state, rpc, node);
}

/* THE single encode+send chokepoint.  The encode result is CHECKED
 * here and nowhere else needs to.
 *
 * The three send paths used to spell this out inline as
 *
 *     uint8_t *buf; uint64_t len;
 *     encodeRpc(state, rpc, &buf, &len);   // result discarded
 *     sendRpc(state, rpc, buf, len, node);
 *     freeRpc(buf);
 *
 * — and encodeRpc is a `bool` that genuinely refuses (allocation
 * failure, oversize frame, NULL argument), writing NEITHER out
 * parameter when it does.  The discarded result therefore fed an
 * UNINITIALISED stack pointer and length to the embedder's send and
 * free callbacks: undefined behaviour on the transport thread, at the
 * exact moment the frame we could not encode needed to be reported
 * missing.  Worse for consensus, the drop was silent — a
 * protocol-mandatory reply (an AppendEntries rejection carrying our
 * term, a vote grant, a forwarded-proposal verdict) simply never
 * happened and the peer waited on it forever.
 *
 * Refusing to send is the only safe disposition — Raft treats a lost
 * message as a lost message and the sender's own retry / timeout path
 * covers it — but it is now LOUD and COUNTED, because a consensus
 * cluster whose frames evaporate must never look idle. */
/* DOES THIS STATE HAVE A WIRE?  The three embedder callbacks every send
 * needs: the encoder, the transport and the buffer's free.  Every send
 * reaches the wire through encodeAndSend alone, and since the send runs
 * inline in its caller's program order (no post, no drain), every caller
 * — a heartbeat, a transfer's authority beat, a readIndex confirm, a
 * vote — meets this ONE predicate at the one chokepoint.  A state built
 * without a wire (a fixture, an embedder still wiring) refuses the send
 * as a frame that never reached the wire, counted with the encode
 * refusal, never a call through a NULL callback. */
static bool kraftStateHasWire(const kraftState *state) {
    return state->internals.protocol.encodeRpc &&
           state->internals.rpc.sendRpc && state->internals.protocol.freeRpc;
}

/* THE AWAITED CLASS (contract in rpc.h).  Every wire command has its row
 * and the switch has no default arm: the runner's case
 * (test_ForwardRequestReturnsTheSendOutcome) walks every value up to the
 * highest command and pins which ones are awaited. */
bool kraftRpcCmdIsAwaited(const uint64_t cmd) {
    switch (cmd) {
    /* A requester parks a waiter on the reply; the leader's reply is
     * what ends it. */
    case KRAFT_RPC_READ_INDEX:
    case KRAFT_RPC_READ_INDEX_RESP:
    case KRAFT_RPC_PROPOSAL_FORWARD:
    case KRAFT_RPC_PROPOSAL_FORWARD_RESP:
    /* The transfer door's cell is answered by the target's step or its
     * decline. */
    case KRAFT_RPC_TIMEOUT_NOW:
    case KRAFT_RPC_TIMEOUT_NOW_DECLINED:
    /* The leader's install wait: its two answers. */
    case KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK:
    case KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED:
        return true;
    /* REPLACEABLE: the protocol's own resend covers each — the next
     * heartbeat re-carries AppendEntries state, the next election
     * re-asks, the leader's catch-up pacing re-drives an install, and a
     * GOAWAY is advisory: the sender has already marked the node
     * disconnected, so a lost one changes nothing kraft decides. */
    case KRAFT_RPC_APPEND_ENTRIES:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_OK:
    case KRAFT_RPC_REQUEST_VOTE:
    case KRAFT_RPC_VOTE_REPLY_GRANTED:
    case KRAFT_RPC_VOTE_REPLY_DENIED:
    case KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER:
    case KRAFT_RPC_REQUEST_PREVOTE:
    case KRAFT_RPC_PREVOTE_REPLY_GRANTED:
    case KRAFT_RPC_PREVOTE_REPLY_DENIED:
    case KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER:
    case KRAFT_RPC_INSTALL_SNAPSHOT:
    /* A lost extent reply is covered by the next chunk's, or by the
     * extent the peer's next AppendEntries reply states. */
    case KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT:
    case KRAFT_RPC_GOAWAY:
        return false;
    }
    /* Not a wire command at all. */
    return false;
}

static _Atomic uint64_t g_kraft_awaited_send_refused_total = 0;

void kraftNoteAwaitedSendRefused(void) {
    atomic_fetch_add_explicit(&g_kraft_awaited_send_refused_total, 1,
                              memory_order_relaxed);
}

uint64_t kraftAwaitedSendRefusedTotal(void) {
    return atomic_load_explicit(&g_kraft_awaited_send_refused_total,
                                memory_order_relaxed);
}

/* Returns the SEND OUTCOME: true when the embedder's transport took the
 * frame (queued or written), false when it never left — no wire, an
 * encode refusal, or the transport's own refusal.  A request sender that
 * parks a reply waiter reads it (the two forwards); every other caller
 * relies on the protocol's own resend and discards it. */
static bool encodeAndSend(kraftState *state, kraftRpc *rpc, kraftNode *node) {
    if (!kraftStateHasWire(state)) {
        kraftNoteRpcEncodeFailed();
        kraftLogLine(
            "[KRAFT-INTEGRITY] RPC NOT SENT arm=no_wire: cmd=%s (%u) "
            "term=%" PRIu64 " — this state has no encoder, transport or "
            "free callback (counted in kraft_rpc_encode_failed_total)\n",
            kraftRpcCmdName((uint64_t)rpc->cmd), (unsigned)rpc->cmd,
            (uint64_t)rpc->term);
        return false;
    }
    uint8_t *buf = NULL;
    uint64_t len = 0;
    if (!state->internals.protocol.encodeRpc(state, rpc, &buf, &len)) {
        kraftNoteRpcEncodeFailed();
        kraftLogLine(
            "[KRAFT-INTEGRITY] RPC ENCODE FAILED: cmd=%s (%u) term=%" PRIu64
            " NOT SENT — the peer will never see this frame "
            "(a dropped reply is indistinguishable from an idle "
            "cluster; see kraft_rpc_encode_failed_total)\n",
            kraftRpcCmdName((uint64_t)rpc->cmd), (unsigned)rpc->cmd,
            (uint64_t)rpc->term);
        return false;
    }
    const bool sent = state->internals.rpc.sendRpc(state, rpc, buf, len, node);
    state->internals.protocol.freeRpc(buf);
    if (!sent && kraftRpcCmdIsAwaited((uint64_t)rpc->cmd)) {
        /* A frame a waiter is parked on, on either end, did not leave.
         * Counted, never retried here: a request's sender reads the
         * false and answers its own refusal; a reply's requester ends
         * by its own budget. */
        kraftNoteAwaitedSendRefused();
    }
    return sent;
}

/* Per-node send body for the fan-out loop over both runs (learners
 * included). */
static void eventLoopSendOneNode(kraftState *state, kraftRpc *rpc,
                                 kraftNode *node) {
    if (!node || node->isOurself) {
        return;
    }

    /* For heartbeats (empty AppendEntries), customize
     * previousIndex/previousTerm per node. For broadcasts with
     * entries, only send if node's nextIndex matches the RPC.
     * Rationale: Each node may be at a different nextIndex.
     * Broadcasting entries only makes sense when nodes are already
     * caught up. Nodes that are behind should receive catchup RPCs
     * instead. */

    D("Processing node %p: rpc->cmd=%d, IS_LEADER=%d, role=%d", (void *)node,
      rpc->cmd, IS_LEADER(state->self), kraftNodeRoleRelaxed(state->self));

    if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES && IS_LEADER(state->self)) {
        D("Checking AppendEntries: rpc->len=%zu, prevIdx=%" PRIu64
          ", prevTerm=%" PRIu64,
          rpc->len, rpc->previousIndex, rpc->previousTerm);

        if (rpc->len > 0) {
            /* RPC has entries — only send to nodes whose nextIndex
             * matches.  A node that is behind is driven its catch-up by
             * this act (the skip arm below). */
            kraftRpcUniqueIndex expectedNextIndex = rpc->previousIndex + 1;
            D("BROADCAST CHECK: node %p nextIndex=%" PRIu64
              ", expected=%" PRIu64,
              (void *)node, node->consensus.leaderData.nextIndex,
              expectedNextIndex);

            /* THE CATCH-UP CAP, the broadcast's half (test hook; contract
             * at config.testCatchupCapIndex in kraft.h): while armed, no
             * entry above the cap leaves this leader on ANY frame.  A
             * broadcast is a mint's frame, sent in the mint's own act right
             * after it restated the log tail to the frame's last index
             * (kraftStateSetLogTail before both mints' broadcasts), so the
             * tail read here is the frame's last index — and never below
             * it, so a tail at or below the cap proves every entry of the
             * frame is.  A frame above the cap is held exactly as a frame
             * a behind peer cannot take: skipped below, its delivery left
             * to the catch-up builder, which stops at the cap.  Unarmed:
             * one relaxed load, no clock read. */
            const kraftRpcUniqueIndex capIndex =
                kraftLeaderCatchupCapActive(state);
            const bool capHeld = capIndex != 0 && kraftNodeCurrentIndexAcquire(
                                                      state->self) > capIndex;
            /* A PEER THAT WITHHOLDS APPENDS IS SKIPPED AND NOT DRIVEN: it
             * announced its apply window full or its participation
             * PAUSED on its last frame (kraftRpcPopulate's two bits,
             * stored per peer at the receive), so a frame to it would be
             * withheld and its flagged OK would only re-anchor the
             * record (rpcLeader.c, the AE-OK arm).  The drive declines
             * the same peer by the same window test; the broadcast
             * declines it first, so the record is never advanced past a
             * position the peer will not take.  The window case counts
             * on the drive's own decline counter — the same fact, read
             * one act earlier — and the PAUSED case on the skip counter
             * (the peer is behind by its own announcement). */
            if (kraftNodeApplyWindowFullAcquire(node)) {
                kraftNoteCatchupDeclinedPeerWindowFull();
                return;
            }
            if (kraftNodeParticipationAcquire(node) ==
                KRAFT_PARTICIPATION_PAUSED) {
                kraftNoteBroadcastSkippedBehind();
                return;
            }
            if (node->consensus.leaderData.nextIndex != expectedNextIndex ||
                capHeld) {
                /* THIS PEER CANNOT TAKE THE FRAME, AND THIS ACT REPAIRS
                 * IT (INV-BEHIND-REPAIRED-BY-ITS-ACT).
                 *
                 * Its nextIndex is not the frame's — the peer is BEHIND:
                 * a frame to it was lost or refused and its record was
                 * walked down, or a batch that stopped at the cap left
                 * the record at the batch's start (a sent frame advances
                 * the record to its last index + 1, below, so a healthy
                 * peer in a stream is never here:
                 * INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES) — or the
                 * cap holds the
                 * frame.  The broadcast is the one act that learns this,
                 * so it drives this peer's catch-up now, through the same
                 * admission the heartbeat's drain runs
                 * (kraftRpcLeaderDriveCatchupOne): ONE bounded batch from
                 * matchIndex when none is outstanding, nothing while one
                 * is (counted), nothing while the peer's last answer took
                 * nothing and it has not answered since.  So the repair is
                 * paced by the peer's own acknowledgements and never by
                 * the write rate, and never waits for the beat.  A peer
                 * that needs an install takes the same admission: one
                 * request in its slot, and a declined request's install
                 * await (kraftInstallAwait, kraft.h) declining every
                 * later write in O(1) until its own release re-drives
                 * the peer.
                 *
                 * NOT AN INLINE ENCODE PER WRITE.  The encode this arm
                 * once ran on every write (a 2 MB batch inside the send
                 * fan-out, 786/786 stall samples in its realloc) had no
                 * outstanding-batch gate, so its cost grew with the lag;
                 * the gate makes the per-write cost one O(1) admission
                 * and the per-ack cost one batch bounded by the caps and,
                 * under a stream, by the entries of one round trip.
                 *
                 * THE CAP'S HOLD TAKES THIS SAME ARM: the peer is behind
                 * the frame by the cap's choice rather than its own, and
                 * the same drive delivers what it may take — the builder
                 * stops at the cap; once the cap lifts, the next OK
                 * (match below the frontier) re-raises the flag and the
                 * drive ships the rest.  The cap's marker fires so a
                 * fixture gates on the hold being HELD.  Counted, so a
                 * peer that keeps losing the ack race under load is a
                 * reading and not an inference. */
                D("SKIPPING node %p on the broadcast path: "
                  "nextIndex=%" PRIu64 " RPC expects %" PRIu64 " cap=%" PRIu64
                  " — driving its catch-up",
                  (void *)node, node->consensus.leaderData.nextIndex,
                  expectedNextIndex, (uint64_t)capIndex);
                kraftNoteBroadcastSkippedBehind();
                if (capHeld) {
                    kraftLeaderCatchupCapFire(state);
                }
                kraftRpcLeaderDriveCatchupOne(state, node);
                return;
            }
            D("SENDING broadcast to node %p: nextIndex matches "
              "expected %" PRIu64,
              (void *)node, expectedNextIndex);
        } else {
            /* Empty AppendEntries (heartbeat) — customize per node. */
            kraftRpc nodeRpc = *rpc;
            kraftRpcUniqueIndex nextIdx = node->consensus.leaderData.nextIndex;

            /* The entry before `nextIdx` is the body's, or the CUT bound
             * when the body holds nothing there.  A peer whose next index
             * lies AT OR BELOW the bound (awaiting its install) is
             * anchored at the bound too, never at (0, 0): the frame keeps
             * its contact and its election timer, and its refusal answers
             * nothing about the install that is out.  logReadLock:
             * shared-statement prev-lookup; scalar outputs only. */
            pthread_mutex_lock(&state->logReadLock);
            const kraftRpcUniqueIndex cutBound =
                state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT
                    ? state->snapshot.lastIncludedIndex
                    : 0;
            pthread_mutex_unlock(&state->logReadLock);
            const kraftRpcUniqueIndex anchorAt =
                nextIdx <= cutBound ? cutBound + 1 : nextIdx;
            if (anchorAt > 1) {
                kraftRpcUniqueIndex prevIdx = 0;
                kraftTerm prevTerm = 0;
                uint64_t prevDigest = 0;
                pthread_mutex_lock(&state->logReadLock);
                const kvidxError found = kraftLogReadEntryBeforeLocked(
                    state, anchorAt, &prevIdx, &prevTerm, &prevDigest);
                pthread_mutex_unlock(&state->logReadLock);
                if (kvidxReadFailed(found)) {
                    /* The previous entry was not read: this beat skips
                     * the peer, and it is NOT the permanent drop below —
                     * the next beat reads again. */
                    D("Leader prev lookup before nextIndex=%" PRIu64
                      " for node %p FAILED (%s), skipping this beat",
                      nextIdx, (void *)node, kvidxErrorString(found));
                    return;
                }
                if (found == KVIDX_OK) {
                    nodeRpc.previousIndex = prevIdx;
                    nodeRpc.previousTerm = prevTerm;
                    nodeRpc.previousDigest = prevDigest;
                } else {
                    /* THE ONE PERMANENT PER-(GROUP, PEER) HEARTBEAT DROP.
                     * No frame goes out, so no reply comes back, so the
                     * catch-up flag is never raised, and nothing else in
                     * the protocol re-drives this peer: it hears nothing
                     * until this leader loses its term.  A bare debug
                     * line was its only trace; it is a counter now so a
                     * silent follower is attributable from STATS. */
                    D("Leader missing entry before nextIndex=%" PRIu64
                      " for node %p, skipping",
                      nextIdx, (void *)node);
                    kraftNoteHeartbeatPrevLookupMiss();
                    return;
                }
            } else {
                nodeRpc.previousIndex = 0;
                nodeRpc.previousTerm = 0;
                nodeRpc.previousDigest = 0;
            }

            /* ReadIndex freshness: this heartbeat is a per-peer
             * AppendEntries send (post-arm-ack accounting). */
            node->consensus.leaderData.appendSendTotal++;
            nodeRpc.timestamp = kraftLeaderSendStampNext(state);
            /* Heartbeat send — the per-peer record (time beside the
             * stamp just minted) BEFORE encodeAndSend fires, so the
             * embedder's receive-side ack handler samples this frame's
             * RTT when its reply echoes the stamp (the contract is on
             * the leaderData fields in kraft.h). */
            kraftNodeHeartbeatSendRecord(node, kraftStateNowUs(state),
                                         nodeRpc.timestamp);
            (void)encodeAndSend(state, &nodeRpc, node);
            return;
        }
        /* ReadIndex freshness: this entry-bearing AppendEntries is a
         * per-peer send (post-arm-ack accounting).  Reached only for the
         * caught-up broadcast case; the behind-peer branch above ships
         * through the drive's kraftRpcLeaderCatchupShip →
         * kraftRpcSendSingle, which counts there instead. */
        node->consensus.leaderData.appendSendTotal++;
        /* Per-node stamp on the shared rpc is safe: the fan-out loop
         * is sequential and encode happens immediately below. */
        rpc->timestamp = kraftLeaderSendStampNext(state);
        /* AppendEntries-with-entries send — the same per-peer record,
         * the replication-latency class. */
        kraftNodeRealAppendSendRecord(node, kraftStateNowUs(state),
                                      rpc->timestamp);
    }

    /* Send RPC as-is (non-AppendEntries or broadcast with matching nextIndex)
     */
    const bool sent = encodeAndSend(state, rpc, node);
    /* THE SEND ADVANCES THE RECORD (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-
     * BY-BATCHES, kraft.h at `nextIndex`): a SENT entry-bearing frame
     * leaves the peer's record at the frame's last index + 1, so the next
     * mint's frame is sent behind this one on the same queue instead of
     * skipping the peer for a batch.  From the frame's own last index
     * (kraftRpc.lastIndex, the mint's restated tail), never from `len`,
     * which is bytes.  Only on a frame that left (an unsent frame moved
     * nothing and draws no reply); only forward (a frame behind the
     * record names nothing new); release, for the write path's acquire
     * on the skip test.  The match is untouched: it moves only on the
     * same-chain-proven OK. */
    if (sent && rpc->cmd == KRAFT_RPC_APPEND_ENTRIES && rpc->lastIndex != 0 &&
        IS_LEADER(state->self)) {
        const kraftRpcUniqueIndex after = rpc->lastIndex + 1;
        if (after > atomic_load_explicit(&node->consensus.leaderData.nextIndex,
                                         memory_order_relaxed)) {
            atomic_store_explicit(&node->consensus.leaderData.nextIndex, after,
                                  memory_order_release);
        }
    }
}

/* ONE WALK OF THE REPLICATION SETS, every peer visited once.
 *
 * THE REPLICATION set, never the quorum set: during a joint round —
 * and through the whole END-appended phase —
 * every member of C_old u C_new is a target, so a member the round
 * removes still receives the END and its commit.
 *
 * The embedder ALIASES a retained peer into both vecs by pointer, so
 * the second set would re-visit every node the configuration keeps.
 * One visit per peer: the duplicate cost the peer a redundant frame and
 * this node a double-counted appendSendTotal (the readIndex freshness
 * accounting), for the entire joint + END window.  The visit is told
 * which sets hold the peer (`inOld`, `inNew`), so a visitor that reads
 * a role reads it in a run the peer is actually in.
 *
 * THE CALLER HOLDS THE NODE READERS (KRAFT_NODE_READERS_HOLD), ONCE
 * AROUND THE WHOLE WALK — every caller: the broadcast fan-out, the commit
 * notice, the catch-up drain, the apply edge's two passes and the
 * observed-restart reset.  A contract by thread identity would not hold:
 * the drain is reached from the heartbeat timer, a leadership transfer
 * and the promotion, the apply edge from kraftApplyCommitted
 * and from its re-drive outside any inbound frame's reader bracket, and
 * before the send owner is armed every caller walks inline on its OWN
 * thread.  The hold is what keeps the node-release drain
 * from freeing a node the walk holds a pointer to; it is one
 * non-blocking RMW pair per walk, and nested holds only count deeper. */
void kraftReplicationForEachNode(kraftState *state,
                                 kraftReplicationNodeVisit visit, void *ctx) {
    kraftNodes *nodes[2] = {0};
    (void)kraftReplicationNodeSets(state, nodes);

    for (size_t j = 0; j < sizeof(nodes) / sizeof(*nodes); j++) {
        if (!nodes[j]) {
            continue;
        }

        const size_t innerNodeCount = vecPtrCount(nodes[j]->nodes);
        for (size_t i = 0; i < innerNodeCount; i++) {
            kraftNode *node = NULL;
            vecError err = vecPtrGet(nodes[j]->nodes, i, (void **)&node);
            if (err != VEC_OK || !node) {
                D("CRITICAL: Failed to get node at index %zu: error=%d", i,
                  err);
                continue;
            }
            const bool aliased = j > 0 && nodes[0] &&
                                 vecPtrContains(nodes[0]->nodes, (void *)node);
            if (aliased) {
                continue; /* visited from the first set, with inNew set */
            }
            const bool inOld = j == 0;
            const bool inNew =
                j == 1 ||
                (nodes[1] && vecPtrContains(nodes[1]->nodes, (void *)node));
            visit(state, node, inOld, inNew, ctx);
        }
    }
}

static void eventLoopSendNodesVisit_(kraftState *state, kraftNode *node,
                                     bool inOld, bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    eventLoopSendOneNode(state, (kraftRpc *)ctx, node);
}

static void eventLoopSendNodes(kraftState *state, kraftRpc *rpc) {
    assert(rpc->cmd > 0 && "No RPC Command Defined!");

    D("eventLoopSendNodes called with cmd=%d, len=%zu", rpc->cmd, rpc->len);

    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, eventLoopSendNodesVisit_, rpc);
}

void kraftRpcSendBroadcast(kraftState *state, kraftRpc *rpc) {
    /* "issue AppendEntries RPCs in parallel to each of the other servers to
     * replicate the entry" */
    /* "If followers crash or run slowly, or if network packets are lost, the
     * leader retries AppendEntries RPCs indefinitely (even after it has
     * responded to the client) until all followers eventually store all log
     * entries." */
    eventLoopSendNodes(state, rpc);
}

/* THE PROBE ASKS EVERY PEER THIS STATE HOLDS (rpc.h): the runs, then the
 * known-peers table.  The table is copied inside one membership read
 * section into an allocation its own count sizes, and each copy is sent
 * after the section closes, since no embedder send runs inside the
 * section; the node readers are held from before the copy until the
 * last send, so a copied object is never released under it
 * (INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS).  A failed allocation
 * asks the runs alone, and the next expiry asks again. */
void kraftRpcSendProbe(kraftState *state, kraftRpc *rpc) {
    assert(rpc->cmd == KRAFT_RPC_REQUEST_PREVOTE);
    eventLoopSendNodes(state, rpc);

    KRAFT_NODE_READERS_HOLD(state);
    kraftNode **known = NULL;
    uint32_t count = 0;
    kraftMembershipReadBegin(state);
    const uint32_t held = kraftStateKnownPeerCount(state);
    if (held > 0) {
        known = zmalloc(held * sizeof(*known));
    }
    if (known) {
        for (uint32_t i = 0; i < held; i++) {
            void *raw = NULL;
            if (vecPtrGet(state->knownPeers, i, &raw) == VEC_OK && raw) {
                known[count++] = (kraftNode *)raw;
            }
        }
    }
    kraftMembershipReadEnd(state);

    for (uint32_t i = 0; i < count; i++) {
        eventLoopSendOneNode(state, rpc, known[i]);
    }
    zfree(known);
}

/* ====================================================================
 * Generate RPCs
 * ==================================================================== */
/* Populate 'rpc' with metadata from self. */
bool kraftRpcPopulate(kraftState *state, kraftRpc *rpc) {
    if (!state || !rpc) {
        return false;
    }

    rpc->term = kraftNodeTermRelaxed(state->self);

    /* NO CLOCK ON THE WIRE.  `timestamp` carries the AppendEntries send
     * SEQUENCE (kraftLeaderSendStampNext), stamped by the AE send paths
     * and echoed by AE replies; no receiver reads it on any other frame.
     * It used to carry a wall-clock reading here, which only an AE path's
     * overwrite kept out of `lastEchoedSendStamp`: a frame that missed
     * the overwrite would have echoed a value far above every sequence. */
    rpc->timestamp = 0;
    rpc->nodeId = state->self->nodeId;
    rpc->runId = state->self->runId;

    /* THE ONE PRODUCER OF PARTICIPATION ON THE WIRE.
     *
     * Set here and nowhere else, because this is the ONE populate site
     * every outbound frame passes — a reply, a request, a client's
     * proposal forward, a readIndex forward.  Stamping only replies
     * would let a stood-down node's REQUEST flap the leader's view
     * back to ACTIVE, and a level that flaps is not a level. */
    /* The matchIndex-withhold FIXTURE level announces on the same bit
     * (kraftFollowerWithholdMatchIndexArmed): a leader skips and does not
     * drive a peer that withholds, and its withheld OK re-anchors the
     * record instead of drawing a refusal burst
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES). */
    if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED ||
        kraftFollowerWithholdMatchIndexArmed(state)) {
        rpc->flags |= KRAFT_RPC_FLAG_PARTICIPATION_PAUSED;
    } else {
        rpc->flags &= (uint8_t)~KRAFT_RPC_FLAG_PARTICIPATION_PAUSED;
    }
    /* THE WITHHOLD-APPENDS LEVEL, announced by the same one producer on
     * every frame for the same reason: a level carried only on replies
     * would flap.  It is the OR of four levels, formed HERE and nowhere
     * else: the apply window full (released by this member's own apply),
     * a committed prefix the disposition HOLDS (no release in the
     * protocol; a fresh state at a re-host starts without it, and a boot
     * restores it from the durable record while its divergence stands),
     * an install APPLYING (its hook's store work is running; released
     * by the install's one lowering, rpcInstallLower_), and a RE-HOST
     * OWED at the next boot (kraftStateRehostOwedRaise; never released in
     * the incarnation, so a leader ships a member that must restart
     * nothing — exactly the one production that met the refusal, under
     * every leader, and no in-flight budget re-produces it).  Folding any
     * of the last three into kraftStateApplyWindowFull instead would also
     * feed the follower's own withhold — non-advancing OKs crediting a
     * match on a held log — and would let the window's clearing resume a
     * held member; ORed here, one level's clearing clears the flag only
     * where no other of the four stands, so a lowered install never
     * resumes a HOLD or a member owed a re-host.
     *
     * THE APPLYING DISJUNCT IS WHAT KEEPS THE LEADER'S INSTALL-LOSS
     * PREDICATE A LOST-FRAME VERDICT for the hook's phase: the leader
     * judges an ARMED install lost only on an UNFLAGGED answer to a frame
     * it sent after the install (rpcLeader.c, leaderInstallLostOnLink_),
     * so an install whose hook is still running is never retired.  The
     * flag rises in the act of the install's last chunk, before any later
     * frame of the group is answered.  No flagged frame follows the
     * install's answer: the lowering's release store precedes every later
     * populate of this state in the owner's program order (the answer,
     * and every frame of the group, are owner entries run before the
     * pass), so the answer is populated unflagged.  A peer that never
     * assembled the payload (a lost chunk) never raises APPLYING, so its
     * answers to later frames are unflagged and name the install lost.
     * The RE-HOST disjunct is the one exception, by design: it rises in
     * the act that answers the refused install, so that answer and every
     * frame after it are flagged — the install it answers is refused, not
     * lost, and the leader's drive declines the peer (counted on the
     * window decline) from the next frame on. */
    if (kraftStateApplyWindowFull(state) ||
        kraftStateCommittedConflictLatchAcquire(state) ==
            KRAFT_COMMITTED_CONFLICT_HOLD ||
        kraftSnapshotGetState(&state->snapshots) == KRAFT_SNAPSHOT_APPLYING ||
        kraftStateRehostOwed(state)) {
        rpc->flags |= KRAFT_RPC_FLAG_APPLY_WINDOW_FULL;
    } else {
        rpc->flags &= (uint8_t)~KRAFT_RPC_FLAG_APPLY_WINDOW_FULL;
    }

    /* THE INSTALL IN ASSEMBLY HERE, on every frame (kraftRpc.installId):
     * 0 and 0 when none stands. */
    kraftSnapshotInstallWire(&state->snapshots, &rpc->installId,
                             &rpc->installExtent);

    if (IS_LEADER(state->self)) {
        /* ACQUIRE: the value shipped here ADVANCES followers' commit
         * frontiers, so it must be paired with the apply loop's release
         * rather than read as a gauge. */
        rpc->leaderCommit = kraftStateCommitIndexAcquire(state);
    }

    return true;
}

/* RETIRED 2026-08-25 — the entry-less-AppendEntries "agreement anchor".
 *
 * It stamped the F(term) frontier (termCommitIndex, termCommitTerm) into
 * previousIndex/previousTerm on every periodic heartbeat so a follower
 * could prove a prefix without an entry-carrying RPC.  The reasoning was
 * sound and the mechanism worked; it was simply NEVER LOAD-BEARING, and
 * measurement is the only reason we know:
 *
 *   184,944 anchors stamped across three nodes, and
 *   kraft_follower_commit_advance_by_anchor_total == 0 on every node,
 *   in both samples of a stall capture.
 *
 * The reason is structural, and is why no amount of tuning would have
 * helped: the anchor is the FIRST index committed in the current term,
 * so a follower that HOLDS it necessarily has a tail at or beyond it —
 * and the tail-term arm already licenses that same prefix.  A follower
 * that would gain from the anchor is behind and does not hold it.  The
 * two arms' coverage is nested, not complementary.
 *
 * It was not free: it put a kvidxReadExistsDual under logReadLock on the
 * receive path of the highest-frequency RPC in the system, on every
 * group, and changed the wire shape of every heartbeat — to license
 * exactly zero commit advances.  Removed rather than left inert; a
 * consensus hot path is the last place to keep a mechanism that
 * measurement says does nothing.
 *
 * `kraft_follower_commit_advance_deferred_total` SURVIVES this
 * retirement: it is the instrument that disproved the hypothesis (117 /
 * 65 / 25 and FROZEN through the stall window, i.e. follower
 * commit-advance was never the constraint), and it stays the witness for
 * a genuinely frozen replica. */

void kraftRpcReplyNoBody(kraftState *state, kraftRpcCmd cmd, kraftRpc *rpc) {
    rpcReplyNoBody_(state, cmd, rpc, NULL);
}

/* The one body-less reply builder.  `named` is non-NULL only on the
 * NOT_A_MEMBER refusal (rpcBallotRefused_): the reply then names ONE log
 * position, its excluding entry — (previousIndex, previousTerm) the
 * epoch, previousDigest the digest the refuser's epoch record kept there
 * — and carries the epoch as `excludingEpoch`; an unattested name is
 * (0, 0) with digest 0.  Its `leaderCommit` is the refuser's committed
 * TERM, overwriting populate's value on every named reply, so a (0, 0)
 * name carries 0 (kraft.h, the field's per-command list).  Every other
 * reply ships (0, 0) as the epoch and the replier's tail as its
 * position, stating no digest. */
static void rpcReplyNoBody_(kraftState *state, kraftRpcCmd cmd, kraftRpc *rpc,
                            const rpcExcludingEntry_ *named) {
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);

    reply.cmd = cmd;
    if (named) {
        reply.excludingEpoch = named->epoch;
        reply.previousIndex = named->epoch.index;
        reply.previousTerm = named->epoch.term;
        reply.previousDigest = named->digest;
        reply.leaderCommit = (kraftRpcUniqueIndex)named->committedTerm;
    } else {
        /* Slightly confusing terms here.  We tell the sender our
         * "previous" index is our maximum/highest index. */
        reply.previousIndex = kraftNodeCurrentIndexRelaxed(state->self);
        reply.previousTerm = kraftNodeCurrentTermRelaxed(state->self);
    }

    D("At RPC term [%" PRIu64 "] and self-term [%" PRIu64 "]", rpc->term,
      kraftNodeTermRelaxed(state->self));
    if (rpc->src && rpc->src->client) {
        D("Sending reply with command [%d]: %s to " FMTIPPORT, cmd,
          kraftRpcCmdName((uint64_t)cmd), ipport(rpc->src));
    } else {
        D("Sending reply with command [%d]: %s to <node without client: "
          "src=%p>",
          cmd, kraftRpcCmdName((uint64_t)cmd), (void *)rpc->src);
    }

    D("Sending OK RPC with max index and max term: (%" PRIu64 ", %" PRIu64 ")",
      reply.previousIndex, reply.previousTerm);
    kraftRpcSendSingle(state, &reply, rpc->src);

    rpc->disconnectSource = false; /* mark original RPC as replied-to */
}

/* Specialized OK reply for AppendEntries that reports the confirmed match
 * index. This is CRITICAL for correct commit calculation. The leader uses this
 * index to determine which entries have been replicated to this follower.
 *
 * BUG FIX: Previously, OK replies reported the follower's own currentIndex,
 * which could be from a DIFFERENT term. This caused leaders to incorrectly
 * think followers had their entries when they actually had old entries from
 * previous leaders, leading to false commits and Leader Completeness
 * violations.
 *
 * The matchIndex should be:
 * - If entries were appended: the last appended entry index
 * - If heartbeat (no entries): the RPC's previousIndex (confirmed match point)
 */
void kraftRpcReplyAppendEntriesOK(kraftState *state, kraftRpc *rpc,
                                  kraftRpcUniqueIndex matchIndex,
                                  kraftTerm matchTerm, uint64_t matchDigest) {
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);

    reply.cmd = KRAFT_RPC_APPEND_ENTRIES_REPLY_OK;
    /* ECHO the request's send stamp (Populate stamped our own clock —
     * overwrite AFTER it).  The leader's readIndex freshness protocol
     * reads this back as proof that THIS AppendEntries — identified,
     * not counted — was processed; see lastEchoedSendStamp. */
    reply.timestamp = rpc->timestamp;

    /* Report the confirmed match point, not our own currentIndex — as a
     * POSITION: the leader credits it only where its own log holds the
     * same pair and the same chain digest (rpcLeader.c, the same-chain
     * proof). */
    reply.previousIndex = matchIndex;
    reply.previousTerm = matchTerm;
    reply.previousDigest = matchDigest;
    /* And the store-visible frontier, the embedder's own declaration
     * (kraftStateNoteVisible).  The leader credits it only up to the
     * match point above, so a frontier that outruns a stale match point
     * is simply learned on a later OK. */
    reply.visibleIndex = kraftStateVisibleIndexAcquire(state);

    D("NODE %" PRIu64
      ": Sending AppendEntries OK with MATCH index/term: (%" PRIu64 ", %" PRIu64
      ")",
      state->self->nodeId, reply.previousIndex, reply.previousTerm);
    kraftRpcSendSingle(state, &reply, rpc->src);

    rpc->disconnectSource = false;
}

/* THE VISIBLE ADVANCE'S EDGE — contract in kraft.h.
 *
 * WHY THE FOLLOWER'S FRAME IS SAFE TO SEND UNASKED.  Every field is one
 * the leader has already been told or verifies on arrival: the match
 * point is the highest this node confirmed to THIS leader at THIS term
 * (the report record), so the leader's same-chain proof re-checks a pair
 * it has itself vouched for; the store-visible frontier is the value the
 * caller's kraftStateNoteVisible just raised, so the credit
 * `min(visibleIndex, match point)` is bounded by this node's store and
 * by a verified match point; the echoed stamp is 0, which never exceeds
 * the leader's echo record, so the frame proves no contact for a read
 * round.  A frame this node could have sent as its next heartbeat's
 * answer, sent now.
 *
 * THE LEADER IS READ INSIDE THE NODE-READER GATE, once: the frame's
 * target is a kraftNode the release funnel may retire, and only the gate
 * keeps it alive between the snapshot and the send. */
bool kraftStateReportVisibleAdvance(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    if (IS_LEADER(state->self)) {
        if (!state->internals.data.notify_visible_advanced) {
            return false;
        }
        state->internals.data.notify_visible_advanced(
            state, state->self->nodeId, kraftStateVisibleIndexAcquire(state));
        return true;
    }
    if (!IS_FOLLOWER(state->self)) {
        return false;
    }
    const kraftRpcUniqueIndex matchIndex = state->followerReport.matchIndex;
    const kraftTerm matchTerm = state->followerReport.matchTerm;
    const uint64_t matchDigest = state->followerReport.matchDigest;
    const kraftNodeId recordedLeader = state->followerReport.leaderId;
    if (matchIndex == 0 ||
        state->followerReport.term != kraftNodeTermRelaxed(state->self)) {
        return false;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *const leader =
        kraftLeaderSnapshot(state, "kraftStateReportVisibleAdvance");
    if (!leader || leader == state->self || leader->isOurself ||
        leader->nodeId != recordedLeader) {
        return false;
    }
    kraftRpc report = {0};
    kraftRpcPopulate(state, &report);
    report.cmd = KRAFT_RPC_APPEND_ENTRIES_REPLY_OK;
    /* AFTER Populate, which stamped this node's clock: an OK's stamp is
     * the leader's send identity it echoes, and this frame answers no
     * send. */
    report.timestamp = 0;
    report.previousIndex = matchIndex;
    report.previousTerm = matchTerm;
    report.previousDigest = matchDigest;
    report.visibleIndex = kraftStateVisibleIndexAcquire(state);
    kraftRpcSendSingle(state, &report, leader);
    return true;
}

void kraftRpcReplyError(kraftState *state, kraftRpcStatus status, kraftRpc *rpc,
                        const kraftRpcUniqueIndex installFloor) {
    D("Replying with error because %s (our term: %" PRIu64
      "; RPC term: %" PRIu64 ")",
      kraftRpcStatusName(status), kraftNodeTermRelaxed(state->self), rpc->term);

    kraftRpcCmd cmd;
    switch (status) {
    case KRAFT_RPC_STATUS_OK:
        /* An error reply requested for a NON-error status is a caller
         * bug.  The assert states that, but asserts are compiled out in
         * release builds and this arm had NO `break`/`return` under it —
         * so a release build fell straight through into the SELF_RUNID
         * arm below and DISCONNECTED the peer whose RPC had just
         * succeeded.  Terminate the arm explicitly, counted. */
        /* No assert ahead of the count: the sanitizer sweep runs a Debug
         * build, and an abort here would certify the abort while the
         * counted arm — the shipped posture — never ran.  One posture in
         * every build; the pin drives this arm and reads the count. */
        kraftNoteRpcReplySuppressed();
        kraftLogLine("[KRAFT-INTEGRITY] reply-error requested with OK status "
                     "(cmd=%s) — no reply sent, connection preserved; this is "
                     "a caller bug\n",
                     kraftRpcCmdName((uint64_t)rpc->cmd));
        return;
    case KRAFT_RPC_STATUS_REJECTED_SELF_RUNID:
        /* PROVEN-SAFE SILENCE: the "peer" is this very node (its own
         * runId came back to it), so there is no remote party that could
         * learn anything from a reply.  `disconnectSource` tells the
         * embedder's transport to retire the loop. */
        rpc->disconnectSource = true;
        return; /* just drop it, don't tell ourselves we're ourselves. */
    case KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH:
        cmd = KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH;
        break;
    case KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD:
        /* §5.1, Figure 2 AppendEntries RESULTS: "term — currentTerm, FOR
         * LEADER TO UPDATE ITSELF".  Carrying our term back IS the point
         * of this reply, and it is the ONLY channel by which a node that
         * has advanced past the leader can tell it so.
         *
         * This used to `return` without replying ("normal during
         * elections ... just ignore them"; the same comment conceded "we
         * shouldn't have this happen during current testing").  Silence
         * here is a permanent cluster wedge, and it was measured:
         *
         *   - a voter strands at a higher term (a TimeoutNow election
         *     that lost, or any campaign that could not win);
         *   - it rejects the live leader's lower-term AppendEntries HERE,
         *     and with no reply the leader never learns a higher term
         *     exists — it heartbeats at the old term forever (observed:
         *     last_leader_change 900 s stale while commit_index froze);
         *   - the stranded voter cannot fold back either, because folding
         *     rides processing an AE at term >= its own, and every AE it
         *     receives is BELOW its own;
         *   - so it never acks, and once two of three voters are in that
         *     state the group is permanently quorumless.
         *
         * Neither side can break that alone: the candidate's elections
         * cannot win (election restriction), and the §9.6 pre-vote gate
         * cannot help a node that is already a full candidate.  The
         * term-bearing rejection is the designed escape, and its enum
         * value (KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH, declared
         * as "Reply false if term < currentTerm (§5.1)") was reserved
         * from the start and simply never wired to anything.
         *
         * The recipient adopts the higher term and steps down in
         * kraftRpcProcess's §5.1 block BEFORE role dispatch, so this
         * reply never reaches the log-mismatch/catchup machinery and
         * cannot drive the nextIndex-decrement loop the IDX arm above
         * guards against.  A stale copy arriving after the leader has
         * already advanced lands on kraftRpcProcessLeader's `default`
         * arm and is ignored — the correct no-op. */
        cmd = KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH;
        kraftNoteStaleTermRejectionEnqueued();
        break;
    case KRAFT_RPC_STATUS_INVALID_SELF_ROLE:
        /* NO WIRE REPLY EXISTS for this status, and the placeholder that
         * stood here — `cmd = 99999` with a "no proper response yet!"
         * note — was strictly worse than silence: the command field is
         * documented as a ONE-BYTE protocol slot (see the kraftRpcCmd
         * declaration), so 99999 put an out-of-protocol command on the
         * wire, and every receiver-side diagnostic indexes the command
         * names table with it directly.
         *
         * No status raiser sets INVALID_SELF_ROLE anywhere in the tree,
         * so this arm is unreachable today — which is exactly why it
         * must fail CLOSED and LOUD rather than fabricate a frame the
         * protocol does not define.  If a future receiver needs to tell
         * a peer "wrong role for this RPC", give it a real enum value
         * and a handler; do not resurrect the placeholder. */
        kraftNoteRpcReplySuppressed();
        kraftLogLine(
            "[KRAFT-INTEGRITY] reply SUPPRESSED for status %s "
            "(request cmd=%s, our term=%" PRIu64 ", RPC term=%" PRIu64
            "): no protocol reply is defined for this status, so the "
            "peer learns nothing from us — it must rely on its own "
            "retry/timeout\n",
            kraftRpcStatusName(status), kraftRpcCmdName((uint64_t)rpc->cmd),
            (uint64_t)kraftNodeTermRelaxed(state->self), (uint64_t)rpc->term);
        return;
    case KRAFT_RPC_STATUS_REJECTED_VOTE_TERM_TOO_OLD:
    case KRAFT_RPC_STATUS_REJECTED_VOTE_ALREADY_VOTED:
    case KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT:
    /* A PAUSED node withholds its vote with a REPLY, never silence: the
     * candidate learns at once that this seat is standing down rather
     * than waiting out an election timeout for an answer that will not
     * come.  The wire reply is the same denial the other refusals
     * carry; the reason lives in the status and its counter. */
    case KRAFT_RPC_STATUS_REJECTED_VOTE_PARTICIPATION_PAUSED:
    /* A learner member is denied ANONYMOUSLY: the named NOT_A_MEMBER
     * reply would feed the requester's self-retire level, and a learner
     * has not left the group — its role is to receive and never vote.
     * The reason lives in the status and its counter. */
    case KRAFT_RPC_STATUS_REJECTED_VOTE_LEARNER:
        cmd = KRAFT_RPC_VOTE_REPLY_DENIED;
        break;
    default:
        /* Unmapped status.  The assert alone was a release-build hazard
         * of the worst kind on this path: with asserts compiled out,
         * control fell through to the send below with `cmd` STILL
         * UNINITIALISED, putting an arbitrary stack value on the wire as
         * a command byte.  Refuse to send anything, counted and named —
         * a new status that reaches here is a missing reply mapping, and
         * the counter is how it gets found.  No assert ahead of the
         * count, for the reason the OK arm gives. */
        kraftNoteRpcReplySuppressed();
        kraftLogLine("[KRAFT-INTEGRITY] reply SUPPRESSED: status %d has no "
                     "reply mapping (request cmd=%s) — nothing sent; add the "
                     "mapping\n",
                     (int)status, kraftRpcCmdName((uint64_t)rpc->cmd));
        return;
    }
    D("Sending error reply...");
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    /* THE SEND IDENTITY, overwritten AFTER Populate stamped this node's
     * clock: a refusal of an AppendEntries ECHOES that request's send
     * stamp, as the OK does, so the leader can tell an answer to a frame
     * it sent after an install from one sent before it
     * (leaderInstallLostOnLink_, rpcLeader.c).  Every other refused
     * command answers no AppendEntries and carries 0. */
    reply.timestamp =
        (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES) ? rpc->timestamp : 0;

    /* CRITICAL: For mismatch errors, echo back the FAILED previousIndex so the
     * leader knows which index to decrement from. Previously we sent our
     * highest index, which caused infinite loops when the leader decremented to
     * the same index that just failed.
     *
     * Example of the bug:
     *   1. Leader sends AppendEntries with previousIndex=45
     *   2. Follower doesn't have (45, term), rejects
     *   3. Follower sent previousIndex=46 (its highest) - WRONG!
     *   4. Leader decrements 46->45, resends with previousIndex=45
     *   5. Infinite loop!
     *
     * Fix: Echo the original rpc->previousIndex so leader decrements correctly.
     * Every refusal ECHOES (previousTerm stays 0) — but one:
     *
     * A VOTE REFUSED ON LOG CURRENCY CARRIES THE REFUSER'S LAST ENTRY in
     * (previousIndex, previousTerm): the entry the refusal just compared
     * (kraftStateReadLastLogEntry, rpcLogReadIsEqualOrGreaterThanSelf).
     * The wire names no reason — every vote refusal is one DENIED — so
     * this is how a candidate can REPORT a refusal on the log: a carried
     * entry that beats its own last entry by §5.4.1, which an echo (term
     * 0, the candidate's own index) never does.  The candidate decides
     * nothing from it (kraftForcedIntentNoteDenied).  When that read
     * fails here too the reply carries the echo, never an entry this
     * voter did not read. */
    reply.previousIndex = rpc->previousIndex;
    if (status == KRAFT_RPC_STATUS_REJECTED_VOTE_LOG_NOT_CURRENT) {
        kraftRpcUniqueIndex lastIndex = 0;
        kraftTerm lastTerm = 0;
        if (kraftStateReadLastLogEntry(state, &lastIndex, &lastTerm) ==
            KVIDX_OK) {
            reply.previousIndex = lastIndex;
            reply.previousTerm = lastTerm;
        }
    }

    /* THE REFUSER'S INSTALL FLOOR rides a log-match refusal's
     * `leaderCommit` (a plain carried value on a reply — a follower never
     * populates it), named EXPLICITLY by the arm that refuses
     * (kraftErrorReplyFloor): a SEAT names its bound, the covered index
     * below which no install may land, because entries can never make a
     * seat a member again; a committed conflict names its divergence
     * index, because entries can never replace an applied prefix
     * (rpcFollower.c).  Every other refusal names 0.  The leader records
     * it and ships one install at or above it (rpcLeader.c). */
    if (cmd == KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH) {
        reply.leaderCommit = installFloor;
    }

    reply.cmd = cmd;

    kraftRpcSendSingle(state, &reply, rpc->src);
}

/* ====================================================================
 * Apply logs to state machine
 * ==================================================================== */
/* Stack capacity for the per-entry copy taken out of the kvidx read
 * buffer before the embedder apply runs (fixed function-scope array +
 * heap fallback — the sanctioned no-VLA pattern).  Data entries for
 * keyed writes are typically well under this size. */
#define KRAFT_APPLY_ENTRY_COPY_STACK 512u

static uint64_t applyPassBudgetUs(const kraftState *state);

/* THE TRANSIENT HOLD'S RE-PROBE, and only that hold's.  A TRANSIENT hold
 * (a read miss, a failed copy, an embedder storage refusal) has no
 * completion edge to fire on, so it is re-probed on the apply pass
 * budget's own cadence — the heartbeat interval the election margin
 * implies (applyPassBudgetUs) — never on a picked constant.  An EDGE hold
 * (KRAFT_APPLY_HELD_EDGE) arms nothing: the embedder re-drives it on its
 * own release edge.  A later commit advance re-probes either kind first
 * (the successor edge), which leaves an armed-but-not-due clock correctly
 * not "due" in the re-drive discriminators. */
void kraftApplyRedriveArm(kraftState *state) {
    state->applyRedriveDueUs =
        kraftStateNowUs(state) + applyPassBudgetUs(state);
}

uint64_t kraftApplyRedriveDueUs(const kraftState *state) {
    return state->applyRedriveDueUs;
}

void kraftApplyRedriveClear(kraftState *state) {
    state->applyRedriveDueUs = 0;
}

void kraftApplyRedriveArmYield(kraftState *state) {
    /* Due NOW.  The clock's zero value means "unarmed", and a monotonic
     * microsecond reading of exactly zero is not a time this process
     * can observe after boot; the guard keeps the contract explicit. */
    const uint64_t now = kraftStateNowUs(state);
    state->applyRedriveDueUs = now ? now : 1;
}

/* Apply-pass budget tallies — library-wide, one process, every state
 * (the budget's meaning does not vary by state and the STATS surface
 * is per node). */
static _Atomic uint64_t g_apply_pass_budget_exits_total;
static _Atomic uint64_t g_apply_pass_budget_exit_backlog_max;

/* Sole-voter commits whose apply was handed to the owning thread
 * because the submitting one answered the inline-apply predicate true
 * (kraftInternals.apply.inline_unsafe).  EXPECTED NON-ZERO on a
 * single-voter group taking writes; each one is a commit that landed and
 * an apply that ran one re-drive later. */
static _Atomic uint64_t g_sole_voter_apply_deferred_total;

/* Applies the embedder HELD ON ITS OWN EDGE (KRAFT_APPLY_HELD_EDGE): each
 * one armed no clock.  Informational: a lagging embedder moves it. */
static _Atomic uint64_t g_apply_held_edge_total;

uint64_t kraftApplyHeldEdgeTotal(void) {
    return atomic_load_explicit(&g_apply_held_edge_total, memory_order_relaxed);
}

/* THE APPLY WINDOW (contract at kraftStateApplyWindowFull, kraft.h). */
static _Atomic uint64_t g_apply_window_append_withheld_total;
static _Atomic uint64_t g_catchup_declined_peer_window_full_total;

bool kraftStateApplyWindowFull(const kraftState *state) {
    if (!state || state->config.applyWindowEntries == 0) {
        return false;
    }
    const uint64_t commit = (uint64_t)kraftStateCommitIndexRelaxed(state);
    const uint64_t applied = (uint64_t)kraftStateLastAppliedRelaxed(state);
    return commit > applied &&
           commit - applied >= state->config.applyWindowEntries;
}

void kraftNoteApplyWindowAppendWithheld(void) {
    atomic_fetch_add_explicit(&g_apply_window_append_withheld_total, 1,
                              memory_order_relaxed);
}

void kraftNoteCatchupDeclinedPeerWindowFull(void) {
    atomic_fetch_add_explicit(&g_catchup_declined_peer_window_full_total, 1,
                              memory_order_relaxed);
}

uint64_t kraftApplyWindowAppendWithheldTotal(void) {
    return atomic_load_explicit(&g_apply_window_append_withheld_total,
                                memory_order_relaxed);
}

uint64_t kraftCatchupDeclinedPeerWindowFullTotal(void) {
    return atomic_load_explicit(&g_catchup_declined_peer_window_full_total,
                                memory_order_relaxed);
}

uint64_t kraftApplyPassBudgetExitsTotal(void) {
    return atomic_load_explicit(&g_apply_pass_budget_exits_total,
                                memory_order_relaxed);
}

uint64_t kraftApplyPassBudgetExitBacklogMax(void) {
    return atomic_load_explicit(&g_apply_pass_budget_exit_backlog_max,
                                memory_order_relaxed);
}

/* The pass budget in microseconds — see the config field's contract.
 * ONE heartbeat interval, read from the library's one derivation of it
 * (kraftLeaderHeartbeatIntervalMs: the embedder-supplied interval when
 * set, otherwise the interval the election margin IMPLIES), so the
 * apply pass and the leader's cadence can never disagree.  Never zero. */
static uint64_t applyPassBudgetUs(const kraftState *state) {
    return kraftLeaderHeartbeatIntervalMs(state) * 1000ULL;
}

bool kraftApplyRedriveDriveIfDue(kraftState *state, uint64_t now_us) {
    if (!state) {
        return false;
    }
    const uint64_t due = kraftApplyRedriveDueUs(state);
    if (!due || now_us < due) {
        return false;
    }
    /* Clear-then-drive: a re-hold or a further yield re-arms inside
     * the pass with its own deadline, so a persistent sink outage
     * retries at backoff cadence and a long catch-up resumes at tick
     * cadence, neither wedging nor spinning. */
    kraftApplyRedriveClear(state);
    kraftUpdateCommitIndex(state, kraftStateCommitIndexRelaxed(state));
    return true;
}

/* THE APPLY LOOP'S ENTRY READ: the entry at `index`, its own term and its
 * command, read under the log read lock and COPIED out before use.
 *
 * WHY A COPY.  The read borrows the kvidx adapter's shared statement
 * buffer, which any concurrent reader (the submit thread's
 * catchup-on-write, a heartbeat prev-lookup) invalidates by re-stepping
 * the statement.  Decoding the borrowed buffer unlocked let a concurrent
 * catchup rewrite the tail bytes mid-decode: the entry's executor stamp
 * misread as foreign, the executor double-folded its own numeric delta,
 * and the speculative-fold ledger falsely truncated a committed write
 * (whose client retry then committed it twice).  The critical section is
 * kvidxRead + memcpy only — the embedder's apply callback runs on the copy
 * AFTER release (logReadLock is a leaf; see the kraftState field
 * comment).
 *
 * THE ENTRY'S OWN TERM rides the same read (no extra I/O); the caller
 * records it for the embedder (kraftStateApplyingTerm) before any
 * callback of this index runs, and only once the index is not held.
 *
 * `stack` (KRAFT_APPLY_ENTRY_COPY_STACK bytes) holds a body that fits;
 * a larger one is heap, freed by the caller when `*out_copy != stack`.
 * An entry with no body answers READ with `*out_copy` NULL. */
typedef enum kraftApplyEntryRead {
    KRAFT_APPLY_ENTRY_READ = 0,
    KRAFT_APPLY_ENTRY_MISSED,      /* the read FAILED: a transient miss */
    KRAFT_APPLY_ENTRY_HOLE,        /* every read answered: no row there */
    KRAFT_APPLY_ENTRY_COPY_FAILED, /* the body could not be copied out */
} kraftApplyEntryRead;

static kraftApplyEntryRead
kraftApplyEntryCopyOut_(kraftState *state, const kraftRpcUniqueIndex index,
                        uint8_t stack[KRAFT_APPLY_ENTRY_COPY_STACK],
                        uint64_t *out_term, uint64_t *out_cmd,
                        uint8_t **out_copy, size_t *out_len) {
    const uint8_t *log = NULL;
    size_t len = 0;
    *out_term = 0;
    *out_copy = NULL;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError read =
        kvidxRead(KRAFT_ENTRIES(state), index, out_term, out_cmd, &log, &len);
    const bool retrieved = read == KVIDX_OK;
    uint8_t *copy = NULL;
    if (retrieved && log && len > 0) {
        copy = (len <= KRAFT_APPLY_ENTRY_COPY_STACK) ? stack : zmalloc(len);
        if (copy) {
            memcpy(copy, log, len);
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    *out_len = len;
    if (read == KVIDX_ERROR_NOT_FOUND) {
        return KRAFT_APPLY_ENTRY_HOLE;
    }
    if (!retrieved) {
        return KRAFT_APPLY_ENTRY_MISSED;
    }
    if (log && len > 0 && !copy) {
        return KRAFT_APPLY_ENTRY_COPY_FAILED;
    }
    *out_copy = copy;
    return KRAFT_APPLY_ENTRY_READ;
}

bool kraftApplyNextCommittedIndex(kraftState *state) {
    /* SINGLE-WRITER CONTRACT.  This body, kraftApplyCommitted and
     * kraftUpdateCommitIndex mutate state->commitIndex and
     * state->lastApplied with no internal lock.  Both are `_Atomic`, so
     * a cross-thread READER is well defined (their declarations name
     * the orders) — that qualifier buys VISIBILITY and nothing else
     * here, because the advance is a relaxed load followed by a release
     * store, deliberately not an atomic read-modify-write.  The
     * embedder MUST therefore still serialize EVERY commit-advance
     * driver — AE-recv (follower), leader quorum-advance, the re-drive
     * consumer, and any restart-replay / seed path — onto one thread
     * per kraftState (the loop/tick domain named in kraft.h "Thread
     * safety").  Concurrent drivers lose an update across that
     * load/store pair and double-apply one index or skip the next.
     * An embedder can enforce this by construction: steady state has a single
     * loop-thread driver (the embedder tick thread never writes apply
     * state — a forced configuration it appends there changes
     * membership, and the commit advance that follows runs on the loop
     * thread like any other), and its boot restart
     * path holds a boot-apply gate that keeps both recv and the
     * re-drive hook from driving until the persist-init thread's
     * seed+drain complete. */

    /* "A log entry is committed once the leader that created the entry
     * has replicated it on a majority of the servers."
     * Commit means 'log has been replicated across majority of cluster.'
     * Applied means 'log has been run on state machine.' */

    /* "If commitIndex > lastApplied:
     * increment lastApplied,
     * apply log[lastApplied] to state machine (§5.3)" */
    /* The apply loop owns this level: read RELAXED (this thread wrote
     * it), publish RELEASE so a cross-thread acquire of index i implies
     * the apply that produced it. */
    kraftStateLastAppliedStore(state, kraftStateLastAppliedRelaxed(state) + 1);

    /* EVERY INDEX IS APPLIED; NONE IS SKIPPED AS "SNAPSHOT-COVERED".
     * A CUT bound never stands above this loop's own frontier
     * (INV-APPLIED-FRONTIER-IS-APPLIED, at the install section): a
     * truncation cuts at or below lastApplied (kraftStateCutCapture), and
     * the install raises lastApplied to the bound it writes.  So the
     * index this pass reaches is above the bound, and the entry at it is
     * in the body — the cut never passes lastApplied, so lastApplied + 1
     * is never deleted.  A SEAT bound stands above a lastApplied of 0,
     * and a seat applies nothing: it refuses every AppendEntries, so its
     * commit index never moves (rpcFollower.c). */

    size_t len = 0;
    uint64_t cmd = 0;

    D("APPLYING index %" PRIu64 " to state machine!",
      kraftStateLastAppliedRelaxed(state));

    /* The entry, its term and its command, copied out under the log read
     * lock (kraftApplyEntryCopyOut_ states why a copy). */
    uint64_t entryTerm = 0;
    uint8_t entryStack[KRAFT_APPLY_ENTRY_COPY_STACK];
    uint8_t *entryCopy = NULL;
    const kraftApplyEntryRead read =
        kraftApplyEntryCopyOut_(state, kraftStateLastAppliedRelaxed(state),
                                entryStack, &entryTerm, &cmd, &entryCopy, &len);

    if (read == KRAFT_APPLY_ENTRY_COPY_FAILED) {
        /* Copy allocation failed — HOLD this index exactly like the
         * transient apply-false path below: roll back and retry on
         * the next commit-advance.  Never feed the unlocked
         * borrowed pointer to the apply callback. */
        D("HOLDING apply at %" PRIu64 ": entry copy alloc failed",
          kraftStateLastAppliedRelaxed(state));
        kraftStateLastAppliedStore(state,
                                   kraftStateLastAppliedRelaxed(state) - 1);
        kraftApplyRedriveArm(state);
        return false;
    }

    if (read == KRAFT_APPLY_ENTRY_HOLE) {
        /* A HOLE: every read answered and no row stands at an index at or
         * below commit.  No product path leaves one (the MISSED arm below
         * says why), so it is never counted or read as a transient miss:
         * it is named once by its own line, per index, and HELD exactly as
         * a miss is — the index is never consumed, and a repair that
         * rewrites it is applied by the same re-drive. */
        static _Thread_local const kraftState *holeNamedState;
        static _Thread_local kraftRpcUniqueIndex holeNamedIndex;
        const kraftRpcUniqueIndex held = kraftStateLastAppliedRelaxed(state);
        if (holeNamedState != state || holeNamedIndex != held) {
            holeNamedState = state;
            holeNamedIndex = held;
            kraftLogLine("[KRAFT-INTEGRITY] apply HELD at %" PRIu64
                         ": the log holds no entry there at or below commit "
                         "%" PRIu64 " (a hole, not a failed read)\n",
                         (uint64_t)held,
                         (uint64_t)kraftStateCommitIndexRelaxed(state));
        }
        kraftStateLastAppliedStore(state, held - 1);
        kraftApplyRedriveArm(state);
        return false;
    }

    if (read == KRAFT_APPLY_ENTRY_MISSED) {
        /* The read FAILED.  Its reachable shape is a TRANSIENT refusal
         * of the read (BUSY as LOCKED, IOERR as IO; a failed read is
         * never absence): no product path leaves an index between the log's
         * first and last absent — every append is at the tail + 1 (the
         * leader's mint, the forced append, the standalone mint) or
         * contiguous after a matched previous entry (the follower, whose
         * leader read its batch by consecutive index from a gapless log),
         * every delete takes a prefix through the door, a suffix from a
         * conflict, or the whole body at an install, each one
         * transaction, and a crash keeps a prefix of the commit order
         * (WAL mode at NORMAL or FULL, the weakest pragma any consensus
         * log runs).  The follower's commit index never passes an index
         * it holds, and the leader's never passes its own log.
         *
         * HOLD: roll lastApplied back and arm the re-drive.  The held
         * index is read again by the next commit ADVANCE (a leaderCommit
         * above this commitIndex; a heartbeat at the same commit does not
         * enter the apply loop) or by the armed re-drive's consumer, the
         * owner's pass (kraftApplyRedriveDriveIfDue, through the
         * embedder's owner-side re-drive hook).  Silently
         * `continue`ing here was a data-loss bug: the index was
         * consumed, never applied. */
        D("HOLDING apply at %" PRIu64 ": entry not in kvidx; "
          "waiting for catchup",
          kraftStateLastAppliedRelaxed(state));
        kraftStateLastAppliedStore(state,
                                   kraftStateLastAppliedRelaxed(state) - 1);
        /* The catchup pump normally re-drives this, but a 1-voter
         * group HAS no pump — the arm covers it either way (a
         * stale arm costs one no-op re-drive). */
        kraftApplyRedriveArm(state);
        return false;
    }

    /* THE TERM THE EMBEDDER READS for this index, through `apply` and
     * `notify_applied` alike (kraft.h, `appliedEntryTerm`): the entry's
     * own, from the read above. */
    state->appliedEntryTerm = (kraftTerm)entryTerm;

    /* Set true when the embedder asks us to HOLD this index (transient
     * apply failure).  A bare `break` inside the switch only exits the
     * switch — we must also break the enclosing while so we stop trying
     * to apply later (ordered) entries until this one durably lands. */
    bool holdApply = false;

    /* Now act on our STORAGE commands retrieved from the persistent log */
    switch ((kraftStorageCmd)cmd) {
    case KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START:
        /* Joint consensus START — a commit-advance marker here.  The
         * in-memory membership transition runs at APPEND time (live:
         * kraftRpcJointConsensusFold via the rpcLeader/
         * rpcFollower entryNewlyAppended path) or is rebuilt at BOOT
         * by kraftReconstructMembershipReadFromLog (which walks the whole
         * persisted log, not just the un-applied replay tail — the
         * membership state is in-memory only, so a config entry that
         * was already applied-and-persisted before a crash sits BELOW
         * the restart applied-frontier and would never be re-walked
         * here).  This apply case must stay a no-op so a steady-state
         * follower AE batch that already finalized the round at append
         * time is not re-entered when kraftApplyCommitted later walks the pair.
         */
        D("Applied JOINT_CONSENSUS_START at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    case KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END:
        /* Joint consensus END — commit-advance marker; see the START
         * case.  The OLD->NEW swap and the round's irrevocable effects
         * ran in the COMMIT funnel (kraftRpcConfigUndoDiscardCommitted,
         * called from kraftUpdateCommitIndex immediately before this
         * drain), or at boot from kraftReconstructMembershipReadFromLog.
         * Keying them off APPLY instead would tie a membership
         * transition to a watermark the embedder's hold / re-drive
         * machinery can stall. */
        D("Applied JOINT_CONSENSUS_END at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    case KRAFT_STORAGE_CMD_APPEND_ENTRIES: {
        const kraftApplyVerdict verdict =
            state->internals.data.apply
                ? state->internals.data.apply(state, entryCopy, len)
                : KRAFT_APPLY_APPLIED;
        if (verdict != KRAFT_APPLY_APPLIED) {
            /* HELD: do NOT consume this index — roll lastApplied back and
             * stop, exactly as the kvidxRead-miss path above does, so a
             * committed entry is never left with no durable row (the #1317
             * replication-apply gap).  notify_applied is NOT fired, so the
             * client +OK waits until the row truly exists.  holdApply
             * breaks the enclosing while (a bare switch break would loop
             * and busy-spin this same index).
             *
             * The two holds differ only in who re-drives: a TRANSIENT hold
             * arms the re-drive clock on the apply pass budget's cadence;
             * an EDGE hold arms NOTHING, because the embedder registered a
             * re-drive of this state on its own release edge (contract at
             * internals.data.apply).  A later commit advance re-probes
             * either one first. */
            kraftStateLastAppliedStore(state,
                                       kraftStateLastAppliedRelaxed(state) - 1);
            holdApply = true;
            if (verdict == KRAFT_APPLY_HELD_TRANSIENT) {
                kraftApplyRedriveArm(state);
            } else {
                atomic_fetch_add_explicit(&g_apply_held_edge_total, 1,
                                          memory_order_relaxed);
            }
            break;
        }
        if (state->internals.data.notify_applied) {
            state->internals.data.notify_applied(
                state, kraftStateLastAppliedRelaxed(state));
        }
        break;
    }
    case KRAFT_STORAGE_CMD_NOOP_ON_ELECTION:
        /* Raft thesis §5.4.2 newly-elected-leader no-op marker.
         * Pure commit-advance entry — no data, no embedder apply
         * hook, no commit-await wake (no client is blocked on
         * this index).  Logged for traceability. */
        D("Applied NOOP_ON_ELECTION at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    case KRAFT_STORAGE_CMD_LOCAL_INDEX:
        /* A standalone embedder's data write's index placeholder: the
         * bytes live in the embedder's own store and were durable
         * before this row was, so there is nothing to apply.  Pure
         * commit-advance, like the election no-op; the completed-index
         * notify below still fires, which is what releases an await
         * bound to this index. */
        D("Applied LOCAL_INDEX at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    case KRAFT_STORAGE_CMD_CONFIG_GENESIS:
        /* The genesis configuration took effect when it was folded (at
         * the bootstrap, at append, or at the boot fold); applying it
         * only advances the commit position. */
        D("Applied CONFIG_GENESIS at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    case KRAFT_STORAGE_CMD_CONFIG_FORCED: {
        /* A forced whole configuration took effect when it was folded
         * (on the forcing member at its append, on every other survivor
         * at its append, and at the boot fold), exactly as the genesis
         * entry does; applying it advances the commit position and hands
         * the ROW to the embedder (internals.data.apply_forced), whose
         * effect for the members the entry left out belongs at this
         * index.  A HELD verdict is the data apply's hold: the index is
         * not consumed, nothing is notified, and the loop stops. */
        if (state->internals.data.apply_forced && entryCopy && len > 0) {
            const kraftApplyVerdict verdict =
                state->internals.data.apply_forced(
                    state, kraftStateLastAppliedRelaxed(state), entryCopy, len);
            if (verdict != KRAFT_APPLY_APPLIED) {
                kraftStateLastAppliedStore(
                    state, kraftStateLastAppliedRelaxed(state) - 1);
                holdApply = true;
                if (verdict == KRAFT_APPLY_HELD_TRANSIENT) {
                    kraftApplyRedriveArm(state);
                } else {
                    atomic_fetch_add_explicit(&g_apply_held_edge_total, 1,
                                              memory_order_relaxed);
                }
                break;
            }
        }
        D("Applied CONFIG_FORCED at index %" PRIu64,
          kraftStateLastAppliedRelaxed(state));
        break;
    }
    default:
        D("Attempted log cmd: %" PRIu64 " with len: %zu", cmd, len);
        assert(NULL && "Invalid log cmd!");
    }

    /* The copied entry bytes are consumed by the switch above (the
     * APPEND_ENTRIES apply and the forced row's hook read them); release
     * the heap copy on EVERY continuation — including the holdApply
     * break below. */
    if (entryCopy && entryCopy != entryStack) {
        zfree(entryCopy);
    }

    /* Embedder asked us to hold this index — stop applying (entries are
     * ordered; we cannot apply past a held index).  lastApplied was already
     * rolled back inside the case. */
    if (holdApply) {
        return false;
    }

    /* Report EVERY completed index to the embedder's notify hook,
     * not just data entries: the hook is a monotonic
     * applied-through watermark (commit-await wakeups, and the
     * embedder's pending-write supersession detection — a control
     * entry committing at an index PROVES no other entry can ever
     * commit there, which is exactly the signal a speculative
     * executor needs to roll back an orphaned pre-commit fold).
     * The APPEND_ENTRIES case already notified right after its
     * apply; skip the duplicate. */
    if ((kraftStorageCmd)cmd != KRAFT_STORAGE_CMD_APPEND_ENTRIES &&
        state->internals.data.notify_applied) {
        state->internals.data.notify_applied(
            state, kraftStateLastAppliedRelaxed(state));
    }

    /* Materialization frontier (post-completion).  Reached ONLY on
     * a completing iteration: APPEND_ENTRIES whose data.apply returned true
     * (so the embedder's WAL write AND apply-mailbox enqueue ran before
     * this point), a CONFIG_FORCED whose apply_forced hook answered
     * APPLIED (or has no hook), or a NOOP_ON_ELECTION / JOINT_CONSENSUS /
     * LOCAL_INDEX control index (nil effect).  The kvidx-miss path `break`s
     * before the switch and the apply-false path set holdApply (handled above),
     * so a rolled-back index never bumps M.  The release store publishes the
     * preceding enqueue/append so a cross-thread acquire of M >= i implies that
     * index i's effect is irrevocably in flight to the MAP — the invariant the
     * cross-shard read barrier relies on (it never reads a
     * committed-but-unmaterialised operand). */
    atomic_store_explicit(&state->materializedIndex,
                          kraftStateLastAppliedRelaxed(state),
                          memory_order_release);
    /* Wake edge AFTER the release store: an embedder waiter that
     * re-checked M under its own lock either saw this store (no
     * park) or is linked for this sweep to find. */
    if (state->internals.data.notify_materialized) {
        state->internals.data.notify_materialized(
            state, kraftStateLastAppliedRelaxed(state));
    }
    return true;
}

/* THE STANDALONE COMMIT ADVANCE (contract at the declarations, rpc.h).
 * Standalone commitIndex advances only in the two functions below, called
 * by the two standalone mint arms on the owner, and in the embedder's boot
 * drain. */
void kraftStandaloneCommitThrough(kraftState *state,
                                  const kraftRpcUniqueIndex through) {
    if (through > kraftStateCommitIndexRelaxed(state)) {
        kraftStateCommitIndexStore(state, through);
    }
    /* THE SAME COMMIT FUNNEL the raft path reaches through
     * kraftUpdateCommitIndex: a config transition's undo record is dead
     * once its index commits, and a JOINT_CONSENSUS_END's commit
     * transition (the OLD<-NEW swap and its effects) is due there.
     * Without this call a config entry replayed into a standalone state at
     * boot would sit in an END phase forever.  A no-op when the journal is
     * empty, which is every ordinary standalone mint. */
    kraftRpcConfigUndoDiscardCommitted(state);
    /* THE shared per-index body: the same locked read+copy, HOLD arms,
     * command dispatch, notify and materialisation store as
     * kraftApplyCommitted, so the loops cannot drift.  NO pass budget (rpc.h
     * states why). */
    while (kraftStateCommitIndexRelaxed(state) >
           kraftStateLastAppliedRelaxed(state)) {
        if (!kraftApplyNextCommittedIndex(state)) {
            /* HELD: rolled back and armed inside the body; the next
             * mint's pass re-probes the held index. */
            break;
        }
    }
}

void kraftStandaloneCommitWriterRange(kraftState *state,
                                      const kraftRpcUniqueIndex from,
                                      const kraftRpcUniqueIndex through,
                                      const kraftTerm term) {
    if (through < from) {
        return;
    }
#ifndef NDEBUG
    /* THE ROWS' KIND, read in debug builds over the whole range: the path
     * below performs no row's command, so a row of another kind (an
     * APPEND_ENTRIES row would never reach the embedder's apply hook) or a
     * row the writer reported and did not write is its contract broken.
     * A read that FAILED judges nothing: a failed read is never absence
     * and never a kind. */
    for (kraftRpcUniqueIndex idx = from; idx <= through; idx++) {
        uint64_t rowTerm = 0;
        uint64_t rowCmd = 0;
        const uint8_t *rowData = NULL;
        size_t rowLen = 0;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError rowRead = kvidxRead(
            KRAFT_ENTRIES(state), idx, &rowTerm, &rowCmd, &rowData, &rowLen);
        pthread_mutex_unlock(&state->logReadLock);
        assert(rowRead != KVIDX_ERROR_NOT_FOUND &&
               "a standalone writer reported an index it wrote no row at");
        assert((rowRead != KVIDX_OK ||
                (kraftStorageCmd)rowCmd == KRAFT_STORAGE_CMD_LOCAL_INDEX) &&
               "a standalone writer minted a row that is not LOCAL_INDEX");
        assert((rowRead != KVIDX_OK || (kraftTerm)rowTerm == term) &&
               "a standalone writer minted a row under another term");
    }
#endif
    /* applied at `from - 1` means nothing is held and nothing waits below
     * the range: commit stands at most at the tail `from - 1` and at least
     * at applied.  Anything else is the walk, which re-probes a held index
     * before any later one. */
    if (kraftStateLastAppliedRelaxed(state) != from - 1) {
        kraftStandaloneCommitThrough(state, through);
        return;
    }
    if (through > kraftStateCommitIndexRelaxed(state)) {
        kraftStateCommitIndexStore(state, through);
    }
    kraftRpcConfigUndoDiscardCommitted(state);
    /* THE PER-INDEX BODY'S LOCAL_INDEX TAIL, ONCE AT `through`, in its own
     * order: applied (release), the applying term, the applied edge,
     * materialized (release), the materialized edge.  The writer committed
     * every row's data before it returned, so materialized at `through`
     * keeps M's contract (an index at or below it has its effect in
     * place). */
    kraftStateLastAppliedStore(state, through);
    state->appliedEntryTerm = term;
    if (state->internals.data.notify_applied) {
        state->internals.data.notify_applied(state, through);
    }
    atomic_store_explicit(&state->materializedIndex, through,
                          memory_order_release);
    if (state->internals.data.notify_materialized) {
        state->internals.data.notify_materialized(state, through);
    }
}

/* THE bounded apply pass.  Walks committed indices through the shared
 * per-index body until caught up, HELD, or the pass budget is spent.
 *
 * THE BOUND.  This runs on the state's owner (kraft.h, `ownerId`), the
 * thread that serves the state's frames (kraftRpcProcess ->
 * kraftUpdateCommitIndex),
 * and one embedder apply may wait a storage-acquisition budget; an
 * unbounded walk over a catch-up backlog therefore held the only
 * thread able to stamp leader contact for longer than an election
 * window — a healthy follower campaigned, the leader retried and
 * truncated (the RECV STALL cascade).  The budget is the embedder's
 * heartbeat interval (config.applyPassBudgetMs — see its contract):
 * yielding at heartbeat cadence keeps the loop free to observe each
 * heartbeat, the exact quantity the election margin protects.
 *
 * PROGRESS.  The budget is consulted only AFTER at least one index has
 * completed in this pass, so every pass advances the frontier by >= 1
 * and a finite backlog is applied in finitely many passes under any
 * budget value.  The yield happens at the loop TOP with lastApplied on
 * a completed index: no rollback, no notify, no materialisation store
 * — apply order, exactly-once and monotonicity are those of the body.
 *
 * RESUMPTION is the re-drive clock (kraftApplyRedriveArmYield: due
 * now), consumed by the embedder's detector -> owning-thread hook ->
 * kraftApplyRedriveDriveIfDue; a commit advance arriving first
 * re-enters here directly (the successor edge).  Either way the wake
 * is NAMED by the yield itself — a bounded self-request, never the
 * next unrelated write.
 *
 * ONE EXIT.  The pass leaves through one point whichever way it ends —
 * the budget's yield, a HELD index, or caught up — because that point
 * is the leader's APPLY EDGE: this pass is the only writer of a
 * leader's materializedIndex, and min(commit, materializedIndex) is the
 * ceiling its install producer cuts under, so a declined install that
 * waits on the ceiling is re-asked from here
 * (kraftLeaderInstallAwaitApplyEdge) — a yield included, whose pass
 * advanced the ceiling before it stopped. */
void kraftApplyCommitted(kraftState *state) {
    const uint64_t budget_us = applyPassBudgetUs(state);
    /* The budget reads the STATE'S clock, like every other kraft time
     * (contract at kraftInternals.clock).  In production that clock is
     * real time, so the budget bounds how long the pass holds the owner
     * thread.  Under a simulator, apply time is whatever the simulation
     * says it is: an embedder's apply that takes time advances the
     * simulation's clock (the harness's slow apply does), so where a pass
     * yields is a function of the seed alone and a seed replays the same
     * on every build. */
    const uint64_t t0_us = kraftStateNowUs(state);
    uint64_t applied_this_pass = 0;
    while (kraftStateCommitIndexRelaxed(state) >
           kraftStateLastAppliedRelaxed(state)) {
        if (applied_this_pass > 0 &&
            kraftElapsed(kraftStateNowUs(state), t0_us) >= budget_us) {
            const uint64_t backlog = kraftStateCommitIndexRelaxed(state) -
                                     kraftStateLastAppliedRelaxed(state);
            atomic_fetch_add_explicit(&g_apply_pass_budget_exits_total, 1,
                                      memory_order_relaxed);
            uint64_t seen = atomic_load_explicit(
                &g_apply_pass_budget_exit_backlog_max, memory_order_relaxed);
            while (backlog > seen &&
                   !atomic_compare_exchange_weak_explicit(
                       &g_apply_pass_budget_exit_backlog_max, &seen, backlog,
                       memory_order_relaxed, memory_order_relaxed)) {
            }
            D("YIELDING apply pass at %" PRIu64 " (backlog %" PRIu64
              ", applied %" PRIu64 " this pass)",
              kraftStateLastAppliedRelaxed(state), backlog, applied_this_pass);
            kraftApplyRedriveArmYield(state);
            /* To the one exit: the loop condition held at this top, so
             * lastApplied < commitIndex there and the disarm below reads
             * false — the yield's arm stands. */
            break;
        }
        if (!kraftApplyNextCommittedIndex(state)) {
            /* HELD — the body rolled back and armed the re-drive. */
            break;
        }
        applied_this_pass++;
    }

    /* Fully caught up ⇒ no hold outstanding ⇒ disarm the re-drive
     * clock so the maintenance detector goes quiet.  A pass that
     * exited via a hold or a yield left lastApplied < commitIndex and
     * its arm in place. */
    if (kraftStateLastAppliedRelaxed(state) ==
        kraftStateCommitIndexRelaxed(state)) {
        kraftApplyRedriveClear(state);
    }
    kraftLeaderInstallAwaitApplyEdge(state);
}

/* Deferred, not skipped: apply is level-driven from commitIndex, so arming
 * the re-drive due NOW hands the whole backlog to the state's owner (the
 * writer of lastApplied) on its next pass.  The same clock the yield and hold
 * arms use, so there is one resumption path rather than two. */
void kraftApplyCommittedDefer(kraftState *state) {
    atomic_fetch_add_explicit(&g_sole_voter_apply_deferred_total, 1,
                              memory_order_relaxed);
    kraftApplyRedriveArmYield(state);
}

void kraftUpdateCommitIndex(kraftState *state, kraftRpcUniqueIndex N) {
    /* It doesn't make sense to commit at index 0, but this runs
     * when a follower has no data and receives a heartbeat. */
    if (N == 0) {
        return;
    }
    (void)kraftCommitIndexAdvance(state, N);
    kraftApplyCommitted(state);
}

/* THE COMMIT FUNNEL: every advance of a state with peers is this one. */
bool kraftCommitIndexAdvance(kraftState *state, kraftRpcUniqueIndex N) {
    /* commitIndex is monotone non-decreasing (Raft §5.3; see the
     * kraftState.commitIndex field comment "increases monotonically").
     * Advance it only when N moves it forward: a stale or reordered
     * call — e.g. a restart-replay drain carrying a local watermark
     * that recv catchup has already surpassed — must NEVER regress it.
     * Regression would strand lastApplied > commitIndex and re-drive
     * already-applied indices.  A caller applies even where N does not
     * advance, so a same-index heartbeat re-drives any index left HELD by a
     * transient apply-false (the hold-and-retry path above depends on a
     * later call re-invoking the pass). */
    const bool moved = N > kraftStateCommitIndexRelaxed(state);
    if (moved) {
        D("NODE %" PRIu64 ": UPDATING COMMIT INDEX FROM %" PRIu64
          " TO %" PRIu64,
          state->self->nodeId, kraftStateCommitIndexRelaxed(state), N);
        kraftStateCommitIndexStore(state, N);
        /* F(term) latch — one-shot per term, in THE commit funnel so
         * every advance path is covered (the leader quorum rule, the
         * single-voter instant advance, and the follower leaderCommit
         * rule, whose latch is inert but correct: the test is entry-term
         * vs OWN term either way).
         * Once latched for the current term the guard makes this a
         * single load per call. */
        const kraftTerm cur = kraftNodeTermRelaxed(state->self);
        if (atomic_load_explicit(&state->termCommitTerm,
                                 memory_order_relaxed) != cur) {
            kraftTerm tailTerm = 0;
            const uint8_t *tcDummy;
            size_t tcDummyLen;
            uint64_t tcDummyCmd;
            /* logReadLock: scalar-only read (the entry's term).  A term
             * not read latches nothing; the next commit advance reads
             * again. */
            pthread_mutex_lock(&state->logReadLock);
            const bool tcFound =
                kvidxRead(KRAFT_ENTRIES(state), N, &tailTerm, &tcDummyCmd,
                          &tcDummy, &tcDummyLen) == KVIDX_OK;
            pthread_mutex_unlock(&state->logReadLock);
            if (tcFound && tailTerm == cur) {
                atomic_store_explicit(&state->termCommitIndex, N,
                                      memory_order_relaxed);
                atomic_store_explicit(&state->termCommitTerm, cur,
                                      memory_order_release);
            }
        }
    }

    /* THE COMMIT HALF of the joint-consensus transitions.  A config
     * entry at or below commitIndex can never be truncated, so its undo
     * record is dead weight — and an END record's deferred irrevocable
     * effects (peer GOAWAY, notify_self_removed, the removed leader's
     * step-down and timer stops) are exactly due now, which is where
     * Ongaro §4.2.2 places them.  Discarding on COMMIT rather than on
     * apply is deliberate: apply is driven by commitIndex today, but the
     * hold / re-drive machinery can stall the applied watermark, and a
     * journal tied to a stallable watermark would keep undo records for
     * transitions no truncation can ever reach.  Runs BEFORE any apply
     * so the membership an entry applies against is the committed one, and
     * whether or not N moved: a refused swap is tried again here. */
    kraftRpcConfigUndoDiscardCommitted(state);
    return moved;
}

uint64_t kraftSoleVoterApplyDeferredTotal(void) {
    return atomic_load_explicit(&g_sole_voter_apply_deferred_total,
                                memory_order_relaxed);
}

/* ====================================================================
 * Pending-config-transition undo journal
 *
 * See the kraftConfigUndo contract in kraft.h for WHY this exists (the
 * second half of Ongaro §4.1) and rpc.h for the entry-point contract.
 * Everything below runs on the state's single log/commit writer thread.
 * ==================================================================== */

/* Is the log entry at `idx` a JOINT_CONSENSUS_START?  The discriminator
 * that separates a window orphaned by a log removal from a genuine
 * two-rounds-open corruption; also the physical-presence half of the
 * END re-emit's idempotency proof (rpcLeader.c). */
kvidxError kraftLogReadHoldsConfigStartAt(kraftState *state,
                                          kraftRpcUniqueIndex idx) {
    if (idx == 0) {
        return KVIDX_ERROR_NOT_FOUND;
    }

    uint64_t cmd = 0;
    const uint8_t *data = NULL;
    size_t len = 0;
    /* logReadLock: scalar-only probe (the entry's cmd); the borrowed
     * data pointer is never dereferenced. */
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError got =
        kvidxRead(KRAFT_ENTRIES(state), idx, NULL, &cmd, &data, &len);
    pthread_mutex_unlock(&state->logReadLock);

    if (got != KVIDX_OK) {
        return got; /* absent, or the read's failure: never "no START" */
    }
    return cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START
               ? KVIDX_OK
               : KVIDX_ERROR_NOT_FOUND;
}

/* Does a JOINT_CONSENSUS_END sit anywhere in (afterIdx, throughIdx]?
 *
 * ONE implementation, two questions (rpc.h contract).  The producer
 * asks it unbounded — "does this round already have an END anywhere
 * above its START" — which is the durable half of INV-JOINT-ONE-END's
 * uniqueness claim, covering a window index restored by replay rather
 * than set by a live append.  The apply side asks it bounded by the
 * arriving entry's own index — "was this round already ended BELOW the
 * END I am holding" — which separates a duplicate END from the first
 * one.  A shared scan rather than two, so a future change to what an
 * END looks like in the log cannot land at one caller and miss the
 * other.
 *
 * Scalar-only probing: the borrowed entry pointer is never
 * dereferenced.  Takes logReadLock internally — never call it holding
 * that lock. */
kvidxError kraftLogReadHoldsJointEndInRange(
    kraftState *state, const kraftRpcUniqueIndex afterIdx,
    const kraftRpcUniqueIndex throughIdx, kraftRpcUniqueIndex *outFoundIdx) {
    if (outFoundIdx) {
        *outFoundIdx = 0;
    }
    if (!state) {
        return KVIDX_ERROR_NOT_FOUND;
    }

    kvidxError found = KVIDX_ERROR_NOT_FOUND;
    pthread_mutex_lock(&state->logReadLock);
    uint64_t hi = (uint64_t)throughIdx;
    if (hi == 0) {
        const kvidxError max = kvidxReadMaxKey(KRAFT_ENTRIES(state), &hi);
        if (max == KVIDX_ERROR_NOT_FOUND) {
            hi = 0;
        } else if (max != KVIDX_OK) {
            pthread_mutex_unlock(&state->logReadLock);
            return max;
        }
    }
    for (uint64_t idx = (uint64_t)afterIdx + 1; idx <= hi; idx++) {
        uint64_t cmd = 0;
        const uint8_t *data = NULL;
        size_t len = 0;
        const kvidxError row =
            kvidxRead(KRAFT_ENTRIES(state), idx, NULL, &cmd, &data, &len);
        if (kvidxReadFailed(row)) {
            /* A failed row is never "no END": the scan stops here. */
            found = row;
            break;
        }
        if (row == KVIDX_OK && cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END) {
            found = KVIDX_OK;
            if (outFoundIdx) {
                *outFoundIdx = (kraftRpcUniqueIndex)idx;
            }
            break;
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    return found;
}

/* Append one record.  Growth is geometric and unbounded by design — the
 * live length is the number of config entries in the uncommitted log
 * suffix, which Raft already bounds. */
static bool configUndoPush(kraftState *state, const kraftConfigUndo *rec) {
    /* THE JOURNAL IS PART OF THE MEMBERSHIP OBJECT, and this is its one
     * growth site — so a future transition recorded outside the
     * critical section is named here rather than found by a sanitizer
     * a build later (kraft.h,
     * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION). */
    kraftMembershipAssertInSection(state, "configUndoPush");

    /* THE GROWTH-FAILURE ARM'S INDUCER (kraft.h,
     * `config.testConfigUndoPushRefuseNext`): the one allocator result
     * this arm exists for is a NULL an embedder whose allocator crashes
     * on exhaustion never returns, so the runner takes the arm through
     * this seam instead.  Consumed one push at a time; 0 in production. */
    uint32_t refuseLeft = atomic_load_explicit(
        &state->config.testConfigUndoPushRefuseNext, memory_order_relaxed);
    while (refuseLeft > 0 &&
           !atomic_compare_exchange_weak_explicit(
               &state->config.testConfigUndoPushRefuseNext, &refuseLeft,
               refuseLeft - 1, memory_order_relaxed, memory_order_relaxed)) {
    }
    const bool refuse = refuseLeft > 0;

    if (refuse || state->configUndoCount == state->configUndoCap) {
        const size_t newcap =
            state->configUndoCap ? state->configUndoCap * 2 : 4;
        kraftConfigUndo *grown =
            refuse ? NULL
                   : zrealloc(state->configUndo, newcap * sizeof(*grown));
        if (!grown) {
            /* Without a record this transition is not revertible.  Say so
             * once, loudly: the alternative (silently dropping it) is the
             * pre-rollback behaviour whose failure mode is an abort under
             * truncation. */
            kraftLogLine("[KRAFT-INTEGRITY] config-undo journal grow FAILED at "
                         "index %" PRIu64
                         " — this transition is NOT revertible "
                         "if the entry is later removed from the log\n",
                         (uint64_t)rec->idx);
            return false;
        }
        state->configUndo = grown;
        state->configUndoCap = newcap;
    }

    state->configUndo[state->configUndoCount] = *rec;
    state->configUndoCount++;
    return true;
}

/* Snapshot the current NODES_OLD pointer list into a freshly allocated
 * array, with the same members' ids as VALUES in a parallel array
 * (`kraftConfigUndo::priorOldIds`).  A zero-length membership yields a
 * NULL list with count 0, which every consumer below handles.
 *
 * `*outCaptured` says whether the record describes C_old: false when a
 * non-empty C_old could not be copied, or its ids could not be.  The
 * caller raises the journal's completeness count on false, in the same
 * section, because a record whose C_old is missing or cannot name what
 * a later scrub removes is a record no reader of the journal may trust.
 * The pointer list survives an id-copy failure, so the commit transition
 * behaves exactly as it did before ids existed. */
static kraftNode **configUndoCopyOldNodes(kraftState *state, size_t *outCount,
                                          uint64_t **outIds,
                                          bool *outCaptured) {
    const uint32_t count = vecPtrCount(NODES_OLD_NODES(state));
    *outCount = 0;
    *outIds = NULL;
    *outCaptured = true;
    if (count == 0) {
        return NULL;
    }

    kraftNode **copy = zcalloc(count, sizeof(*copy));
    if (!copy) {
        *outCaptured = false;
        return NULL;
    }
    uint64_t *ids = zcalloc(count, sizeof(*ids));
    if (!ids) {
        *outCaptured = false;
    }
    size_t written = 0;
    for (uint32_t i = 0; i < count; i++) {
        void *raw = NULL;
        if (vecPtrGet(NODES_OLD_NODES(state), i, &raw) == VEC_OK && raw) {
            if (ids) {
                ids[written] = (uint64_t)((kraftNode *)raw)->nodeId;
            }
            copy[written++] = (kraftNode *)raw;
        }
    }

    *outCount = written;
    *outIds = ids;
    return copy;
}

/* THE JOURNAL'S COMPLETENESS COUNT (kraft.h, `configUndoPushFailed`):
 * one transition above commit this journal cannot reproduce.  Raised
 * only inside the section that decided the record, never lowered. */
static void configUndoNoteIncomplete_(kraftState *state,
                                      const kraftRpcUniqueIndex idx,
                                      const char *why) {
    kraftMembershipAssertInSection(state, "configUndoNoteIncomplete_");
    state->configUndoPushFailed += 1;
    kraftLogLine("[KRAFT-INTEGRITY] config-undo journal INCOMPLETE at index "
                 "%" PRIu64 " (%s) — a truncation of this entry can no "
                 "longer be enumerated from the journal\n",
                 (uint64_t)idx, why ? why : "unnamed");
}

/* THE DEPARTING LEADER'S PUBLICATION — the mirror, at the SURVIVING
 * members, of the farewell the loop above sends to the departing ones
 * (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT, kraft.h).
 *
 * The caller has just established a commit at or above the END's index
 * and is about to resign on it, so the members of the NEW baseline are
 * in a state nothing else can resolve: they hold the END APPENDED and
 * UNCOMMITTED (the END's own broadcast carried the commit value as it
 * stood BEFORE the ack that committed it), the phase the append opened
 * makes C_new alone the deciding set, and the one node that could
 * advance them is the one running this function.  From the instant it
 * steps down there is no producer of that commit anywhere: the swap
 * has installed C_new, the heartbeat timer stops two statements below,
 * and a member of C_new may not even exist yet (a round that renames a
 * node names an address no process answers at until the operator moves
 * it).
 *
 * ONE FRAME PER ADDRESSABLE MEMBER, and the frame is the farewell's —
 * entry-less, a REAL (index, term) pair out of this leader's own log,
 * `leaderCommit` as this transition has just advanced it.  The
 * receiver honours it through the ordinary follower leaderCommit rule,
 * whose caps are proofs about the LEADER's log and say nothing about
 * membership, which is the same width the departing members' farewell
 * rides (the deliberate wider-than-quorum replication of the NEW
 * phase).  Nothing about quorum, votes or the log is touched here.
 *
 * SENT WHILE STILL THE LEADER, which is why the caller invokes it as
 * the first act of the step-down arm rather than after: this is the
 * ordinary leader send path, taken one instant before that path stops
 * existing for this node.
 *
 * `endIndex` is the round's END, carried in from the caller's record
 * because the finalize that ran first cleared the phase field that
 * used to name it — the diagnostics here must name the round, and a
 * zero read out of the cleared field would name nothing. */
static void configUndoPublishSelfRemovedCommit(kraftState *state,
                                               kraftRpcUniqueIndex endIndex) {
    vecPtr *const baseline = NODES_OLD_NODES(state);
    const uint32_t count = vecPtrCount(baseline);
    uint32_t published = 0;
    uint32_t uncontacted = 0;
    uint32_t refused = 0;

    for (uint32_t i = 0; i < count; i++) {
        void *raw = NULL;
        if (vecPtrGet(baseline, i, &raw) != VEC_OK || !raw) {
            continue;
        }

        kraftNode *const node = (kraftNode *)raw;
        /* Self cannot be in the new baseline on this path — that is the
         * caller's own premise — but the skip is written because the
         * loop must never hand this node's own object to a send. */
        if (node == state->self) {
            continue;
        }

        /* NO MATCH POINT, NO FRAME, AND NO REFUSAL EITHER.  A member
         * this leader has never had an acknowledgement from has no
         * entry to anchor on, and the only frame that could be built
         * for it is the `previousIndex == 0` shape whose OK
         * acknowledges a chain nothing proved — which is exactly what
         * kraftRpcLeaderSendFarewell refuses to put on the wire.  This
         * population is ordinary rather than exceptional: a round that
         * RENAMES a node installs a C_new member whose address no
         * process answers at until the operator moves the node there,
         * and a commit that member could not act on is not owed to it.
         * Counted apart so the refusal rail beside it keeps meaning
         * "an anchor existed and the frame still did not go". */
        if (atomic_load_explicit(&node->consensus.leaderData.matchIndex,
                                 memory_order_relaxed) == 0) {
            kraftNoteJointEndSelfRemovedPublishUncontacted();
            uncontacted++;
            kraftLogLine(
                "[KRAFT-MEMBERSHIP] JOINT_CONSENSUS_END at index %" PRIu64
                " removes this leader and node %" PRIu64
                " has acknowledged nothing from it — no anchored frame "
                "exists; a member the round KEEPS learns it from its own "
                "next leader, a member the round REMOVES has no next leader "
                "and learns it only from the refusals its campaign meets\n",
                (uint64_t)endIndex, (uint64_t)node->nodeId);
            continue;
        }

        if (kraftRpcLeaderSendFarewell(state, node)) {
            kraftNoteJointEndSelfRemovedPublish();
            published++;
        } else {
            kraftNoteJointEndSelfRemovedPublishFailed();
            refused++;
            kraftLogLine(
                "[KRAFT-MEMBERSHIP] JOINT_CONSENSUS_END at index %" PRIu64
                " removes this leader and node %" PRIu64
                " could NOT be addressed — that member of the new "
                "configuration holds the round appended and uncommitted "
                "with no producer of the commit left; "
                "cluster.kraft.multi.joint_end."
                "self_removed_publish_failed_total\n",
                (uint64_t)endIndex, (uint64_t)node->nodeId);
        }
    }

    kraftLogLine("[KRAFT-MEMBERSHIP] the JOINT_CONSENSUS_END at index "
                 "%" PRIu64 " removes this leader: commit %" PRIu64
                 " published to %" PRIu32 " of %" PRIu32
                 " members of the new configuration (%" PRIu32
                 " never acknowledged this leader, %" PRIu32
                 " unaddressable) before the step-down\n",
                 (uint64_t)endIndex,
                 (uint64_t)kraftStateCommitIndexRelaxed(state), published,
                 count, uncontacted, refused);
}

/* THE END's COMMIT TRANSITION — the whole OLD+NEW -> NEW step, for
 * every role, fired when the END's index commits or its phase is
 * completed out of band (configUndoCompleteOpenEndPhase).
 *
 * Two halves, in this order, and they are two functions because the
 * first is a membership section and the second can never run under one:
 *
 *   1. the FIELD half (kraftRpcJointConsensusFinalize): OLD <- NEW,
 *      self voter-eligibility, both joint indices cleared.  This is
 *      also what narrows the AppendEntries fan-out back to C_new, so it
 *      must not run before the END commits — a member the round removes
 *      needs the END and its commit delivered to it, and the leader is
 *      the only source of both.  For a journaled END it
 *      runs inside the section that takes the END's record
 *      (configUndoTakeOpenEndPhase_), so the record leaves the journal
 *      exactly when the swap ran; for an END already committed at its
 *      fold it runs from configUndoRunEndCommitTransition below.
 *   2. the IRREVOCABLE half, THIS FUNCTION, entered only after a swap:
 *      tell the departing members the round
 *      landed, GOAWAY them, and — when self is one of them — the
 *      one-shot embedder notification, the removed leader's step-down
 *      and the timer stops.  Ongaro §4.2.2 places these after C_new
 *      commits.  When the member self is one of is THE LEADER, this
 *      half opens with the mirror of the first act: the same farewell
 *      frame to every member of the NEW configuration, because they
 *      hold the round uncommitted and this node is the only source of
 *      the commit
 *      (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT).
 *
 * The order matters both ways: the effects read "C_old minus C_new"
 * from the record's copied list against the LIVE baseline, which is
 * C_new only after the swap; and the departing peers must be addressed
 * while their per-peer leaderData is still meaningful.
 *
 * ONCE PER SWAP, by its callers: each calls it only on the path whose
 * finalize returned true, and finalize clears the phase index, so no
 * second caller finds a phase to swap; the one-shot notification stays
 * one-shot. */
static void configUndoRunEndDepartures(kraftState *state,
                                       const kraftConfigUndo *rec) {
    /* The departing members, addressed BEFORE self leaves anything: the
     * record's list is the only surviving picture of C_old (finalize's
     * vecPtrClear dropped it from the vecs), and NODES_OLD is now
     * C_new, so "in the record and not in NODES_OLD" is exactly the
     * set the round removes. */
    for (size_t i = 0; i < rec->priorOldCount; i++) {
        kraftNode *node = rec->priorOldNodes[i];
        if (!node || node == state->self) {
            continue;
        }
        if (vecPtrContains(NODES_OLD_NODES(state), node)) {
            continue;
        }

        /* ONE last AppendEntries, from the leader only, before the
         * GOAWAY: it carries any tail this peer is missing (the END
         * itself, when its ack never reached us) AND leaderCommit,
         * which is now at or above the END's index.  That is the whole
         * message a departing member needs — its own commit of the END
         * is what runs its retirement.  Best-effort by design: the
         * frames are ordered on the peer's stream, so an announce that
         * arrives is always followed by the GOAWAY; an announce that is
         * lost is repaired by the departing member's self-retire on its
         * first named refusal, whose evidence is its own END, attested
         * committed (kraftStateExcludedByRefusal); a member that was
         * down for the round is repaired by a refusal whose epoch is
         * newer than its own, or that its own log lacks.
         *
         * OUTSIDE INV-CATCHUP-BOUNDED-REPAIR's gate, and correctly so:
         * that invariant bounds a repair DRIVE, which is level-triggered
         * and re-evaluated for ever, while this is ONE farewell frame
         * per departing member per round — it has no next pass, and the
         * peer is about to receive a GOAWAY.  Suppressing it against an
         * outstanding batch would silence a member's last chance to
         * learn the END it retires on. */
        if (state->self && IS_LEADER(state->self)) {
            /* AND THE CATCH-UP IS NOT ENOUGH ON ITS OWN, because in the
             * ORDINARY case it sends nothing at all.  The departing
             * member is in the replication set until this very moment,
             * so it received the END in the same broadcast as every
             * survivor and acked it; its record therefore names the
             * frontier, the builder's first read is one PAST the log's
             * end, it encodes zero entries and REFUSES — the right
             * answer for a level-triggered repair drive whose next pass
             * is one heartbeat away, and the wrong one here, where the
             * swap above has just closed this peer's fan-out and a
             * GOAWAY follows on the next statement.  The member would
             * hold the END for ever with its commit one below it.
             *
             * So the farewell is sent when the catch-up sent nothing:
             * one entry-less AppendEntries carrying `leaderCommit` and a
             * REAL (index, term) pair from this leader's log — never the
             * `previousIndex == 0` shape the builder's refusal exists to
             * keep off the wire, which is why that refusal is untouched
             * and this path never enters the builder.  Contract and
             * proof at kraftRpcLeaderSendFarewell. */
            /* A catch-up whose read FAILED sent nothing too, and this
             * peer has no next pass: the farewell goes as on
             * NOTHING_TO_SHIP, and its own anchor read names a failure
             * by its class.  The embedder's self-retire level stays this
             * member's backstop, as the farewell's own line says. */
            if (kraftRpcLeaderCatchupShip(state, node,
                                          node->consensus.leaderData.matchIndex,
                                          KRAFT_CATCHUP_MAX_BYTES_PER_BATCH) !=
                KRAFT_CATCHUP_SHIPPED) {
                /* Its outcome is named on the integrity line and its
                 * unsent count; nothing here re-drives it. */
                (void)kraftRpcLeaderSendFarewell(state, node);
            }
        }

        serverKitSendGoAway(state, node);
    }

    /* THE DEPARTED MEMBERS' RELEASE.  Finalize dropped
     * them from the vecs without a detach, so nothing had ever retired
     * them: every one leaked, node and client.  Each is released into the
     * same readers-only arena AFTER its last frame above.  A slot repeated
     * in the record is released once; a node that is still a member (a
     * survivor) or that another retirer already parked is left alone by
     * the release's own re-test and the park's latch.  Safe here because
     * every caller's reader hold was entered before its list was taken
     * or, on the END arm's due path, captured. */
    for (size_t i = 0; i < rec->priorOldCount; i++) {
        kraftNode *node = rec->priorOldNodes[i];
        if (!node || node == state->self) {
            continue;
        }
        bool repeated = false;
        for (size_t j = 0; j < i && !repeated; j++) {
            repeated = (rec->priorOldNodes[j] == node);
        }
        if (!repeated) {
            (void)kraftStateRetireDepartedNode(state, node);
        }
    }

    const bool selfInNew =
        state->self && vecPtrContains(NODES_OLD_NODES(state), state->self);
    /* A MEMBER OF C_new AS A LEARNER is still a member — it keeps
     * receiving the stream and is never told it was removed — but it
     * can no longer lead: a leader the round demoted steps down exactly
     * as a leader the round removed does. */
    const bool selfVoterInNew =
        selfInNew && kraftNodeIsVoterIn(state->self, KRAFT_RUN_OLD);

    /* Self is leaving the group: after this no applied-index notify
     * will reach the embedder from this state again — give it the one
     * chance to resolve per-entry bookkeeping keyed on this apply
     * stream. */
    if (!selfInNew && state->internals.data.notify_self_removed) {
        state->internals.data.notify_self_removed(state);
    }

    if (!selfVoterInNew) {
        if (state->self && state->self == state->leader &&
            IS_LEADER(state->self)) {
            /* PUBLISH FIRST, AND ONLY HERE.  Every statement below this
             * one destroys this node's ability to send as a leader —
             * the role, the leader pointer, the heartbeat timer — and
             * the members of the new configuration cannot commit the
             * round without one more frame from it.  Same predicate as
             * the step-down it precedes, so the publication happens
             * exactly when the resignation does
             * (INV-DEPARTING-LEADER-PUBLISHES-THE-COMMIT-THAT-REMOVES-IT). */
            configUndoPublishSelfRemovedCommit(state, rec->idx);

            BECOME(FOLLOWER, state->self);
            /* The leader of the post-removal configuration is unknown
             * until its first AppendEntries restamps — carrying the
             * self-pointer across this step-down makes a node that just
             * LEFT the voter set keep reporting itself as leader (STATS
             * leader_node_id) and keeps readIndex forwards targeting it.
             * NULL is the honest "unknown" that routes consumers to
             * their no-leader arms (same contract as the higher-term
             * adoption sites). */
            state->leader = NULL;
            /* Leaving leadership abandons any in-flight leadership
             * transfer (see the step-down cancel in kraftRpcRequestVote
             * for the contract).
             *
             * DEFERRED, and it must be.  The commit funnel is reached
             * from the leader's own single-voter advance inside
             * kraftRpcLeaderSendRpc — i.e. in the middle of the owner's
             * append — and applying the cancel there rewrites the
             * transfer mid-append; the owner's next drain applies it
             * (kraft.h, transfer.cancelPending). */
            kraftTransferLeadershipCancelDeferred(state);

            /* stop heartbeats, we aren't a leader anymore.  NULL-guarded
             * for the same reason kraftStepDownToFollower is: a
             * STANDALONE (non-replicating) state leaves every timer slot
             * unwired, and this now runs from the commit funnel, which
             * such a state does reach. */
            if (state->internals.timer.heartbeatTimer) {
                state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_STOP);
            }

            /* THE SECOND DEPARTURE FUNNEL.  This one leaves leadership
             * INLINE — it does not route through kraftStepDownToFollower
             * — and it leaves it at the SAME TERM, so the term-keyed
             * predicate this retirement used to carry matched nothing
             * and every round this node held stayed pending until its
             * next promotion.  A node that has just removed itself from
             * the voter set can prove nothing about the surviving
             * configuration's commits, so every one of those rounds is
             * unconfirmable from this instant; retiring them here frees
             * the slots and hands each gated forward its in-time
             * negative instead of the forward window's silence.
             *
             * SAFE FROM THIS SITE although the commit funnel can reach
             * here mid-append (from kraftRpcLeaderSendRpc): the
             * retirement is the owner's own act on the read rounds,
             * taking no lock, and it emits its negatives inline through
             * kraftRpcSendSingle like every other sender.  It changes no
             * transfer schedule, which is the reason the cancel above is
             * deferred, so it needs no deferral. */
            kraftReadIndexRetireAllRounds(state);
        } else if (!selfInNew && state->self && !IS_LEADER(state->self)) {
            /* We're not the leader, but we are still removed from the
             * new configuration, so we don't want to trigger an election
             * either: stop waiting for heartbeats. */
            if (state->internals.timer.leaderContactTimer) {
                state->internals.timer.leaderContactTimer(state,
                                                          KRAFT_TIMER_STOP);
            }
        }
    }
}

/* THE WHOLE TRANSITION FOR AN END ALREADY COMMITTED AT ITS FOLD (the
 * END arm's DUE local, which never enters the journal): the swap, then
 * the departures.  IDEMPOTENT by the phase index: the transition is due
 * exactly while jointConsensusEndIndex still names this record's entry.
 * A journaled END does not come here: its swap is the take's section
 * (configUndoTakeOpenEndPhase_). */
static void configUndoRunEndCommitTransition(kraftState *state,
                                             const kraftConfigUndo *rec) {
    if (state->jointConsensusEndIndex != rec->idx) {
        /* Already performed (or never staged): nothing is due. */
        return;
    }

    if (!kraftRpcJointConsensusFinalize(state)) {
        /* Structural refusal (NODES_NEW is empty, so the swap would
         * erase the voter set).  Unreachable from the END arm, which
         * populated NEW's window and staged the phase in the section just
         * before this call; no public door empties an open round's NEW
         * (kraftStateDeferNodeFree's refusal).  Loud, and left in the
         * phase rather than acted on. */
        kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                     " committed with an EMPTY C_new — the OLD<-NEW swap is "
                     "refused and membership stays at the last durable set\n",
                     (uint64_t)rec->idx);
        return;
    }
    configUndoRunEndDepartures(state, rec);
}

/* START undo (§4.1's revert for an OLD -> OLD+NEW step).  NODES_OLD
 * still holds C_old verbatim — START never touches it — so the whole
 * revert is: release what the fold seated into NODES_NEW and close the
 * window.  Self's eligibility follows at the section's exit (the
 * learner rule), which also ends a stopped window this undo closes. */
static void configUndoApplyStart(kraftState *state,
                                 const kraftConfigUndo *rec) {
    /* THREE STEPS, AND THE SPLIT IS THE LEAF RULE.  The GOAWAY is an
     * embedder SEND (serverKitSendGoAway -> kraftRpcSendSingle -> the
     * embedder's send callback), and the membership section is never
     * open across one.  It also has to be sent BEFORE the release, because
     * the retire's detach scrubs every stored reference to the node and
     * parks it — a GOAWAY afterwards would have no connection to travel
     * on.  So: SELECT under the section,
     * SEND outside it, RELEASE-AND-REVERT under it again, with the
     * membership tests re-taken in the third step so a mutation that
     * landed in the gap cannot make a stale selection act.
     *
     * THE HOLD IS ENTERED BEFORE THE SELECTION, and it is defensive:
     * `victims[]` is a `kraftNode *` list captured in the first section
     * and dereferenced by the GOAWAY outside it, which is the capture
     * side of INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD (kraft.h).
     * No producer retires a NODES_NEW-only node inside that window today,
     * so this closes a shape rather than a schedule.  Entered here, any retire
     * after the selection lands while this scope is open and cannot be released
     * before the GOAWAY has run. */
    KRAFT_NODE_READERS_HOLD(state);
    const uint32_t liveNew = vecPtrCount(NODES_NEW_NODES(state));
    kraftNode **victims = liveNew ? zcalloc(liveNew, sizeof(*victims)) : NULL;
    size_t victimCount = 0;

    kraftMembershipMutateBegin(state);
    uint32_t i = vecPtrCount(NODES_NEW_NODES(state));
    while (i > 0 && victims) {
        i--;
        void *raw = NULL;
        if (vecPtrGet(NODES_NEW_NODES(state), i, &raw) != VEC_OK || !raw) {
            continue;
        }

        kraftNode *node = (kraftNode *)raw;
        /* NEVER free self, and NEVER free a node that is also in
         * NODES_OLD: the fold's seat aliases a reused peer into
         * NODES_NEW BY POINTER, and kraftNodeDetach removes
         * from BOTH vecs — so freeing an aliased node would silently
         * delete a current voter.  Those two classes just lose the NEW
         * reference the vecPtrClear below drops anyway. */
        if (node == state->self ||
            vecPtrContains(NODES_OLD_NODES(state), node)) {
            continue;
        }
        if (victimCount < liveNew) {
            victims[victimCount++] = node;
        }
    }
    kraftMembershipMutateEnd(state);

    for (size_t v = 0; v < victimCount; v++) {
        serverKitSendGoAway(state, victims[v]);
    }

    kraftMembershipMutateBegin(state);
    for (size_t v = 0; v < victimCount; v++) {
        kraftNode *node = victims[v];
        /* RE-TAKEN, because the selection was made in an earlier
         * section: a node another mutator has since moved into
         * NODES_OLD is a current voter and must not be released, and
         * one it already detached is simply absent. */
        if (node == state->self ||
            !vecPtrContains(NODES_NEW_NODES(state), node) ||
            vecPtrContains(NODES_OLD_NODES(state), node)) {
            continue;
        }
        /* UNSEATED, THEN PARKED — the shape configRunRelease_ and
         * configWholeFoldSeat_ use.  This undo is the log closing the
         * round, and its window is still open here (the index is cleared
         * below), so the retire door would refuse the round's last NEW
         * voter while it is still seated; out of NEW first, the node is
         * in no run and the door never refuses it.  Deferred, not
         * immediate: worker threads walk these vecs. */
        vecPtrRemoveValue(NODES_NEW_NODES(state), node);
        (void)kraftStateDeferNodeFree(state, node);
    }
    zfree(victims);

    vecPtrClear(NODES_NEW_NODES(state));
    state->jointConsensusStartIndex = rec->priorStartIndex;
    /* RESTORE THE VIEW STAMP — the same argument the
     * priorSelfVoterEligible restore in the END undo carries: the START
     * adopted a configuration at APPEND, the entry that carried it has
     * left the log, and Ongaro §4.1's second half requires reverting to
     * what the PREVIOUS entry left — which only this record still
     * knows. */
    state->viewConfigEpochTerm = rec->priorViewEpoch.term;
    state->viewConfigEpochIndex = rec->priorViewEpoch.index;
    state->viewConfigEpochDigest = rec->priorViewEpochDigest;
    /* SELF'S ELIGIBILITY IS DERIVED, never restored: after this revert
     * the configuration is exactly NODES_OLD, and the exit below reads
     * the learner rule over it, so a self outside the restored baseline
     * reads ineligible and a voter of it eligible. */
    kraftMembershipMutateEnd(state);
}

/* END undo (§4.1's revert for an OLD+NEW -> NEW step): restore
 * C_old ∪ C_new with the joint window reopened at the START's index.
 *
 * ONE SECTION for the whole revert, and it may be: every statement
 * below is in-memory vec and field motion with no callback, no send and
 * no allocation of another subsystem's.
 *
 * CALLED WITH THE TAKER'S SECTION STILL HELD (the nested Begin below
 * joins it), so the take and the revert are one publication
 * (configUndoTakeTailForRollback_ below). */
static void configUndoApplyEnd(kraftState *state, const kraftConfigUndo *rec) {
    kraftMembershipMutateBegin(state);
    /* ONE SHAPE.  The END's swap rides its commit or its completion
     * (configUndoCompleteOpenEndPhase), and the END's record leaves the
     * journal in the section of that swap and in no other, so a record
     * that reaches this revert names the OPEN phase: the vecs still hold
     * (OLD = C_old, NEW = C_new) and reverting is the index restoration
     * below.  A completed END that a later leader's log removes has no
     * record: its row is re-folded from the surviving log
     * (kraftRpcConfigRefoldReadFrom).  A completion whose swap was
     * refused took nothing, so its record is still journaled and a
     * removal of the END's row reaches this revert with the phase still
     * at its index. */
    assert(state->jointConsensusEndIndex == rec->idx);

    /* "The previous configuration" for an END is the JOINT one: the
     * END's own START is committed by construction (the leader emits an
     * END only after its START commits) and is therefore still in the
     * log, so the window reopens at the START's index rather than
     * collapsing to C_old. */
    state->jointConsensusStartIndex = rec->priorJointStart;
    state->jointConsensusEndIndex = 0;
    /* The phase is gone, so its round key goes with it — the round this
     * revert reopens is named by jointConsensusStartIndex above. */
    state->jointConsensusEndRoundStart = 0;
    /* The view stamp, restored: the END's append moved the epoch to its
     * own entry, which the removal has now taken, and the record carries
     * the stamp that append overwrote.  Self's eligibility is not
     * restored: the exit below re-derives it from the runs (the learner
     * rule). */
    state->viewConfigEpochTerm = rec->priorViewEpoch.term;
    state->viewConfigEpochIndex = rec->priorViewEpoch.index;
    state->viewConfigEpochDigest = rec->priorViewEpochDigest;
    kraftMembershipMutateEnd(state);
}

static void configUndoReleaseRecord(kraftConfigUndo *rec) {
    zfree(rec->priorOldNodes);
    rec->priorOldNodes = NULL;
    zfree(rec->priorOldIds);
    rec->priorOldIds = NULL;
    rec->priorOldCount = 0;
}

/* ════════════════════════════════════════════════════════════════════
 * TAKING A RECORD OUT OF THE JOURNAL
 *
 * THE JOURNAL IS PART OF THE MEMBERSHIP OBJECT — kraft.h's
 * INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION names it beside the four
 * vecs, the two `kraftNodes` pointer fields and the joint-phase indices
 * — so the array, the count and a record's own fields move only inside
 * the section.  The SECOND mutator class is real and was always there:
 * kraftRpcConfigUndoForgetNode scrubs the records
 * (kraftStateDeferNodeFree -> kraftNodeDetach) beside the commit
 * funnel's own writes.  ThreadSanitizer caught it reading
 * `configUndoCount` against the commit funnel's write when the two ran
 * on different threads (the tick and the transport loop); both are now
 * acts of the state's owner, and the section is still where they meet.
 *
 * THE SECTION IS A LEAF, so it can never be held across a record's
 * CONSUMPTION: an END's departures send a catch-up AppendEntries and a
 * GOAWAY to every departing member and call the embedder's
 * notify_self_removed and its timer callbacks; a START's undo sends its
 * own GOAWAYs and defers node frees.  The END's SWAP is the other half
 * and is pure field motion: it runs INSIDE the section that takes the
 * END's record (configUndoTakeOpenEndPhase_).
 *
 * The two demands meet in ONE shape, and it is the shape this unit
 * already used at its other sites: the journal is MUTATED under the
 * section, and the record is PUBLISHED to its consumer BY VALUE.
 *
 * THE VALUE COPY IS FORCED, not stylistic.  configUndoPush grows the
 * array with realloc — under the same section a consumer has just
 * released — so a `kraftConfigUndo *` into `state->configUndo` names a
 * slot another class is free to MOVE the instant the section drops.
 * Three of this unit's four sites held exactly such a pointer across
 * their consumption.
 *
 * THE JOURNAL GIVES THE RECORD UP AT EVERY TAKE (a committed START, a
 * truncated tail, a completed END phase), its pointer list with it.  No
 * record is ever kept past the transition it describes: a completed
 * END's take is the section of its swap, so its row has no record and a
 * removal of that row re-folds the surviving log; a swap that is refused
 * takes nothing, and the record stays for the removal that reverts it.
 * The caller releases what it was handed (configUndoReleaseRecord) and
 * never looks at the journal again.
 *
 * THE PROBE, and why it is outside the section.  The commit funnel
 * reaches kraftRpcConfigUndoDiscardCommitted on EVERY call — heartbeats
 * that advance nothing included — and an outermost section End builds
 * and publishes a membership view.  So the committed-front taker's and
 * the tail taker's first act is a plain read of the count (an owner
 * field), which declines an empty journal without taking anything; a
 * non-zero reading proves nothing and is re-tested under the section.
 * The count's declaration in kraft.h carries the proof that a zero
 * cannot strand a record.  The open-phase taker has no probe: its
 * callers gate on a non-zero phase index, and it must run its swap
 * whether or not a record stands.
 * ════════════════════════════════════════════════════════════════════ */
static void configUndoTakeAt_(kraftState *state, const size_t r,
                              kraftConfigUndo *out) {
    kraftMembershipAssertInSection(state, "configUndoTakeAt_");

    *out = state->configUndo[r];
    const size_t remain = state->configUndoCount - (r + 1);
    if (remain > 0) {
        memmove(state->configUndo + r, state->configUndo + r + 1,
                remain * sizeof(*state->configUndo));
    }
    state->configUndoCount--;
}

/* THE COMMITTED FRONT.  Records are pushed in ascending log index, so
 * the committed prefix is a prefix of the array.  Test and take are ONE
 * section: read outside it, the index test is the check half of a
 * check-then-act whose act shortens the journal.
 *
 * THE OPEN PHASE'S END RECORD IS NOT TAKEN HERE: it leaves the journal
 * only in the section of its swap (configUndoTakeOpenEndPhase_), which
 * the commit path reaches through the completion, so a swap that is
 * refused keeps it.  A committed START is taken (its transition stands;
 * no removal can reach a committed index), and so is an END record that
 * does not name the open phase — a shape the journal's rules exclude,
 * released without a transition as it always was. */
static bool configUndoTakeCommittedFront_(kraftState *state,
                                          kraftConfigUndo *out) {
    if (state->configUndoCount == 0) {
        return false;
    }

    bool took = false;
    kraftMembershipMutateBegin(state);
    if (state->configUndoCount > 0 &&
        state->configUndo[0].idx <= kraftStateCommitIndexRelaxed(state) &&
        !(state->configUndo[0].kind == KRAFT_CFG_UNDO_END &&
          state->configUndo[0].idx == state->jointConsensusEndIndex)) {
        configUndoTakeAt_(state, 0, out);
        took = true;
    }
    kraftMembershipMutateEnd(state);
    return took;
}

/* THE TRUNCATED TAIL, popped in DESCENDING index order — one record per
 * call.
 *
 * THE SECTION SPANS THE TAKE AND, FOR AN END RECORD, ITS WHOLE REVERT,
 * so a truncated END is ONE publication: the journal without the record
 * and the phase reopened are never apart.  The revert reads no pointer
 * list — a record that reaches it names the open phase, whose vecs
 * still hold C_old and C_new (configUndoApplyEnd) — so the span carries
 * no lifetime argument, and the list the record carried rides out in
 * `*out` for the caller to release, never dereferenced.
 *
 * It MAY be held: an END's revert is pure in-memory vec and field
 * motion — no callback, no send, no other subsystem's allocation (its
 * own docblock states this, and it is the reason that function keeps
 * ONE section for the whole revert).  A START's revert is a different
 * animal — it sends a GOAWAY to every node it releases, an embedder
 * send this leaf is never held across — so it stays OUTSIDE, exactly as
 * before, and `*outReverted` tells the caller which of the two happened.
 *
 * THE PROBE stays outside the section for the reason every taker's
 * does: the commit funnel reaches this path on truncations only, but a
 * section End builds and publishes a membership view, and an empty
 * journal must cost neither. */
static bool configUndoTakeTailForRollback_(kraftState *state,
                                           const kraftRpcUniqueIndex fromIndex,
                                           kraftConfigUndo *out,
                                           bool *outReverted) {
    *outReverted = false;
    if (state->configUndoCount == 0) {
        return false;
    }

    bool took = false;
    kraftMembershipMutateBegin(state);
    const size_t count = state->configUndoCount;
    if (count > 0 && state->configUndo[count - 1].idx >= fromIndex) {
        configUndoTakeAt_(state, count - 1, out);
        took = true;
        if (out->kind == KRAFT_CFG_UNDO_END) {
            configUndoApplyEnd(state, out);
            *outReverted = true;
        }
    }
    kraftMembershipMutateEnd(state);
    return took;
}

/* What the open END phase's take-and-swap section did. */
typedef enum configUndoEndSwap {
    /* No END phase is open: nothing was read or written. */
    CONFIG_UNDO_END_SWAP_NO_PHASE = 0,
    /* finalize refused (NODES_NEW is empty).  NOTHING WAS TAKEN: the
     * END's record, when one stands, is still in the journal, where a
     * removal of the END's row reverts it and the scrub reaches it. */
    CONFIG_UNDO_END_SWAP_REFUSED = 1,
    /* The swap ran, and `*out` holds the END's record by value (the
     * journal's, or a synthetic one with no C_old list when no record
     * stood); every record below the END left the journal with it. */
    CONFIG_UNDO_END_SWAP_SWAPPED = 2,
} configUndoEndSwap;

/* THE OPEN END PHASE's SWAP AND ITS RECORD's TAKE, ONE SECTION.  The
 * record is searched from the tail because a round's END is the newest
 * record that can name the phase index; it is LOCATED first, the swap
 * (kraftRpcJointConsensusFinalize, whose own section nests in this one)
 * runs second, and only a swap that ran takes anything.
 *
 * AN END RECORD LEAVES THE JOURNAL ONLY WITH ITS SWAP (or by a removal's
 * or an override's revert).  A refused swap therefore leaves the journal
 * as it found it: the phase is still open, and the record that reverts
 * it is still where a removal of the END's row looks for it.
 *
 * THE RECORDS BELOW IT ARE RELEASED IN THE SAME SECTION, with or without
 * an END record standing.  They are STARTs, and an END above a START
 * proves that START committed cluster-wide (a leader emits an END only
 * once its START committed), so no leader's log removes them; and once
 * the swap has run, their inverses no longer describe the vecs.  After a
 * swap NO RECORD STANDS AT OR BELOW THE COMPLETED END, which is what lets
 * the END revert have one shape and a removal of a completed END's row
 * be the prefix re-fold's (INV-A-REMOVAL-LEAVES-THE-PREFIX-FOLD: after a
 * removal, the configuration is the fold of the log that remains).
 *
 * NO PROBE OUTSIDE THE SECTION: every caller gates on a non-zero phase
 * index, so an empty journal with no open phase pays no section here. */
static configUndoEndSwap configUndoTakeOpenEndPhase_(kraftState *state,
                                                     kraftConfigUndo *out) {
    kraftMembershipMutateBegin(state);
    const kraftRpcUniqueIndex endIdx = state->jointConsensusEndIndex;
    if (endIdx == 0) {
        kraftMembershipMutateEnd(state);
        return CONFIG_UNDO_END_SWAP_NO_PHASE;
    }

    /* LOCATE, without taking. */
    bool found = false;
    size_t at = 0;
    for (size_t r = state->configUndoCount; r > 0 && !found; r--) {
        const kraftConfigUndo *rec = &state->configUndo[r - 1];
        if (rec->kind == KRAFT_CFG_UNDO_END && rec->idx == endIdx) {
            at = r - 1;
            found = true;
        }
    }

    if (!kraftRpcJointConsensusFinalize(state)) {
        kraftMembershipMutateEnd(state);
        return CONFIG_UNDO_END_SWAP_REFUSED;
    }

    /* The swap ran: the END's record and every record below it leave. */
    size_t below;
    if (found) {
        configUndoTakeAt_(state, at, out);
        below = at;
    } else {
        *out = (kraftConfigUndo){.idx = endIdx, .kind = KRAFT_CFG_UNDO_END};
        below = 0;
        while (below < state->configUndoCount &&
               state->configUndo[below].idx < endIdx) {
            below++;
        }
    }
    for (size_t r = 0; r < below; r++) {
        configUndoReleaseRecord(&state->configUndo[r]);
    }
    if (below > 0) {
        state->configUndoCount -= below;
        memmove(state->configUndo, state->configUndo + below,
                state->configUndoCount * sizeof(*state->configUndo));
    }
    kraftMembershipMutateEnd(state);
    return CONFIG_UNDO_END_SWAP_SWAPPED;
}

/* Where a just-performed transition's record went. */
typedef enum configUndoDisposition {
    /* The journal owns the record, list included; the scrub reaches it.
     * Or it already holds this index's record, and this one is released. */
    CONFIG_UNDO_JOURNALED = 0,
    /* Nothing is owed: a committed START, or a push that failed.  The
     * record has been released. */
    CONFIG_UNDO_RELEASED = 1,
    /* A committed END: its commit transition is due now, and the CALLER
     * owns the record — it runs the transition after closing the section
     * and releases the record itself. */
    CONFIG_UNDO_DUE_NOW = 2,
} configUndoDisposition;

/* Decide a just-performed transition's record, INSIDE THE SECTION THAT
 * CAPTURED IT.
 *
 * A transition whose index is already committed can never be truncated
 * (§ every removed index is strictly above commitIndex), so it needs no
 * undo record — and an END's commit transition is DUE NOW rather than at
 * some later commit advance.  That is the boot-reconstruction case for
 * every entry below the seeded frontier: the fold replays a committed
 * log through this same function and the swap lands as it goes.
 *
 * THE COMMIT TEST AND THE PUSH SHARE THE CAPTURE'S SECTION, for both
 * arms, and that is the capture half of
 * INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD (kraft.h): an END
 * record's C_old list is born in the section that publishes it to the
 * journal, so there is no instant after the copy at which the list is
 * outside both the journal and the section — a detach landing after
 * this section scrubs the journaled slot, and one landing before it
 * removed its node from NODES_OLD before the copy read it.  It also
 * puts the commit read in the same section as every take, so a record
 * is either due here or visible to the next take.
 *
 * THE DUE TRANSITION IS NOT RUN HERE: its second half is the
 * IRREVOCABLE one — the departing members' catch-up and GOAWAY,
 * notify_self_removed, the step-down, the timer stops, the deferred
 * transfer cancel — and this leaf is never held across a fan-out or an
 * embedder callback.  The caller runs it after its End, under the
 * reader hold it entered before the capture.  A START is never due (only
 * an END carries a transition), so the START arm's caller only ever
 * sees JOURNALED or RELEASED. */
static configUndoDisposition configUndoRecord(kraftState *state,
                                              kraftConfigUndo *rec) {
    kraftMembershipAssertInSection(state, "configUndoRecord");
    if (rec->idx <= kraftStateCommitIndexRelaxed(state)) {
        if (rec->kind == KRAFT_CFG_UNDO_END) {
            return CONFIG_UNDO_DUE_NOW;
        }
        configUndoReleaseRecord(rec);
        return CONFIG_UNDO_RELEASED;
    }

    /* ONE RECORD PER CONFIGURATION INDEX.  A record of this kind at this
     * index already stands when the entry is folded again over the
     * baseline it was first folded over — the refold's START-reopen arm
     * re-folds a START whose record an aborted [END, START] batch left
     * standing — and that record already takes the transition back, so
     * this one is released. */
    for (size_t r = 0; r < state->configUndoCount; r++) {
        if (state->configUndo[r].idx == rec->idx &&
            state->configUndo[r].kind == rec->kind) {
            configUndoReleaseRecord(rec);
            return CONFIG_UNDO_JOURNALED;
        }
    }

    if (!configUndoPush(state, rec)) {
        /* THE ONE ARM THAT LOSES A RECORD, and it is no longer silent:
         * the transition stays applied and above commit while nothing in
         * the journal can revert or enumerate it, so the journal's
         * completeness count is raised here, in the section that
         * decided the record (kraft.h, `configUndoPushFailed`). */
        configUndoNoteIncomplete_(state, rec->idx, "journal push failed");
        configUndoReleaseRecord(rec);
        return CONFIG_UNDO_RELEASED;
    }
    return CONFIG_UNDO_JOURNALED;
}

/* The test seam of a completion: called after the take-and-swap section
 * and before the departures, on every producer (rpc.h). */
static _Atomic(kraftConfigUndoAfterTakeSeam) g_configUndoAfterTakeSeam = NULL;

/* Finish an END phase that is still open: the swap runs and, in the same
 * section, the END's record leaves the journal with the records below it
 * (configUndoTakeOpenEndPhase_); a swap that is refused takes nothing and
 * leaves the phase and its record standing.  Four producers:
 *
 *   - THE NEXT ROUND'S START arrived above this END.  Only a leader
 *     authors config entries, and a leader appends a START only once its
 *     commitIndex names an entry of its own term
 *     (INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT, kraftSubmitMembershipChange),
 *     which commits every END below that entry — so a higher START IS
 *     proof that the END committed cluster-wide.  The leader's JOINT_OPEN
 *     gate alone would not give that: the boot producer below closes a
 *     phase over an END whose commit is unproved, so a rebooted leader
 *     can read its phase CLOSED over an uncommitted END.  Without this
 *     producer a catch-up batch carrying END then a later START would
 *     open a second round on top of an unfinished one and trip the
 *     overlapping-window contract.  A higher END is NOT admitted as
 *     proof — INV-JOINT-ONE-END says a leader never authors one, so one
 *     that arrives is a duplicate, and treating a duplicate as proof
 *     finalizes the round at an APPEND rather than at a COMMIT.
 *
 *   - THE COMMIT FUNNEL (kraftRpcConfigUndoDiscardCommitted): commitIndex
 *     reached the open phase's END, record or no record (a failed push
 *     never journaled one).  This is the commit path's ONE END arm.
 *
 *   - THE BOOT RECONSTRUCTION'S TAIL and THE SELF-REMOVED FOLD.  The
 *     durable log IS this node's configuration (Ongaro §4.1), so the
 *     fold ends with the swap applied even when the tail entry's commit
 *     is not knowable from the log alone.  NO RECORD IS KEPT FOR THAT
 *     CASE: if a later leader's log removes the END, its row has no
 *     record, the removal owes the prefix re-fold
 *     (kraftLogReadRemovalNeedsRefold), and the configuration is
 *     re-derived from the log that remains — the removed peers the
 *     transition retired come back by id from the START's own payload.
 *
 * A phase with no surviving record (its journal push failed) still
 * completes — with no C_old list, hence no departing-peer announce or
 * GOAWAY: leaving the state in an open phase forever is strictly
 * worse than a retirement the embedder's level-triggered backstop has
 * to drive. */
static void configUndoCompleteOpenEndPhase(kraftState *state) {
    /* THE HOLD IS ENTERED BEFORE THE TAKE, and this function enters it
     * for itself rather than trusting its caller to have.  The list it
     * is handed is outside the scrub's reach from the take on (the
     * record left the journal), so the ONLY thing keeping each slot's
     * memory is a reader scope opened before the take
     * (INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD, kraft.h).  The
     * boot fold is the caller that needed it: it runs on the boot thread
     * with no scope of its own while the tick is alive and retires and
     * drains.  NULL-safe, and nested harmlessly inside a caller's hold. */
    KRAFT_NODE_READERS_HOLD(state);
    if (!state || state->jointConsensusEndIndex == 0) {
        return;
    }

    /* THE SWAP AND THE TAKE ARE ONE SECTION, and the record comes out BY
     * VALUE only when the swap ran.  The departures are the irrevocable
     * half — outside the section for the reason the END arm's due
     * transition is — and a pointer into the journal cannot survive the
     * section's release, because configUndoPush's realloc moves the
     * array (see the taker's contract above). */
    const kraftRpcUniqueIndex endIdx = state->jointConsensusEndIndex;
    kraftConfigUndo rec;
    switch (configUndoTakeOpenEndPhase_(state, &rec)) {
    case CONFIG_UNDO_END_SWAP_SWAPPED: {
        /* The first instant after the take-and-swap at which another
         * mutator can act, on every producer of a completion.  The
         * record is a value under the hold entered above. */
        const kraftConfigUndoAfterTakeSeam seam = atomic_load_explicit(
            &g_configUndoAfterTakeSeam, memory_order_acquire);
        if (seam) {
            seam(state, &rec);
        }
        configUndoRunEndDepartures(state, &rec);
        configUndoReleaseRecord(&rec);
        return;
    }
    case CONFIG_UNDO_END_SWAP_REFUSED:
        /* Structural refusal: NODES_NEW is empty, so the swap would
         * erase the voter set.  No public door empties an open round's
         * NEW (kraftStateDeferNodeFree's refusal), so reaching this means
         * a write outside that contract.  Loud, and left in the phase
         * rather than acted on; NOTHING LEFT THE JOURNAL, so a removal of
         * the END's row still finds its record when one stands, and every
         * later START and END is refused by name over the stop. */
        kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                     " cannot complete: its C_new is EMPTY, so the OLD<-NEW "
                     "swap is refused and membership stays at the last "
                     "durable set; the journal is untouched (the END's undo "
                     "record, if one was journaled, still stands)\n",
                     (uint64_t)endIdx);
        return;
    case CONFIG_UNDO_END_SWAP_NO_PHASE:
    default:
        return;
    }
}

bool kraftRpcCompleteOpenEndPhaseSelfRemoved(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }

    if (state->jointConsensusEndIndex == 0) {
        /* No open END phase: there is nothing to fold, and a state whose
         * membership was never mid-round must not be moved by external
         * evidence about it. */
        return false;
    }

    if (kraftStateSelfIsInJointNew(state)) {
        /* THE EVIDENCE AND THE LOG DISAGREE, so nothing happens.  The
         * caller was told by a voter, with the epoch of its committed
         * configuration, that it excludes this node, while this node's
         * own open round names it in C_new — one of the two is stale.
         * Folding here would install a baseline that KEEPS self on
         * evidence that says the opposite, which is worse than the open
         * phase it would close. */
        return false;
    }

    /* THE COMPLETION WITHOUT A COMMIT IN THE LOG, and it is the honest
     * one for this caller.  The caller's evidence is a refuser's
     * COMMITTED configuration that excludes this node, newer than this
     * state's epoch, or older and absent from this log, or equal to it
     * with this state's own digest there (kraftStateExcludedByRefusal):
     * by Leader Completeness no future leader's log can lack it.  The
     * newer evidence does NOT prove that THIS state's open END entry is
     * the one committed at its index — a deposed leader's conflicting END
     * is folded too; the equal evidence does, by the digest.  An older
     * exclusion this log lacks proves this state's open END is NOT the
     * committed one.  Its C_new is its START's, which the END's emission
     * required committed, so the fold installs a committed configuration.
     * The proof lives outside the log, and the END's record is released
     * with the transition, as every completion's is: if an AppendEntries
     * ever does take that entry back — which can only happen with a
     * leader replicating to us again, the very event that wipes the
     * evidence this fold rests on — the removal re-folds the surviving
     * log, which restores the pre-fold configuration whole. */
    configUndoCompleteOpenEndPhase(state);

    /* The phase index is cleared by kraftRpcJointConsensusFinalize and
     * by nothing else on this path, so this IS the question "did the
     * swap run", not a proxy for it: a structurally refused finalize (an
     * empty C_new) leaves the phase AND its journaled record standing
     * and reports false. */
    return state->jointConsensusEndIndex == 0;
}

/* ROLLBACK ARM SPLIT — the fused total cannot answer the one question
 * a membership investigation actually asks.
 *
 * `kraftConfigTransitionsRolledBackTotal` counts both undo kinds as
 * one number, so "a joint round was DESTROYED before it began" (a
 * START taken back with the log entry that carried it: the admission
 * is gone, the peer never becomes a voter, and no producer is left)
 * reads identically to "a round's END was taken back" (the round is
 * still open and its re-emit level will finish it).  Those are
 * opposite prognoses, and the fusion made the first inferable only by
 * cross-reading a truncation line against the log's cmd column.  Each
 * arm is now its own counter; their sum is the fused total, which
 * stays.
 *
 * A non-zero START arm is the signature of an accepted admission whose
 * START never committed.  It is INFORMATIONAL rather
 * than a hard zero, since Ongaro section 4.1's second half requires exactly
 * this reversion under election churn; what makes it benign is that
 * the embedder's admission reconciler re-drives the intent.  START
 * climbing with no matching re-drive means the operator's admission
 * was discarded in silence. */
static _Atomic uint64_t g_config_rollback_start_total = 0;
static _Atomic uint64_t g_config_rollback_end_total = 0;

uint64_t kraftConfigTransitionsRolledBackStartTotal(void) {
    return atomic_load_explicit(&g_config_rollback_start_total,
                                memory_order_relaxed);
}

uint64_t kraftConfigTransitionsRolledBackEndTotal(void) {
    return atomic_load_explicit(&g_config_rollback_end_total,
                                memory_order_relaxed);
}

void kraftRpcConfigUndoRollbackFrom(kraftState *state,
                                    kraftRpcUniqueIndex fromIndex) {
    if (!state) {
        return;
    }

    /* ONE RECORD PER TURN, TAKEN BY VALUE.  WHERE THE SECTION ENDS
     * DEPENDS ON THE ARM, and the taker decides it:
     *
     *   END  — the take and the revert are ONE section, so the two
     *          are one publication (the taker's docblock).  The revert
     *          restores the phase indices and the epoch and reads no
     *          list.  It has already run when the take returns.
     *   START — the take is its own section and the revert below opens
     *          its own, because a START's revert sends a GOAWAY to
     *          every node it releases and this leaf is never held
     *          across an embedder send.
     *
     * THE VALUE COPY REPLACES A POINTER AT THE EXPOSED SLOT.  Leaving
     * `rec` pointing at `configUndo[configUndoCount]` after the
     * decrement made the revert read a slot that a concurrent
     * configUndoPush's realloc is free to move, in a window this
     * function deliberately spends outside the section. */
    kraftConfigUndo rec;
    bool reverted = false;
    while (configUndoTakeTailForRollback_(state, fromIndex, &rec, &reverted)) {
        JC_LOG("ROLLBACK %s at idx=%" PRIu64 " (truncating from %" PRIu64 ")",
               rec.kind == KRAFT_CFG_UNDO_START ? "START" : "END",
               (uint64_t)rec.idx, (uint64_t)fromIndex);

        if (rec.kind == KRAFT_CFG_UNDO_START) {
            configUndoApplyStart(state, &rec);
            atomic_fetch_add_explicit(&g_config_rollback_start_total, 1,
                                      memory_order_relaxed);
        } else {
            if (!reverted) {
                /* NAMED, NOT ASSUMED.  The record has already left the
                 * journal, so a taker that stopped reverting an END
                 * inside its own section would leave the round
                 * unrestored with nothing left to restore it from. */
                kraftLogLine(
                    "[KRAFT-INTEGRITY] END undo record at index %" PRIu64
                    " left the journal WITHOUT its revert — the joint round "
                    "is not restored\n",
                    (uint64_t)rec.idx);
            }
            atomic_fetch_add_explicit(&g_config_rollback_end_total, 1,
                                      memory_order_relaxed);
        }

        configUndoReleaseRecord(&rec);
        kraftNoteConfigTransitionRolledBack();
    }
}

void kraftRpcConfigUndoAfterTakeSeamSet(kraftConfigUndoAfterTakeSeam seam) {
    atomic_store_explicit(&g_configUndoAfterTakeSeam, seam,
                          memory_order_release);
}

static _Atomic(kraftConfigUndoAfterCaptureSeam) g_configUndoAfterCaptureSeam =
    NULL;

void kraftRpcConfigUndoAfterCaptureSeamSet(
    kraftConfigUndoAfterCaptureSeam seam) {
    atomic_store_explicit(&g_configUndoAfterCaptureSeam, seam,
                          memory_order_release);
}

void kraftRpcConfigUndoDiscardCommitted(kraftState *state) {
    if (!state) {
        return;
    }

    /* ONE RECORD PER TURN, TAKEN BY VALUE, in ascending log index —
     * records are pushed in ascending index, so the committed prefix is
     * a prefix of the array.  The front take releases the committed
     * STARTs; the open phase's END stays for the END arm below, which is
     * the one place the commit path runs an END's transition.
     *
     * THE SHAPE IS THE TRUNCATION ARM'S: a pointer into the array cannot
     * outlive the section (configUndoPush's realloc moves it).
     *
     * THE OLD FORM RAN THE WHOLE PREFIX'S TRANSITIONS AND THEN WROTE
     * `configUndoCount` WITH NO SECTION AT ALL — the write
     * ThreadSanitizer caught against the tick thread's scrub of the same
     * word in kraftRpcConfigUndoForgetNode, and the reason the journal's
     * field docblock in kraft.h now reads LOCK-OWNED. */
    /* THE HOLD SPANS THE TAKES AND THE END ARM.  A taken END record's
     * `priorOldNodes` are pointers the detach scrub can no longer reach,
     * so the ONLY thing keeping each one's memory is a reader scope that
     * was open BEFORE the take: at the take every non-NULL slot is live
     * (a detach NULLs it under the same section), and any retire after it
     * lands while this scope is open, so neither release arm frees it
     * until the scope exits.  The completion enters its own hold before
     * its take; this one nests it harmlessly and covers the front takes. */
    KRAFT_NODE_READERS_HOLD(state);
    kraftConfigUndo rec;
    while (configUndoTakeCommittedFront_(state, &rec)) {
        configUndoReleaseRecord(&rec);
    }

    /* THE COMMIT PATH'S ONE END ARM.  commitIndex reached the open
     * phase's END: the completion swaps and, in that section, takes the
     * END's record (or none, when a failed push journaled none: a
     * committed END always transitions, record or no record — otherwise
     * the vecs never swap and every quorum keeps reading a NODES_NEW
     * nothing will ever install).  One pass suffices: the journal holds
     * at most one END record, the open phase's, and the next round's
     * START completes this phase before it is seated, so no committed
     * START stands above it.  Costs one scalar compare on the commit
     * path, and nothing once the phase is closed.  A REFUSED swap keeps
     * the phase and its record, and this arm reads it again on the next
     * commit-funnel call. */
    if (state->jointConsensusEndIndex != 0 &&
        kraftStateCommitIndexRelaxed(state) >= state->jointConsensusEndIndex) {
        configUndoCompleteOpenEndPhase(state);
    }
}

void kraftRpcConfigUndoForgetNode(kraftState *state, kraftNode *node) {
    if (!state || !node) {
        return;
    }

    /* An END record's C_old list is a COPY of pointers the state still
     * owns, so a node retired by any other path (a runtime membership
     * shrink, a teardown) would leave a dangling entry that the END's
     * commit transition would address.  The detach funnel is
     * THE place to scrub it: every removal — immediate free and
     * graveyard-deferred alike — goes through there, so the journal
     * cannot outlive a node it names.  NULL slots are skipped by every
     * consumer.
     *
     * THE JOURNAL IS PART OF THE MEMBERSHIP OBJECT (kraft.h's invariant
     * names it), so this scrub is a mutation and takes the section.  Its
     * one caller inside kraft is kraftNodeDetach, which is already
     * inside one — the nested Begin joins it — and the section is taken
     * here rather than assumed because this is a PUBLIC entry point. */
    kraftMembershipMutateBegin(state);
    for (size_t r = 0; r < state->configUndoCount; r++) {
        kraftConfigUndo *rec = &state->configUndo[r];
        for (size_t i = 0; i < rec->priorOldCount; i++) {
            if (rec->priorOldNodes[i] == node) {
                rec->priorOldNodes[i] = NULL;
            }
        }
    }
    kraftMembershipMutateEnd(state);
}

/* TEARDOWN'S RELEASE, and the ONE journal site deliberately outside the
 * section — the same argument kraftStateDestruct's final arena release
 * carries (kraft.h): teardown runs after every thread that could mutate
 * this journal has been joined, and the mutex the section would take is
 * destroyed in the same call.  Its other caller is kraft's own
 * single-threaded runner, where no second thread exists at all. */
void kraftRpcConfigUndoFree(kraftState *state) {
    if (!state) {
        return;
    }

    for (size_t i = 0; i < state->configUndoCount; i++) {
        configUndoReleaseRecord(&state->configUndo[i]);
    }
    zfree(state->configUndo);
    state->configUndo = NULL;
    state->configUndoCount = 0;
    state->configUndoCap = 0;
}

/* THE ROUND KEY an END carries: a flex holding one unsigned, the log
 * index of the JOINT_CONSENSUS_START this END closes.
 *
 * Same encoding discipline as the START's node list — flexValidateBuffer
 * before any read, typed extraction, no manual offset math and no
 * NUL-termination assumptions.  Forward-only: extra elements a later
 * encoding might add are ignored rather than refused, so the first
 * unsigned stays the round key for the life of the format.  A zero key
 * is refused — index 0 is not a log index, so it can only be a
 * mis-encode.
 *
 * There is no legacy arm for a payload-less END: the platform ships no
 * logs, and a durable log written before the key existed reads as
 * `malformed` at every one of its ENDs — a loud, counted reading rather
 * than a silent mis-attribution. */
static bool jointEndRoundKeyDecode_(const uint8_t *entry,
                                    const uint32_t entryLen,
                                    kraftRpcUniqueIndex *outStart) {
    if (!entry || entryLen == 0) {
        return false;
    }
    if (!flexValidateBuffer(entry, entryLen)) {
        return false;
    }

    const flex *f = (const flex *)entry;
    flexEntry *fe = flexHead(f);
    if (!fe) {
        return false;
    }

    databox box = {0};
    flexGetByType(fe, &box);
    if (box.type != DATABOX_UNSIGNED_64 || box.data.u64 == 0) {
        return false;
    }

    *outStart = (kraftRpcUniqueIndex)box.data.u64;
    return true;
}

/* THE FOUR NO-OP ARMS — an END that arrives for a round this node does
 * NOT hold open at the key the entry names.  None of them touches the
 * phase indices, the node vecs or the undo journal; each one names what
 * it can PROVE, and three of the four are defects that MUST STAY ZERO.
 *
 * (ii) A DUPLICATE of an ended-but-uncommitted round — this node's open
 *      END phase already closes the very round this entry names.  By
 *      INV-JOINT-ONE-END no leader authors this entry, so its arrival
 *      is the defect itself; the round still finalizes at the FIRST
 *      END's commit, through the commit funnel, exactly as it would
 *      have without it.
 *
 * The remaining three are decided by the DURABLE LOG rather than by
 * the live phase, so they read the same on a node that holds another
 * round's phase open as on one that holds nothing:
 *
 *   - the START compacted below the snapshot boundary: legitimate and
 *     silent, as it has always been.  The transition this END encodes
 *     is already the effective configuration.
 * (iii) an END sits between the named START and this entry — the round
 *      was already ended, and finalized, below us.  The "benign
 *      post-finalize re-delivery" this arm was once thought to cover
 *      cannot reach here: an entry re-delivered at its own index is
 *      never `entryNewlyAppended` on a follower, and a leader refuses
 *      to re-fire the hook for an occupied index.  So the only
 *      producer is a SECOND append for that round.
 * (iv-a) the named START is NOT in the durable log and lies ABOVE the
 *      snapshot bound (the arm before it answers a START at or below
 *      the bound) — the round's START was lost (the widowed END).
 * (iv-b) the named START IS in the durable log with no END above it,
 *      yet this node holds no window for it — the window was closed
 *      without its END, the residue a rollback against a dropped undo
 *      record leaves.  No repair exists (NODES_OLD already holds
 *      C_new and C_old is unrecoverable from this state); the arm
 *      exists so the residue is a reading and never a silent no-op.
 *      A stopped window (open, with an empty NEW) is refused by the END
 *      arm before this runs, so its refused START never reads here as
 *      a window closed without its END. */
[[nodiscard]] static kvidxError
jointEndApplyOutsideRoundRead_(kraftState *state, const kraftRpcUniqueIndex idx,
                               const kraftRpcUniqueIndex roundStart) {
    if (state->jointConsensusEndIndex != 0 &&
        state->jointConsensusEndRoundStart == roundStart) {
        kraftNoteJointEndDuplicateApplied();
        kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                     " DUPLICATES the END at index %" PRIu64
                     " for the round opened at START %" PRIu64
                     " — applied as a no-op; the round finalizes at %" PRIu64
                     "'s commit\n",
                     (uint64_t)idx, (uint64_t)state->jointConsensusEndIndex,
                     (uint64_t)roundStart,
                     (uint64_t)state->jointConsensusEndIndex);
        return KVIDX_OK;
    }

    if (state->snapshot.lastIncludedIndex >= roundStart) {
        /* The START lies at or below the snapshot's covered index, so the
         * transition this END encodes is already in the configuration
         * the bound carries.  UNREACHABLE under either shape, and kept as
         * the silent, correct answer if it ever were reached: no bound is
         * ever placed inside a round (the CUT capture refuses a cut a
         * round spans; the SEAT capture refuses a START in effect; an
         * install covers no open round), so every END above a bound
         * names a START above it, which the body holds and the fold from
         * bound + 1 walks; and a seat receives no entry at all (it is
         * installed, never refilled).  A SECOND END for such a round is a
         * defect (INV-JOINT-ONE-END) that this arm leaves uncounted
         * rather than reading it against a log that holds no body below
         * the bound; the duplicate of an OPEN END phase is caught above,
         * before this arm. */
        return KVIDX_OK;
    }

    /* BOTH PROBES READ BEFORE ANY COUNT: a widowed or a second END is
     * counted only on a probe that answered, and a failed read returns
     * its code with nothing counted and nothing transitioned. */
    const kvidxError startHeld =
        kraftLogReadHoldsConfigStartAt(state, roundStart);
    if (kvidxReadFailed(startHeld)) {
        return startHeld;
    }
    kraftRpcUniqueIndex endBelow = 0;
    const kvidxError endHeld = startHeld == KVIDX_OK && idx > roundStart + 1
                                   ? kraftLogReadHoldsJointEndInRange(
                                         state, roundStart, idx - 1, &endBelow)
                                   : KVIDX_ERROR_NOT_FOUND;
    if (kvidxReadFailed(endHeld)) {
        return endHeld;
    }

    if (startHeld == KVIDX_ERROR_NOT_FOUND) {
        kraftNoteJointEndWidowed();
        kraftLogLine(
            "[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
            " names START %" PRIu64
            ", which is NOT in the durable log and lies above the "
            "snapshot bound — the round's START was lost (widowed END); "
            "membership NOT transitioned\n",
            (uint64_t)idx, (uint64_t)roundStart);
        return KVIDX_OK;
    }

    if (endHeld == KVIDX_OK) {
        kraftNoteJointEndAfterFinalize();
        kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                     " names START %" PRIu64
                     ", which ALREADY has its END at index %" PRIu64
                     " — a second END was appended for a round this node has "
                     "finalized; applied as a no-op, membership NOT "
                     "transitioned\n",
                     (uint64_t)idx, (uint64_t)roundStart, (uint64_t)endBelow);
        return KVIDX_OK;
    }

    kraftNoteJointEndOrphanedWindow();
    kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                 " names START %" PRIu64
                 ", which IS in the durable log with no END above it, but "
                 "this node holds no open window — the window was closed "
                 "without its END (a rollback ran against a dropped "
                 "record); membership NOT transitioned\n",
                 (uint64_t)idx, (uint64_t)roundStart);
    return KVIDX_OK;
}

/* CONFIGURATION ENTRIES THIS STATE COULD NOT FOLD WHOLE (kraft.h,
 * kraftConfigPayloadRefusedTotal): counted at the seat's refusal and at
 * each entry refused over a stopped window. */
static _Atomic uint64_t g_config_payload_refused_total = 0;

uint64_t kraftConfigPayloadRefusedTotal(void) {
    return atomic_load_explicit(&g_config_payload_refused_total,
                                memory_order_relaxed);
}

/* Fold a WHOLE configuration entry — the genesis entry, or a forced
 * entry an operator's FORCE appended at a minted term: the members its
 * payload names become the baseline voter set, replacing whatever the
 * baseline held.  The two commands differ in who writes them and at
 * which term, never in what they mean, so they share this one fold.
 *
 * In ONE membership section the members are seated into the NEW set by
 * the seat a START uses (configSeatEntry_), which reuses the node object
 * of an id this state already knows; every baseline member the entry
 * does not name is unseated into the known-peers table (the state's own
 * node is only unseated); and the NEW set becomes the baseline, with the
 * configuration epoch at this entry.  The embedder's transport hook runs
 * after the section, once per record.  Folding
 * the same entry again seats and releases nothing, and a later whole entry
 * replaces this one's baseline the same way, so the entry needs no undo record:
 * a truncation that removes one re-folds the prefix that remains instead
 * (kraftRpcConfigRefoldReadFrom).
 *
 * AN OPEN ROUND.  A genesis entry cannot legitimately meet one (it is
 * index 1), so the genesis fold refuses and the baseline stands.  A
 * FORCED entry OVERRIDES one in either phase (`overridesOpenRound`): a
 * survivor holding an appended, uncommitted START or END whose majority
 * is dead is exactly the state FORCE exists to end — on the forcing
 * member and on every survivor alike — and refusing there would leave
 * that survivor outside the configuration every other survivor folds.  The
 * round is unwound first by the reverts a truncation applies
 * (configUnwindOpenRound_), which leaves the baseline at C_old and
 * NODES_NEW empty, and the fold then runs exactly as on a closed window.
 *
 * AN ENTRY THIS STATE CANNOT NAME WHOLE decides nothing: the seat
 * refuses it by name, and the baseline is EMPTIED rather than kept —
 * every member goes to the known-peers table, self is unseated (so it
 * reads ineligible), and the epoch moves to the entry — because the
 * entry replaced the configuration this state held, and keeping the old
 * one (at a first genesis, the constructor's self seed) would decide on
 * a configuration the log no longer names.  An empty baseline elects and
 * commits nothing.
 *
 * THE VERDICT: true exactly when the swap ran.  Both refusals (an open
 * round it does not override; an entry it cannot name) answer false, and
 * a caller that keeps or refuses a bound reads this bit, never the
 * epoch, since the refused fold moved the epoch too. */
static void configRolesBecomeBaseline_(kraftState *state);
static bool configSeatEntry_(kraftState *state, kraftRpcUniqueIndex idx,
                             const uint8_t *entry, uint32_t entryLen);
static void configConnectEntry_(kraftState *state, const uint8_t *entry,
                                uint32_t entryLen);
static void configRunRelease_(kraftState *state, vecPtr *run, vecPtr *keep);

/* UNWIND THE OPEN ROUND a forced configuration supersedes: the END
 * undo when the END phase is open, then the START undo — the same two
 * reverts, in the same order, a truncation applies to the same round —
 * with each record taken OUT of the journal and released, so nothing
 * left in the journal names a round the forced entry superseded (a
 * later commit or truncation must not finalize or reopen it).
 *
 * A phase with no surviving record (a committed START keeps none; a
 * push may have failed) is unwound from a synthetic one, exactly as the
 * orphan-window repair does: an open END phase has not swapped (the
 * swap closes the phase), so its revert is index restoration alone and
 * never reads a C_old list, and a START's revert reads only NODES_NEW.
 * The view stamp the synthetic records restore is the current one; the
 * whole fold that follows overwrites it.
 *
 * Outside every section on entry: the END take and revert are ONE
 * section (one publication — the taker's argument at
 * configUndoTakeTailForRollback_), and the START revert opens its own,
 * because it sends a GOAWAY to every member it releases. */
static void configUnwindOpenRound_(kraftState *state,
                                   kraftRpcUniqueIndex forcedIdx) {
    KRAFT_NODE_READERS_HOLD(state);
    const kraftRpcUniqueIndex startBefore = state->jointConsensusStartIndex;
    const kraftRpcUniqueIndex endBefore = state->jointConsensusEndIndex;

    if (state->jointConsensusEndIndex != 0) {
        kraftConfigUndo rec;
        bool took = false;
        kraftMembershipMutateBegin(state);
        const kraftRpcUniqueIndex endIdx = state->jointConsensusEndIndex;
        for (size_t r = state->configUndoCount; r > 0;) {
            r--;
            if (state->configUndo[r].kind == KRAFT_CFG_UNDO_END &&
                state->configUndo[r].idx == endIdx) {
                configUndoTakeAt_(state, r, &rec);
                took = true;
                break;
            }
        }
        if (!took) {
            rec = (kraftConfigUndo){
                .idx = endIdx,
                .kind = KRAFT_CFG_UNDO_END,
                .priorJointStart = state->jointConsensusEndRoundStart,
                .priorViewEpoch = kraftStateViewConfigEpoch(state),
                .priorViewEpochDigest = state->viewConfigEpochDigest,
            };
        }
        configUndoApplyEnd(state, &rec);
        kraftMembershipMutateEnd(state);
        configUndoReleaseRecord(&rec);
    }

    if (state->jointConsensusStartIndex != 0) {
        kraftConfigUndo rec;
        bool took = false;
        kraftMembershipMutateBegin(state);
        const kraftRpcUniqueIndex startIdx = state->jointConsensusStartIndex;
        for (size_t r = state->configUndoCount; r > 0;) {
            r--;
            if (state->configUndo[r].kind == KRAFT_CFG_UNDO_START &&
                state->configUndo[r].idx == startIdx) {
                configUndoTakeAt_(state, r, &rec);
                took = true;
                break;
            }
        }
        if (!took) {
            rec = (kraftConfigUndo){
                .idx = startIdx,
                .kind = KRAFT_CFG_UNDO_START,
                .priorStartIndex = 0,
                .priorViewEpoch = kraftStateViewConfigEpoch(state),
                .priorViewEpochDigest = state->viewConfigEpochDigest,
            };
        }
        kraftMembershipMutateEnd(state);
        configUndoApplyStart(state, &rec);
        configUndoReleaseRecord(&rec);
    }

    kraftLogLine("[KRAFT-MEMBERSHIP] forced configuration at index %" PRIu64
                 " OVERRIDES the open round (start=%" PRIu64 " end=%" PRIu64
                 "): unwound to C_old before the whole fold\n",
                 (uint64_t)forcedIdx, (uint64_t)startBefore,
                 (uint64_t)endBefore);
}

/* `epochDigest` is the chain digest at the entry the fold's epoch names:
 * an entry caller's chain at `idx` (the row is in the body), a bound
 * caller's recorded `epochDigest`.  It is written beside the pair on both
 * arms, so the epoch record always names one entry.
 *
 * THE SEAT: the whole fold's one section, published at its exit or at an
 * enclosing section's.  The embedder's transport hook for the members the
 * entry names is the caller's, after every section (configWholeFold_). */
static bool configWholeFoldSeat_(kraftState *state, kraftRpcUniqueIndex idx,
                                 kraftTerm entryTerm, uint64_t epochDigest,
                                 bool overridesOpenRound, uint8_t *entry,
                                 uint32_t entryLen) {
    if (kraftOperatingUnderJointConsensusAny(state) && overridesOpenRound) {
        configUnwindOpenRound_(state, idx);
    }
    if (kraftOperatingUnderJointConsensusAny(state)) {
        kraftLogLine("[KRAFT-INTEGRITY] whole configuration (genesis or "
                     "forced) at index %" PRIu64 " met an open joint round "
                     "(start=%" PRIu64 " end=%" PRIu64
                     "); membership NOT changed\n",
                     (uint64_t)idx, (uint64_t)state->jointConsensusStartIndex,
                     (uint64_t)state->jointConsensusEndIndex);
        return false;
    }

    /* ONE SECTION: the seat, the release and the swap. */
    kraftMembershipMutateBegin(state);
    vecPtr *const oldSet = NODES_OLD_NODES(state);
    vecPtr *const newSet = NODES_NEW_NODES(state);
    if (!oldSet || !newSet || !configSeatEntry_(state, idx, entry, entryLen)) {
        /* Refused by name at the seat: the baseline is emptied and the
         * epoch names the entry, so this state decides nothing. */
        configRunRelease_(state, oldSet, NULL);
        state->viewConfigEpochTerm = entryTerm;
        state->viewConfigEpochIndex = idx;
        state->viewConfigEpochDigest = epochDigest;
        kraftMembershipMutateEnd(state);
        return false;
    }

    /* Release the baseline members the entry does not name, one at a
     * time: each release removes from the set being searched. */
    for (;;) {
        kraftNode *leaving = NULL;
        const uint32_t held = vecPtrCount(oldSet);
        for (uint32_t i = 0; i < held; i++) {
            void *raw = NULL;
            if (vecPtrGet(oldSet, i, &raw) == VEC_OK && raw &&
                !vecPtrContains(newSet, raw)) {
                leaving = (kraftNode *)raw;
                break;
            }
        }
        if (!leaving) {
            break;
        }
        /* Unseated, not released: the peer keeps its object in the
         * known-peers table, so a later entry that names it seats the
         * same object.  The state's own node is only unseated. */
        vecPtrRemoveValue(oldSet, leaving);
        if (leaving != state->self &&
            !kraftStateKnownPeerAdopt(state, leaving)) {
            /* The table already holds this id, so this object is a
             * duplicate: release it the way a shrink does.  Out of
             * both runs already, so the retire door never refuses it. */
            (void)kraftStateDeferNodeFree(state, leaving);
        }
    }

    /* Every remaining baseline member is also in the NEW set, so the
     * clear drops no last reference. */
    configRolesBecomeBaseline_(state);
    vecPtrClear(oldSet);
    NODES_OLD_NODES(state) = newSet;
    NODES_NEW_NODES(state) = oldSet;

    /* Self's eligibility follows at the exit (the learner rule): a voter
     * of the entry reads eligible, a learner of it or a self it does not
     * name reads ineligible. */
    state->viewConfigEpochTerm = entryTerm;
    state->viewConfigEpochIndex = idx;
    state->viewConfigEpochDigest = epochDigest;
    kraftMembershipMutateEnd(state);
    return true;
}

/* THE WHOLE FOLD: the seat, then the transport hook, outside the section
 * (a leaf).  A refused seat connects nothing. */
static bool configWholeFold_(kraftState *state, kraftRpcUniqueIndex idx,
                             kraftTerm entryTerm, uint64_t epochDigest,
                             bool overridesOpenRound, uint8_t *entry,
                             uint32_t entryLen) {
    if (!configWholeFoldSeat_(state, idx, entryTerm, epochDigest,
                              overridesOpenRound, entry, entryLen)) {
        return false;
    }
    configConnectEntry_(state, entry, entryLen);
    return true;
}

/* C_new BECOMES THE BASELINE, roles included: every member of NODES_NEW
 * takes its NEW-run role as its OLD-run role, so the swap that follows
 * relabels a container whose roles already describe the baseline.  A
 * promotion round's member reads LEARNER in OLD and VOTER in NEW until
 * this instant and VOTER in OLD after it.  Called inside the section,
 * before the swap, by finalize and the whole fold alone. */
static void configRolesBecomeBaseline_(kraftState *state) {
    vecPtr *const newSet = NODES_NEW_NODES(state);
    const uint32_t n = newSet ? vecPtrCount(newSet) : 0u;
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(newSet, i, &raw) == VEC_OK && raw) {
            kraftNode *node = (kraftNode *)raw;
            node->role[KRAFT_RUN_OLD] = node->role[KRAFT_RUN_NEW];
        }
    }
}

/* THE START ARM'S SECTION, ONE PER ENTRY: the epoch, the window, the
 * journal record and the seat of every member the entry names move
 * together and are published once, at this section's exit or at an
 * enclosing section's, so no reader ever meets a JOINT view whose NEW
 * lacks a member the entry names.  `entryDigest` is the entry's chain
 * digest, read by the caller before any section (a chain read takes
 * `logReadLock` and has no business inside one).  The caller has
 * established that no round is open.  Returns whether the entry was
 * seated whole; the embedder's transport hook is the caller's, after
 * every section (configConnectEntry_). */
static bool configStartSeat_(kraftState *state, const kraftRpcUniqueIndex idx,
                             const kraftTerm entryTerm,
                             const uint64_t entryDigest, uint8_t *entry,
                             const uint32_t entryLen) {
    kraftMembershipMutateBegin(state);

    /* The view stamp this transition overwrites, read BEFORE it moves so
     * the journal can restore it — the pair and its digest in one read. */
    const kraftViewConfigEpoch priorEpoch = kraftStateViewConfigEpoch(state);
    const uint64_t priorEpochDigest = state->viewConfigEpochDigest;

    state->jointConsensusStartIndex = idx;

    /* THE CONFIGURATION EPOCH MOVES TO THIS ENTRY: a START takes effect
     * at APPEND (Ongaro §4.1's first half), and from here this state's
     * quorum view is C_old u C_new, which is the configuration THIS
     * entry named. */
    state->viewConfigEpochTerm = entryTerm;
    state->viewConfigEpochIndex = idx;
    state->viewConfigEpochDigest = entryDigest;

    /* Journal the transition BEFORE seating NODES_NEW: the record's only
     * content is the window index this overwrote (0: no round is open)
     * and the view stamp, and the NEW set the seat builds is read live
     * by the undo. */
    kraftConfigUndo rec = {
        .idx = idx,
        .kind = KRAFT_CFG_UNDO_START,
        .priorStartIndex = 0,
        .priorViewEpoch = priorEpoch,
        .priorViewEpochDigest = priorEpochDigest,
    };
    /* A START's record is never a due transition (only an END's is), so
     * the disposition is JOURNALED or RELEASED and nothing re-enters the
     * commit funnel from inside this section. */
    (void)configUndoRecord(state, &rec);

    /* THE SEAT, in this section.  An entry this state cannot name whole
     * seats nothing: the window stays open over an empty NEW, which
     * decides nothing (an empty run approves no election and no commit)
     * and is the STOPPED state the START and END arms refuse over, and
     * the learner rule reads ineligible. */
    const bool whole = configSeatEntry_(state, idx, entry, entryLen);
    kraftMembershipMutateEnd(state);
    return whole;
}

/* If our storage command is configuration related, then
 * manage configuration actions here. */
kvidxError kraftRpcJointConsensusFold(kraftState *state,
                                      kraftRpcUniqueIndex idx,
                                      kraftTerm entryTerm, kraftStorageCmd cmd,
                                      uint8_t *entry, uint32_t entryLen) {
    JC_LOG("HANDLER cmd=%d idx=%" PRIu64 " jointStart=%" PRIu64
           " jointEnd=%" PRIu64,
           (int)cmd, (uint64_t)idx, (uint64_t)state->jointConsensusStartIndex,
           (uint64_t)state->jointConsensusEndIndex);

    /* A ROUND'S START ABOVE an open END phase proves that END
     * committed, so finish its transition before this one is applied —
     * see the proof in configUndoCompleteOpenEndPhase.  A catch-up
     * batch is the ordinary producer: it can carry an END and the NEXT
     * round's START in one AppendEntries, ahead of the leaderCommit
     * that would otherwise close the phase.
     *
     * A START ONLY.  Two exclusions, for two different reasons:
     *
     *   - A DATA entry above the END proves nothing (a leader keeps
     *     taking writes while its own END is still in flight), so
     *     admitting one would close the phase on no evidence at all.
     *
     *   - An END above an open END is, by INV-JOINT-ONE-END, NEVER
     *     authored: both drivers of the one producer decide inside the
     *     owner's act that appends, and the first END's append closes
     *     the window inside that same act.  So an END
     *     arriving here is the duplicate the END arm counts, never
     *     proof of anything — and admitting it as proof is precisely
     *     the defect this arm was found by: the round finalized on
     *     every node at the SECOND END's APPEND (the OLD<-NEW swap,
     *     the departing members' GOAWAY, and the DROP of the first
     *     END's undo record) while the first END was still
     *     uncommitted.
     *
     * The premise stands for the START case because a leader appends a
     * START only once an entry of its own term has committed
     * (INV-KRAFT-CONFIG-AFTER-OWN-TERM-COMMIT), which commits every END
     * below it.  The JOINT_OPEN gate holds from the START's append
     * through the END's COMMIT on a leader that saw both, but not on
     * one whose boot fold closed an END it never saw commit. */
    if (state->jointConsensusEndIndex != 0 &&
        idx > state->jointConsensusEndIndex &&
        cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        configUndoCompleteOpenEndPhase(state);
    }

    if (cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        /* Idempotent: leader catchup + follower retransmit paths may
         * re-decode the same START entry through this function.  If
         * we already entered joint consensus for THIS index, skip. */
        if (state->jointConsensusStartIndex == idx) {
            return KVIDX_OK;
        }

        /* ASSERT-CONTRACT (Class A, INDEX-BASED — discriminated).
         *
         * Invariant: reaching here means we are NOT already inside a
         * different joint round.  kraftOperatingUnderJointConsensusOldNew
         * is defined purely as !!jointConsensusStartIndex (kraft.h) and
         * ...New as !!jointConsensusEndIndex — both index-based, not
         * connectivity-based.  The idempotency guard above already
         * returned for a re-delivery of THIS index, so control only
         * arrives here to begin a round whose START index differs from
         * any currently-open one.
         *
         * WHY IT IS TRUE: every path that removes a config entry from
         * the log now reverts the transition that entry applied (the
         * undo journal, popped at both truncation sites in rpcFollower),
         * so a non-zero jointConsensusStartIndex here implies a LIVE
         * in-log START at that index.  A second START while one is
         * in-log is the genuine violation: the two rounds' NEW sets are
         * both partially materialised and neither is authoritative, and
         * there is no defined repair.  Fail-fast is right there.
         *
         * The premise that used to stand here — "the sole producer is
         * the leader-gated MEET/FORGET verb, which serializes membership
         * ops, so a firing means an overlapping joint run" — was FALSE,
         * and its counterexample is what this whole mechanism exists
         * for: producer serialization says nothing about a follower
         * whose window index was orphaned when a conflicting
         * AppendEntries truncated the START out from under it.  The
         * probe below discriminates that (repairable) case and repairs
         * it, so the assert keeps only the corruption it was written
         * for.  With the truncation-site rollback in place the repair
         * arm is unreachable BY CONSTRUCTION; it stays as a counted last
         * line of defence, so a future regression in any NEW removal
         * path is loud and survivable instead of an abort under load.
         *
         * Re-verified under restart-replay reconstruction (kraftApplyCommitted
         * gated by replayReconstructActive): reconstruction sets
         * jointConsensusStartIndex to the round's REAL committed index,
         * so a later re-delivery of that same START (live catch-up AE)
         * is either not-newly-appended (append path never re-fires
         * IfNecessary) or hits the ==idx idempotency return above — it
         * can NOT reach these asserts.  Pinned by the mid-joint SIGKILL
         * matrix (test_mid_joint_sigkill_matrix.py). */
        /* THE ORPHAN PROBE STAYS OUTSIDE THE SECTION, deliberately:
         * kraftLogReadHoldsConfigStartAt takes `logReadLock` internally, and
         * a log read has no business inside the membership section.  The
         * repair it drives, configUndoApplyStart, takes the section for
         * itself, so the MUTATION is covered; what is left outside is a
         * log read on an arm the tree already holds unreachable by
         * construction. */
        const kvidxError orphanProbe =
            kraftOperatingUnderJointConsensusOldNew(state)
                ? kraftLogReadHoldsConfigStartAt(
                      state, state->jointConsensusStartIndex)
                : KVIDX_OK;
        if (kvidxReadFailed(orphanProbe)) {
            /* THE PROBE FAILED: whether the window's START is gone is not
             * known, so nothing is reverted and nothing folded; the
             * caller refuses this entry by its own arm. */
            kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_START at index "
                         "%" PRIu64 " NOT folded: the probe of the open "
                         "window's START at %" PRIu64 " failed (%s)\n",
                         (uint64_t)idx,
                         (uint64_t)state->jointConsensusStartIndex,
                         kvidxErrorString(orphanProbe));
            return orphanProbe;
        }
        if (orphanProbe == KVIDX_ERROR_NOT_FOUND) {
            kraftNoteJointWindowRolledBackStale();
            kraftLogLine("[KRAFT-INTEGRITY] joint window at index %" PRIu64
                         " has NO START in the log while a fresh START arrives "
                         "at %" PRIu64 " — a log-removal path left the window "
                         "orphaned; reverting to the prior configuration and "
                         "proceeding\n",
                         (uint64_t)state->jointConsensusStartIndex,
                         (uint64_t)idx);
            /* Ongaro §4.1 requires reverting to the prior configuration
             * when the entry leaves the log.  NODES_OLD still holds it
             * verbatim (START never touches OLD), so the revert is the
             * same one the journal applies. */
            /* The view stamp this synthetic record restores is the
             * ZERO one, deliberately: this arm exists because a
             * log-removal path left the window orphaned, so this node
             * cannot name the entry its current view came from and must
             * not claim one.  The fresh START below immediately stamps
             * its own epoch. */
            const kraftConfigUndo synthetic = {
                .idx = state->jointConsensusStartIndex,
                .kind = KRAFT_CFG_UNDO_START,
                .priorStartIndex = 0,
            };
            configUndoApplyStart(state, &synthetic);
        }

        /* A STOPPED ROUND REFUSES THE NEXT START, BY NAME.  A round open
         * with an EMPTY NEW is stopped, in either phase.  In the joint
         * window it has one producer: a START this state could not name
         * whole (the refusal below), whose START is still in the log —
         * the orphan probe above passed it.  In the END phase it is a
         * completion whose swap was refused just above (finalize refuses
         * an empty NEW and takes nothing); no public door empties an
         * open round's NEW, so that shape is a write outside the
         * contract, and it is refused here BY CODE, in every build, not
         * by the asserts below.  The group is stopped on this node until
         * the log moves the round: a truncation that takes its START or
         * END back (its undo), an overriding whole fold that unwinds it,
         * or a bound that folds past it.  Seating a START over it would
         * open a second round on an unfinished one, and the next
         * completion would install that START's uncommitted C_new as the
         * baseline. */
        if (kraftOperatingUnderJointConsensusAny(state) &&
            vecPtrCount(NODES_NEW_NODES(state)) == 0) {
            atomic_fetch_add_explicit(&g_config_payload_refused_total, 1,
                                      memory_order_relaxed);
            kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_START at index "
                         "%" PRIu64 " REFUSED: this node is STOPPED in the "
                         "round opened at START %" PRIu64 " (END phase at "
                         "%" PRIu64 "), whose configuration it cannot "
                         "install; it decides nothing until the log moves "
                         "that round; kraft_config_payload_refused_total\n",
                         (uint64_t)idx,
                         (uint64_t)(state->jointConsensusStartIndex
                                        ? state->jointConsensusStartIndex
                                        : state->jointConsensusEndRoundStart),
                         (uint64_t)state->jointConsensusEndIndex);
            return KVIDX_OK;
        }

        assert(!kraftOperatingUnderJointConsensusOldNew(state));
        assert(!kraftOperatingUnderJointConsensusNew(state));

        /* THE ENTRY'S DIGEST, read before the section (a chain read takes
         * `logReadLock` and has no business inside it): the entry is in
         * the log and staged on the chain when this arm runs, so the
         * owner's view holds it. */
        const uint64_t entryDigest = kraftLogChainViewDigestAt(state, idx);

        /* THE START'S SEAT is one section (configStartSeat_); the
         * embedder's transport hook runs after it. */
        if (configStartSeat_(state, idx, entryTerm, entryDigest, entry,
                             entryLen)) {
            configConnectEntry_(state, entry, entryLen);
        }
    } else if (cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END) {
        /* THE ROUND KEY, read FIRST — every arm below is decided by it.
         *
         * An END names the round it closes by carrying its START's log
         * index (INV-JOINT-ONE-END).  Reading the round from the entry
         * rather than inferring it from the phase index is the whole
         * point: the phase index is exactly the field a duplicate END
         * confuses, and a discriminator built on it cannot tell "an END
         * with no START" from "a second END after a finalized round". */
        kraftRpcUniqueIndex roundStart = 0;
        if (!jointEndRoundKeyDecode_(entry, entryLen, &roundStart)) {
            kraftNoteJointEndMalformed();
            kraftLogLine(
                "[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index %" PRIu64
                " carries no readable round key (payload %" PRIu32
                " bytes) — the round it closes cannot be named; applied "
                "as a no-op, membership NOT transitioned\n",
                (uint64_t)idx, entryLen);
            return KVIDX_OK;
        }

        /* Idempotent: same retransmit consideration as START. */
        if (state->jointConsensusEndIndex == idx) {
            return KVIDX_OK;
        }

        /* CASE (i) — THE ROUND'S OWN FIRST END: the OLD+NEW joint
         * window this entry closes is open on THIS node at exactly the
         * index the entry names (its matching START set
         * jointConsensusStartIndex — either at append time, or on
         * restart via the replayReconstructActive reconstruction pass
         * in kraftApplyCommitted).  Everything below the phase entry is the
         * live transition; every other shape is one of the four no-op arms
         * after it, none of which may run finalize.
         *
         * Re-running finalize outside the window would be actively
         * wrong: finalize swaps NODES_NEW into NODES_OLD, and NODES_NEW
         * is empty outside a joint window, so it would ERASE
         * membership.
         *
         * Raft joint-consensus safety (Ongaro §4.3/§6: OLD∪NEW majority
         * during the joint window) is preserved because the leader's own
         * live joint state — not this follower-side reconciliation —
         * governs commit quorum (majorityOfAllNodesLoggedEntry reads only
         * the LOCAL state's joint indices and node vecs, so a follower's
         * rollback changes nothing the leader reads).
         *
         * A STOPPED ROUND REFUSES EVERY END, BY NAME, before the round
         * key is compared, in either phase: the stopped round's own END
         * would erase the voter set (its NEW is empty), a later round's
         * END names a START this node refused, so it would fail the round
         * key and read that START's window as one closed without its END,
         * and an END arriving over an END phase whose swap was refused
         * must not be read as a duplicate of a round that closed.  Every
         * END over the stop is therefore refused here and counted; the
         * round stays open until the log moves it.  THIS TEST IS THE ONE
         * GUARD against entering an END phase over an empty NEW: past it,
         * a window whose START index equals this END's round key was
         * seated whole by that START, so its NEW is populated. */
        if (kraftOperatingUnderJointConsensusAny(state) &&
            vecPtrCount(NODES_NEW_NODES(state)) == 0) {
            atomic_fetch_add_explicit(&g_config_payload_refused_total, 1,
                                      memory_order_relaxed);
            kraftLogLine("[KRAFT-INTEGRITY] JOINT_CONSENSUS_END at index "
                         "%" PRIu64 " (round %" PRIu64 ") REFUSED: this "
                         "node is STOPPED in the round opened at START "
                         "%" PRIu64 " (END phase at %" PRIu64 "), whose "
                         "configuration it cannot install; round left "
                         "open; kraft_config_payload_refused_total\n",
                         (uint64_t)idx, (uint64_t)roundStart,
                         (uint64_t)(state->jointConsensusStartIndex
                                        ? state->jointConsensusStartIndex
                                        : state->jointConsensusEndRoundStart),
                         (uint64_t)state->jointConsensusEndIndex);
            return KVIDX_OK;
        }

        if (state->jointConsensusStartIndex != roundStart) {
            return jointEndApplyOutsideRoundRead_(state, idx, roundStart);
        }

        /* THE READER HOLD, ENTERED BEFORE THE CAPTURE — after every
         * early return above, so every path that captures a list is
         * inside it, and scoped to this block, so it exits after the due
         * transition below and the record's release.  The due arm keeps
         * the record as a LOCAL, outside the journal and therefore
         * outside the scrub, across a transition that dereferences every
         * slot; a hold entered before the copy is what keeps each slot's
         * memory, because any retire after the copy lands while it is
         * open (INV-KRAFT-CONFIG-UNDO-LIST-IS-SCRUBBABLE-OR-HELD, kraft.h).
         * Lock-free, so it joins no lock order, and it nests inside the
         * embedder's frame scope and the commit funnel's hold. */
        KRAFT_NODE_READERS_HOLD(state);

        /* THE ENTRY'S DIGEST, read before the section, as the START arm
         * reads its own. */
        const uint64_t entryDigest = kraftLogChainViewDigestAt(state, idx);

        /* THE END ARM'S SECTION.  It covers the C_old copy, the phase
         * writes AND the record's disposition together, because that
         * copy is the ONLY surviving picture of C_old once finalize's
         * clear runs, and it is what a rollback rebuilds from and what
         * the departing members' GOAWAY set is derived from: a copy
         * taken while a tick retire was mid-removal yields a record
         * that either omits a departing member (whose GOAWAY and final
         * AppendEntries are then never sent) or names a
         * node the retire released.  That is the one mutator-
         * versus-walker row whose consequence reaches DURABLE
         * membership rather than a render.
         *
         * THE JOURNAL PUSH IS INSIDE IT, exactly as the START arm's is.
         * A record pushed from a second section is, between the two, a
         * list in no journal and under no hold, and a retire that
         * lands there detaches its node, scrubs a journal that does not
         * yet hold the record, and retires it — the record is then
         * pushed naming a node the arena frees the moment the frame's
         * readers leave, and the next round's START hands that address
         * to a GOAWAY. */
        kraftMembershipMutateBegin(state);

        /* Capture the pre-transition picture BEFORE any mutation: the
         * commit transition's swap drops the OLD list from the vecs
         * (vecPtrClear, no free), so this copy is the only surviving
         * record of C_old — and it is what both the undo and the END's
         * deferred commit transition consume. */
        kraftConfigUndo rec = {
            .idx = idx,
            .kind = KRAFT_CFG_UNDO_END,
            .priorJointStart = state->jointConsensusStartIndex,
            .priorViewEpoch = kraftStateViewConfigEpoch(state),
            .priorViewEpochDigest = state->viewConfigEpochDigest,
        };
        bool oldCaptured = true;
        rec.priorOldNodes = configUndoCopyOldNodes(
            state, &rec.priorOldCount, &rec.priorOldIds, &oldCaptured);

        /* ENTER THE END PHASE — and only that.  From here the
         * configuration is C_new (jointConsensusEndIndex names the
         * phase, and every quorum consumer reads C_new through
         * kraftQuorumNodeSets), while the vecs still hold C_old and
         * C_new so the fan-out keeps reaching the members this round
         * removes.  The OLD<-NEW swap, and with it the narrowing of the
         * fan-out, ride the END's COMMIT: a departing member has to
         * receive this entry AND learn it committed before it can run
         * its own retirement. */
        state->jointConsensusStartIndex = 0; /* reset */
        state->jointConsensusEndIndex = idx;
        /* THE PHASE'S ROUND KEY, written here and only where the phase
         * index is written: it is what a later END is compared against
         * to answer "does this entry close the round I am already
         * closing" without a log scan. */
        state->jointConsensusEndRoundStart = roundStart;

        /* THE CONFIGURATION EPOCH MOVES TO THE END'S ENTRY.  The phase
         * this entry opens is one in which quorum reads C_new ALONE, so
         * the effective configuration changed and it changed BECAUSE OF
         * THIS ENTRY — which is what the epoch names.  It does not move
         * again at the END's commit: finalize performs that same
         * configuration, it does not author a different one. */
        state->viewConfigEpochTerm = entryTerm;
        state->viewConfigEpochIndex = idx;
        state->viewConfigEpochDigest = entryDigest;

        /* Due now when this index is already committed (the boot fold
         * below the seeded frontier); otherwise the record is in the
         * journal, for the commit funnel, before this section ends. */
        const configUndoDisposition disposition = configUndoRecord(state, &rec);
        /* A JOURNALED record whose C_old could not be captured in full is
         * a transition the journal cannot reproduce: its shape-two revert
         * would re-seat an empty or unnameable C_old.  Counted in the
         * section that journaled it.  A DUE record never enters the
         * journal (its entry is committed and never truncated), and a
         * RELEASED one was already counted by configUndoRecord. */
        if (disposition == CONFIG_UNDO_JOURNALED && !oldCaptured) {
            configUndoNoteIncomplete_(state, idx, "C_old capture failed");
        }
        kraftMembershipMutateEnd(state);

        /* The first instant after the capture at which another mutator
         * can act.  On the JOURNALED arm the list belongs to the journal
         * from here, so the seam is handed the index and the arm, never
         * the record. */
        const kraftConfigUndoAfterCaptureSeam seam = atomic_load_explicit(
            &g_configUndoAfterCaptureSeam, memory_order_acquire);
        if (seam) {
            seam(state, idx, disposition == CONFIG_UNDO_DUE_NOW);
        }

        /* THE DUE TRANSITION, OUTSIDE the section above, and it must be:
         * its second half is the IRREVOCABLE one — the departing
         * members' catch-up and GOAWAY, notify_self_removed, the
         * step-down, the timer stops, the deferred transfer cancel — and
         * none of those may run under this leaf.  Its FIRST half
         * (finalize) opens a section of its own.  The record is this
         * block's local, covered by the hold entered before its copy. */
        if (disposition == CONFIG_UNDO_DUE_NOW) {
            configUndoRunEndCommitTransition(state, &rec);
            configUndoReleaseRecord(&rec);
        }
    } else if (cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS) {
        (void)configWholeFold_(state, idx, entryTerm,
                               kraftLogChainViewDigestAt(state, idx),
                               /*overridesOpenRound=*/false, entry, entryLen);
    } else if (cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED) {
        /* A FORCED ROW SEATS ITS CONFIGURATION PART (rpc.h, THE FORCED
         * ROW); its left-out triples are the embedder's, read at the
         * apply.  A row that does not read whole is CORRUPT, and every
         * caller of this dispatch refuses by its own arm: the boot fold
         * refuses the boot, a follower keeps the frame's entries below
         * this one, trims from it and answers a mismatch, the forcer
         * (which read its row back before the append) never meets it, the
         * refold returns the code.  Nothing is seated from a row that does not
         * read. */
        const uint8_t *configuration = NULL;
        size_t configurationLen = 0;
        if (!kraftForcedRowRead(entry, entryLen, &configuration,
                                &configurationLen, NULL, NULL, NULL)) {
            kraftLogLine("[KRAFT-INTEGRITY] FORCED configuration row at "
                         "index %" PRIu64 " term %" PRIu64
                         " does not read as a configuration and its "
                         "left-out members (%" PRIu32
                         " bytes): refused, nothing seated\n",
                         (uint64_t)idx, (uint64_t)entryTerm, entryLen);
            return KVIDX_ERROR_CORRUPT;
        }
        /* The CONFIGURATION is borrowed from `entry`, the caller's own
         * mutable copy. */
        (void)configWholeFold_(
            state, idx, entryTerm, kraftLogChainViewDigestAt(state, idx),
            /*overridesOpenRound=*/true, (uint8_t *)(uintptr_t)configuration,
            (uint32_t)configurationLen);
    }
    return KVIDX_OK;
}

/* ════════════════════════════════════════════════════════════════════
 * THE CONFIGURATION PAYLOAD PARSER (kraft.h, kraftMemberRecord)
 *
 * ONE parser for every configuration entry — a JOINT_CONSENSUS_START,
 * the genesis entry, and the submit-time judge — so the set a leader
 * judges, the set a follower seats and the set a founder writes are
 * one reading of the same bytes.  It validates the WHOLE payload
 * before visiting any record: a payload that does not parse is refused
 * whole, and no member of it is ever seated (the previous walk broke at
 * the first element that did not continue a pair, which seated a
 * PREFIX of a malformed configuration).
 * ==================================================================== */
static bool configBoxIsBytes_(const databox *box) {
    return box->type == DATABOX_BYTES || box->type == DATABOX_BYTES_EMBED ||
           box->type == DATABOX_BYTES_NEVER_FREE;
}

static const uint8_t *configBoxBytes_(const databox *box) {
    return box->type == DATABOX_BYTES_EMBED ? box->data.bytes.embed
                                            : box->data.bytes.start;
}

/* Copy a bytes box into a fixed buffer, truncating to fit and always
 * terminating. */
static void configBoxCopy_(const databox *box, char *out, size_t cap) {
    const uint8_t *bytes = configBoxBytes_(box);
    const size_t len = (size_t)box->len;
    const size_t copy = len < cap - 1 ? len : cap - 1;
    if (bytes && copy > 0) {
        memcpy(out, bytes, copy);
    }
    out[copy] = '\0';
}

/* Read the `count` elements that start at `fe` into `box`.  Returns the
 * element after them (NULL at the flex's end) with *ok = true, or NULL
 * with *ok = false when fewer than `count` elements remain: the one walk
 * of every fixed-width record this file decodes. */
static flexEntry *configBoxesRead_(const flex *f, flexEntry *fe, databox *box,
                                   const size_t count, bool *ok) {
    flexEntry *at = fe;
    for (size_t i = 0; i < count; i++) {
        if (!at) {
            *ok = false;
            return NULL;
        }
        flexGetByType(at, &box[i]);
        at = flexNext(f, at);
    }
    *ok = true;
    return at;
}

/* Decode the record whose first element is `fe`.  Returns the element
 * after the record, or NULL with *ok = false when the four elements do
 * not form a record. */
static flexEntry *configRecordDecode_(const flex *f, flexEntry *fe,
                                      kraftMemberRecord *out, bool *ok) {
    databox box[4] = {{0}, {0}, {0}, {0}};
    flexEntry *const at = configBoxesRead_(f, fe, box, 4, ok);
    if (!*ok) {
        return NULL;
    }
    if (!configBoxIsBytes_(&box[0]) || box[1].type != DATABOX_UNSIGNED_64 ||
        box[2].type != DATABOX_UNSIGNED_64 || !configBoxIsBytes_(&box[3])) {
        *ok = false;
        return NULL;
    }
    if (box[2].data.u64 != (uint64_t)KRAFT_MEMBER_VOTER &&
        box[2].data.u64 != (uint64_t)KRAFT_MEMBER_LEARNER) {
        *ok = false;
        return NULL;
    }
    memset(out, 0, sizeof(*out));
    configBoxCopy_(&box[0], out->ip.ip, sizeof(out->ip.ip));
    /* The port is narrowed exactly as every seat narrows it, so the id
     * a judge derives is the id the member is connected under. */
    out->ip.port = (int)(uint16_t)box[1].data.u64;
    out->ip.family = KRAFT_IPv4;
    out->ip.outbound = true;
    out->role = (kraftMemberRole)box[2].data.u64;
    configBoxCopy_(&box[3], out->endpoint, sizeof(out->endpoint));
    *ok = true;
    return at;
}

bool kraftConfigPayloadParse(const uint8_t *bytes, size_t len,
                             size_t *outMembers, bool *outHasTrailer,
                             uint64_t *outTrailer, kraftConfigMemberVisit visit,
                             void *ud) {
    if (outMembers) {
        *outMembers = 0;
    }
    if (outHasTrailer) {
        *outHasTrailer = false;
    }
    if (outTrailer) {
        *outTrailer = 0;
    }
    if (!bytes || len == 0 || len > UINT32_MAX ||
        !flexValidateBuffer(bytes, len)) {
        return false;
    }
    const flex *f = (const flex *)bytes;

    /* PASS ONE: the whole shape, nothing seated. */
    size_t members = 0;
    bool hasTrailer = false;
    uint64_t trailer = 0;
    for (flexEntry *fe = flexHead(f); fe;) {
        databox head = {0};
        flexGetByType(fe, &head);
        if (head.type == DATABOX_UNSIGNED_64) {
            /* The trailer: one unsigned, and it must be the last
             * element. */
            if (flexNext(f, fe) != NULL) {
                return false;
            }
            hasTrailer = true;
            trailer = head.data.u64;
            break;
        }
        kraftMemberRecord rec;
        bool ok = false;
        fe = configRecordDecode_(f, fe, &rec, &ok);
        if (!ok) {
            return false;
        }
        members++;
    }
    if (members == 0) {
        return false;
    }
    if (outMembers) {
        *outMembers = members;
    }
    if (outHasTrailer) {
        *outHasTrailer = hasTrailer;
    }
    if (outTrailer) {
        *outTrailer = trailer;
    }

    /* PASS TWO: the visit, over a payload pass one accepted whole.  A
     * visitor returning false stops the walk; the parse still reports
     * the payload as well-formed. */
    if (!visit) {
        return true;
    }
    for (flexEntry *fe = flexHead(f); fe;) {
        databox head = {0};
        flexGetByType(fe, &head);
        if (head.type == DATABOX_UNSIGNED_64) {
            break;
        }
        kraftMemberRecord rec;
        bool ok = false;
        fe = configRecordDecode_(f, fe, &rec, &ok);
        if (!ok || !visit(ud, &rec)) {
            break;
        }
    }
    return true;
}

/* Build one record's flex elements onto `*f`. */
static void configRecordEncode_(flex **f, const kraftMemberRecord *m) {
    flexPushBytes(f, m->ip.ip, strnlen(m->ip.ip, sizeof(m->ip.ip)),
                  FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(f, (uint64_t)(uint16_t)m->ip.port, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(f, (uint64_t)m->role, FLEX_ENDPOINT_TAIL);
    flexPushBytes(f, m->endpoint, strnlen(m->endpoint, sizeof(m->endpoint)),
                  FLEX_ENDPOINT_TAIL);
}

flex *kraftConfigPayloadBuild(const kraftMemberRecord *members, size_t count) {
    if (!members || count == 0) {
        return NULL;
    }
    flex *f = flexNew();
    if (!f) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        configRecordEncode_(&f, &members[i]);
    }
    return f;
}

/* ════════════════════════════════════════════════════════════════════
 * THE FORCED ROW'S CODEC (rpc.h, kraftForcedLeftOut): the forced
 * configuration as ONE bytes element, then one triple per left-out
 * member.  One builder and one reader, so the forcer that writes the
 * row, every fold that seats its CONFIGURATION and the embedder that
 * reads its left-out set at the apply read the same bytes one way.
 * ==================================================================== */
#define KRAFT_FORCED_LEFT_OUT_ELEMENTS 3

flex *kraftForcedRowBuild(const uint8_t *configuration, size_t configurationLen,
                          const kraftForcedLeftOut *leftOut, size_t count) {
    if (!configuration || configurationLen == 0 || (count > 0 && !leftOut)) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        if (leftOut[i].nodeId == 0) {
            return NULL;
        }
    }
    flex *f = flexNew();
    if (!f) {
        return NULL;
    }
    flexPushBytes(&f, configuration, configurationLen, FLEX_ENDPOINT_TAIL);
    for (size_t i = 0; i < count; i++) {
        flexPushUnsigned(&f, leftOut[i].nodeId, FLEX_ENDPOINT_TAIL);
        flexPushBytes(&f, leftOut[i].address,
                      strnlen(leftOut[i].address, sizeof(leftOut[i].address)),
                      FLEX_ENDPOINT_TAIL);
        flexPushUnsigned(&f, (uint64_t)leftOut[i].port, FLEX_ENDPOINT_TAIL);
    }
    return f;
}

/* Decode the triple whose first element is `fe`.  Returns the element
 * after it, or NULL with *ok = false when the three elements do not form
 * a triple. */
static flexEntry *forcedLeftOutDecode_(const flex *f, flexEntry *fe,
                                       kraftForcedLeftOut *out, bool *ok) {
    databox box[KRAFT_FORCED_LEFT_OUT_ELEMENTS] = {{0}, {0}, {0}};
    flexEntry *const at =
        configBoxesRead_(f, fe, box, KRAFT_FORCED_LEFT_OUT_ELEMENTS, ok);
    if (!*ok) {
        return NULL;
    }
    if (box[0].type != DATABOX_UNSIGNED_64 || box[0].data.u64 == 0 ||
        !configBoxIsBytes_(&box[1]) || box[2].type != DATABOX_UNSIGNED_64 ||
        box[2].data.u64 > (uint64_t)UINT16_MAX ||
        (size_t)box[1].len >= sizeof(out->address)) {
        *ok = false;
        return NULL;
    }
    memset(out, 0, sizeof(*out));
    out->nodeId = box[0].data.u64;
    configBoxCopy_(&box[1], out->address, sizeof(out->address));
    out->port = (uint16_t)box[2].data.u64;
    *ok = true;
    return at;
}

bool kraftForcedRowRead(const uint8_t *row, size_t len,
                        const uint8_t **outConfiguration,
                        size_t *outConfigurationLen, size_t *outLeftOut,
                        kraftForcedLeftOutVisit visit, void *ud) {
    if (outConfiguration) {
        *outConfiguration = NULL;
    }
    if (outConfigurationLen) {
        *outConfigurationLen = 0;
    }
    if (outLeftOut) {
        *outLeftOut = 0;
    }
    if (!row || len == 0 || len > UINT32_MAX || !flexValidateBuffer(row, len)) {
        return false;
    }
    const flex *f = (const flex *)row;
    flexEntry *const head = flexHead(f);
    if (!head) {
        return false;
    }
    databox cfg = {0};
    flexGetByType(head, &cfg);
    /* THE CONFIGURATION, whole: member records and no trailer.  A row of
     * bare member records opens with an address string, which is no
     * configuration, so the earlier shape is refused here by name. */
    bool hasTrailer = false;
    if (!configBoxIsBytes_(&cfg) || cfg.len == 0 ||
        !kraftConfigPayloadParse(configBoxBytes_(&cfg), (size_t)cfg.len, NULL,
                                 &hasTrailer, NULL, NULL, NULL) ||
        hasTrailer) {
        return false;
    }

    /* PASS ONE: every triple, nothing reported. */
    size_t leftOut = 0;
    for (flexEntry *fe = flexNext(f, head); fe;) {
        kraftForcedLeftOut rec;
        bool ok = false;
        fe = forcedLeftOutDecode_(f, fe, &rec, &ok);
        if (!ok) {
            return false;
        }
        leftOut++;
    }
    if (outConfiguration) {
        *outConfiguration = configBoxBytes_(&cfg);
    }
    if (outConfigurationLen) {
        *outConfigurationLen = (size_t)cfg.len;
    }
    if (outLeftOut) {
        *outLeftOut = leftOut;
    }

    /* PASS TWO: the visit, over a row pass one accepted whole. */
    if (!visit) {
        return true;
    }
    for (flexEntry *fe = flexNext(f, head); fe;) {
        kraftForcedLeftOut rec;
        bool ok = false;
        fe = forcedLeftOutDecode_(f, fe, &rec, &ok);
        if (!ok || !visit(ud, &rec)) {
            break;
        }
    }
    return true;
}

/* ════════════════════════════════════════════════════════════════════
 * THE ENTRY IS THE ELECTORATE: every member this configuration entry
 * names is seated here, inside the caller's one membership section, so
 * every quorum, tally and commit decision is taken over the set the log
 * names.
 *
 * A member no transport reaches is still a member: it counts in every
 * denominator and is credited nothing until it answers.  An entry this
 * state cannot name whole seats nothing and decides nothing.
 *
 * The set seated for an entry is a function of the entry alone:
 * { (config.nodeIdForEndpoint(r), r.role) : r a record of the entry },
 * the derivation pure and one function on every member of a group, and
 * an entry at (term, index) the same bytes on every node that holds it
 * (Log Matching).  So every node at one configuration epoch seats ONE
 * member set FOR THE CONFIGURATION THAT EPOCH'S ENTRY NAMES, and the
 * section publishes it once, at its outermost exit, with the window and
 * the epoch it belongs to.
 *
 * That is a statement about the entry's configuration, not the whole
 * published view.  A node that has not yet committed a round's END still
 * shows the END window (OLD and NEW, e.g. old=[2 4 5] new=[2 3 4 5])
 * while a peer at the same epoch that has committed it shows the closed
 * baseline (old=[2 3 4 5]); both are correct.  A check that compares
 * whole views across nodes at one epoch must compare the configuration
 * the epoch names, not the window around it.
 * ════════════════════════════════════════════════════════════════════ */

/* The id a record names, through the embedder's one derivation. */
static kraftNodeId configRecordId_(const kraftState *state,
                                   const kraftMemberRecord *rec) {
    return state->config.nodeIdForEndpoint(
        rec->ip.ip, strnlen(rec->ip.ip, sizeof(rec->ip.ip)), rec->ip.port);
}

/* The object of a run whose id is `id`, or NULL.  Section held. */
static kraftNode *configRunNodeById_(vecPtr *run, const kraftNodeId id) {
    const uint32_t n = run ? vecPtrCount(run) : 0u;
    for (uint32_t i = 0; i < n; i++) {
        void *raw = NULL;
        if (vecPtrGet(run, i, &raw) == VEC_OK && raw &&
            ((kraftNode *)raw)->nodeId == id) {
            return (kraftNode *)raw;
        }
    }
    return NULL;
}

/* The address a record states becomes its object's client address. */
static void configClientAddressFrom_(kraftClient *client,
                                     const kraftMemberRecord *rec) {
    const size_t len = strnlen(rec->ip.ip, sizeof(client->ip.ip) - 1);
    memcpy(client->ip.ip, rec->ip.ip, len);
    client->ip.ip[len] = '\0';
    client->ip.port = rec->ip.port;
    client->ip.family = rec->ip.family ? rec->ip.family : KRAFT_IPv4;
    client->ip.outbound = true;
}

typedef enum configSeatSource_ {
    CONFIG_SEAT_FROM_STATE, /* self, or an object a run already holds */
    CONFIG_SEAT_FROM_TABLE, /* taken out of the known-peers table */
    CONFIG_SEAT_FRESH,      /* minted here */
} configSeatSource_;

typedef struct configSeatWalk_ {
    kraftState *state;
    bool whole; /* every record named and seated so far */
    const char *refusal;
} configSeatWalk_;

/* THE NAME PASS: every record derives a nonzero id, mutating nothing. */
static bool configNameVisit_(void *ud, const kraftMemberRecord *rec) {
    configSeatWalk_ *walk = (configSeatWalk_ *)ud;
    if (configRecordId_(walk->state, rec) == 0) {
        walk->whole = false;
        walk->refusal = "a member record derives no node id";
        return false;
    }
    return true;
}

/* The object a record's id seats: self when the id is self's; else the
 * object a run holds for it (OLD, then NEW, so a record repeated in one
 * entry seats one object); else the known-peers table's object, seeded
 * as a re-admitted peer; else a fresh one, VERIFIED, its next index the
 * pre-mint tail + 1 (this may run inside the leader's open log
 * transaction, where the bound-aware read would already see the
 * appended entry), its client address the record's.  NULL only when an
 * allocation failed.  Section held. */
static kraftNode *configSeatObjectFor_(kraftState *state, const kraftNodeId id,
                                       const kraftMemberRecord *rec,
                                       configSeatSource_ *source) {
    *source = CONFIG_SEAT_FROM_STATE;
    if (state->self && state->self->nodeId == id) {
        return state->self;
    }
    kraftNode *node = configRunNodeById_(NODES_OLD_NODES(state), id);
    if (!node) {
        node = configRunNodeById_(NODES_NEW_NODES(state), id);
    }
    if (node) {
        return node;
    }
    node = kraftStateKnownPeerTake(state, id);
    if (node) {
        *source = CONFIG_SEAT_FROM_TABLE;
        /* A table object adopted from a frame carries no address; the
         * entry that names it states one. */
        if (node->client && node->client->ip.ip[0] == '\0') {
            configClientAddressFrom_(node->client, rec);
        }
        /* Its match is no proof and its slot names a send that never
         * happened while it sat in the table (rpcLeader.h). */
        kraftLeaderPeerRecordSeed(state, node,
                                  kraftNodeCurrentIndexAcquire(state->self));
        /* Its ballots name rounds it answered as a table object; a seat
         * zeroes them, as kraftNodeForceVerify zeroes a voter it admits.
         * No round is open at any table seat (the seating frame stepped
         * the state down first), so the zero is the admission edge's, as
         * kraftNodeForceVerify's is, and no reader rests on the role
         * gate. */
        kraftNodeBallotStore(node, /*preVote=*/true, 0);
        kraftNodeBallotStore(node, /*preVote=*/false, 0);
        return node;
    }
    kraftClient *client = kraftClientNew(state, NULL);
    if (!client) {
        return NULL;
    }
    node = kraftNodeNew(client);
    if (!node) {
        zfree(client);
        return NULL;
    }
    *source = CONFIG_SEAT_FRESH;
    /* Nothing reads a peer object's cluster id; self's is stamped. */
    node->clusterId = state->self ? state->self->clusterId : 0;
    node->nodeId = id;
    node->runId = id;
    node->isOurself = false;
    node->status = KRAFT_NODE_VERIFIED;
    node->consensus.leaderData.nextIndex =
        kraftNodeCurrentIndexAcquire(state->self) + 1;
    configClientAddressFrom_(client, rec);
    return node;
}

/* THE SEAT PASS: each record seated into NEW under its role. */
static bool configSeatVisit_(void *ud, const kraftMemberRecord *rec) {
    configSeatWalk_ *walk = (configSeatWalk_ *)ud;
    kraftState *state = walk->state;
    configSeatSource_ source = CONFIG_SEAT_FROM_STATE;
    kraftNode *node =
        configSeatObjectFor_(state, configRecordId_(state, rec), rec, &source);
    if (node && kraftNodeSeatRecord(_NODES_NEW(state), node, rec)) {
        return true;
    }
    if (node && source == CONFIG_SEAT_FROM_TABLE &&
        !kraftStateKnownPeerAdopt(state, node)) {
        /* In no run at this call: never refused by the retire door. */
        (void)kraftStateDeferNodeFree(state, node);
    } else if (node && source == CONFIG_SEAT_FRESH) {
        /* Reachable from nothing: no run, no table. */
        kraftNodeFree(state, node);
    }
    walk->whole = false;
    walk->refusal = "a member's seat could not be allocated";
    return false;
}

/* Every member of `run` leaves it; one that is neither self nor held by
 * `keep` goes to the known-peers table (a duplicate id there is
 * released), so a later entry naming it seats the same object.  Section
 * held. */
static void configRunRelease_(kraftState *state, vecPtr *run, vecPtr *keep) {
    void *raw = NULL;
    while (run && vecPtrPop(run, &raw) == VEC_OK) {
        kraftNode *node = (kraftNode *)raw;
        if (!node || node == state->self ||
            (keep && vecPtrContains(keep, node))) {
            continue;
        }
        if (!kraftStateKnownPeerAdopt(state, node)) {
            /* Unseated above: in no run, never refused. */
            (void)kraftStateDeferNodeFree(state, node);
        }
    }
}

/* SEAT THE WHOLE ENTRY INTO NODES_NEW, or seat nothing.  Called inside
 * the caller's membership section with NODES_NEW empty (a START never
 * opens over another window; a whole fold refuses one first).  Parses
 * the payload whole, then names every record through
 * `config.nodeIdForEndpoint`, mutating nothing; only then seats.  True
 * when every member is seated.  False — the entry is refused by name on
 * `[KRAFT-INTEGRITY]` and counted on kraftConfigPayloadRefusedTotal —
 * when the payload is not whole records, the derivation is unbound, a
 * record derives no id, or a seat could not be allocated; NODES_NEW is
 * then empty, so no partial configuration is ever published.
 *
 * THE NODE-READER GATE: the seat resolves and writes node objects, so
 * it holds the gate as an embedder's seat always did. */
static bool configSeatEntry_(kraftState *state, const kraftRpcUniqueIndex idx,
                             const uint8_t *entry, const uint32_t entryLen) {
    KRAFT_NODE_READERS_HOLD(state);
    configSeatWalk_ walk = {.state = state, .whole = true, .refusal = NULL};
    if (!entry || entryLen == 0 ||
        !kraftConfigPayloadParse(entry, entryLen, NULL, NULL, NULL, NULL,
                                 NULL)) {
        walk.whole = false;
        walk.refusal = "the payload is not whole member records";
    } else if (!state->config.nodeIdForEndpoint) {
        walk.whole = false;
        walk.refusal = "no identity derivation is bound";
    } else {
        (void)kraftConfigPayloadParse(entry, entryLen, NULL, NULL, NULL,
                                      configNameVisit_, &walk);
        if (walk.whole) {
            (void)kraftConfigPayloadParse(entry, entryLen, NULL, NULL, NULL,
                                          configSeatVisit_, &walk);
            if (!walk.whole) {
                configRunRelease_(state, NODES_NEW_NODES(state),
                                  NODES_OLD_NODES(state));
            }
        }
    }
    if (!walk.whole) {
        atomic_fetch_add_explicit(&g_config_payload_refused_total, 1,
                                  memory_order_relaxed);
        kraftLogLine("[KRAFT-INTEGRITY] configuration entry at index %" PRIu64
                     " (payload %" PRIu32 " bytes) REFUSED: %s; NO member "
                     "seated from it, and it decides nothing on this node; "
                     "kraft_config_payload_refused_total\n",
                     (uint64_t)idx, entryLen, walk.refusal);
    }
    return walk.whole;
}

/* THE TRANSPORT'S TURN, after the section closed: the embedder's hook
 * once per record of an entry already seated whole.  It cannot change
 * the configuration; a member it cannot reach stays a member. */
static bool configConnectVisit_(void *ud, const kraftMemberRecord *rec) {
    kraftState *state = (kraftState *)ud;
    state->internals.network.connectOutbound(state, rec);
    return true;
}

static void configConnectEntry_(kraftState *state, const uint8_t *entry,
                                const uint32_t entryLen) {
    if (!state->internals.network.connectOutbound) {
        return;
    }
    (void)kraftConfigPayloadParse(entry, entryLen, NULL, NULL, NULL,
                                  configConnectVisit_, state);
}

bool kraftRpcJointConsensusBegin(kraftState *state, uint8_t *entry,
                                 uint32_t entryLen) {
    D("Starting JOINT CONSENSUS...");
    kraftMembershipMutateBegin(state);
    const bool whole = configSeatEntry_(state, 0, entry, entryLen);
    kraftMembershipMutateEnd(state);
    if (whole) {
        configConnectEntry_(state, entry, entryLen);
    }
    return whole;
}

/* "When the new configuration has been committed under the rules of C{new},
 * the old configuration is irrelevant and servers not in the new configuration
 * can be shut down." */
bool kraftRpcJointConsensusFinalize(kraftState *state) {
    D("Ending JOINT CONSENSUS...");

    /* THE WHOLE OF THIS FUNCTION IS ONE MEMBERSHIP CRITICAL SECTION,
     * and it is exactly the half that may be: finalize's own docblock
     * below calls its body "pure in-memory field motion", and the
     * IRREVOCABLE half (the departing members' catch-up and GOAWAY,
     * notify_self_removed, the step-down, the timer stops, the deferred
     * transfer cancel) runs in configUndoRunEndDepartures AFTER the
     * outermost section this joins has closed, as the leaf rule
     * requires.  For a journaled END that outermost section is the
     * open-phase taker's (configUndoTakeOpenEndPhase_), whose take of the
     * END's record follows this swap in the same publication; this
     * function's own Begin and End then nest in it and publish nothing
     * of their own.
     *
     * WHAT THE SECTION CLOSES.  The vecPtrClear(OLD) and the two PLAIN
     * pointer stores that swap `nodesOld.nodes` / `nodesNew.nodes` are
     * a non-atomic FIELD replacement, and a concurrent push into
     * NODES_NEW (a fold's seat) would land either in the vec this swap
     * relabels as the baseline — a member no committed entry placed
     * there — or in the vec the clear above emptied, wedging the round
     * on finalize's own empty-NEW refusal.  Neither is reachable once
     * both sides are in this section.
     *
     * The structural empty-NEW test is INSIDE it for the same reason:
     * read outside, it is the check half of a check-then-act whose act
     * is an irreversible swap. */
    kraftMembershipMutateBegin(state);

    /* STRUCTURAL SAFETY: finalize swaps NODES_NEW into NODES_OLD as the
     * new baseline configuration.  Outside a joint window NODES_NEW is
     * empty, so a finalize reached with empty NODES_NEW would ERASE the
     * entire voter set — a catastrophic membership wipe.  Both callers
     * gate on an open END phase before calling here (the open-phase
     * taker's section, and the END arm's transition for an END already
     * committed at its fold; the END arm's stopped test refuses the
     * empty case before the phase is ever entered, and the retire door
     * refuses to take an open round's last voter), but a structural
     * refusal makes the wipe impossible regardless of any caller-guard
     * regression.  A legitimate finalize ALWAYS has a populated
     * NODES_NEW (its START's fold seated it whole, self included), so
     * this refuses only the pathological empty case — never a real
     * OLD+NEW -> NEW transition. */
    if (vecPtrCount(NODES_NEW_NODES(state)) == 0) {
        JC_LOG("finalize REFUSED: NODES_NEW empty — would erase voter "
               "set; treating as no-op (jointStart=%" PRIu64
               " jointEnd=%" PRIu64 ")",
               (uint64_t)state->jointConsensusStartIndex,
               (uint64_t)state->jointConsensusEndIndex);
        kraftMembershipMutateEnd(state);
        return false;
    }

    /* THE IRREVOCABLE HALF IS NOT DONE HERE.  notify_self_removed (a
     * one-shot embedder notification that resolves ledger records and
     * releases progress waiters with a GONE verdict), the removed
     * leader's step-down, the timer stops, and the announce + GOAWAY to
     * every node in C_old absent from C_new are effects that cannot be
     * undone locally.  They are the second half of the END's COMMIT
     * transition (configUndoRunEndDepartures), run by each of this
     * function's two callers right after the section of this swap
     * closes, and only when this returned true, so the swap and those
     * effects are one step at the END's commit or completion, for every
     * role.  What remains here is pure in-memory field motion, which is
     * exactly what the END's undo can invert.
     *
     * Reset OLD so it can be used as empty. */
    configRolesBecomeBaseline_(state);
    vecPtrClear(NODES_OLD_NODES(state));

    /* Now swap NEW and OLD so the NEW set of nodes becomes baseline config. */
    vecPtr *tmp = NODES_OLD_NODES(state);
    NODES_OLD_NODES(state) = NODES_NEW_NODES(state);
    NODES_NEW_NODES(state) = tmp;

    /* SELF'S ELIGIBILITY follows at this section's exit (the learner
     * rule): a voter of the new baseline reads eligible, a learner of it
     * or a member it dropped reads ineligible.  The boot fold drives
     * this same transition for every END, and a truncation that takes
     * the END back re-derives the flag from the runs its undo
     * restores. */

    /* THE EPOCH DOES NOT MOVE HERE.  Finalize applies no new
     * entry: it is the COMMIT of the END the epoch already names (the
     * END's append arm stamped it).  Moving it here would make a node
     * that has committed the END and a node that has only appended it
     * declare DIFFERENT epochs for the SAME configuration — and by the
     * three-phase contract those two nodes' quorum views are the same
     * set C_new, so they must compare, and comparing requires an equal
     * epoch. */

    /* We are done with this joint consensus. */
    state->jointConsensusStartIndex = 0;
    state->jointConsensusEndIndex = 0;
    state->jointConsensusEndRoundStart = 0;
    /* THE PUBLICATION, at the outermost section's End (this one, or the
     * open-phase taker's that it nests in).  The new baseline and the
     * cleared phase go out as ONE view, so no walker can pair this
     * configuration with the phase that named the previous one. */
    kraftMembershipMutateEnd(state);
    return true;
}

/* Rebuild in-memory joint-consensus membership from the persisted log
 * (see the contract in rpc.h).  Walk every entry from just past the
 * snapshot boundary to the max log index and re-run the config
 * transition for each JOINT_CONSENSUS_{START,END} and each whole
 * configuration (CONFIG_GENESIS, CONFIG_FORCED) — the SAME semantics
 * the append-time path uses, so a complete committed pair finalizes and
 * a log ending mid-round comes up inside the joint window for the leader
 * to re-drive.  The walk's RANGE is independent of lastApplied and the
 * restart replay watermark: membership is in-memory only, so an
 * already-applied config entry (below the applied frontier, never
 * re-walked by the data-replay drain) must still be reconstructed here.
 * Its UNDO DISPOSITION is not: an entry at or below the seeded commit
 * folds as committed (configUndoRecord releases its START and makes its
 * END due), so the boot runs it after both seeds (kraftStateBoot).
 * A FAILED read (the max, a row, a fold's probe) or a configuration copy
 * that cannot be allocated stops the fold and answers its code: no node
 * boots with a configuration folded past a row it could not read. */
kvidxError kraftReconstructMembershipReadFromLog(kraftState *state) {
    if (!state) {
        return KVIDX_OK;
    }

    uint64_t maxIdx = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    pthread_mutex_unlock(&state->logReadLock);
    if (kvidxReadFailed(maxRead)) {
        kraftLogLine("[KRAFT-INTEGRITY] membership reconstruct REFUSED: the "
                     "log's max read failed (%s)\n",
                     kvidxErrorString(maxRead));
        return maxRead;
    }
    if (maxRead == KVIDX_ERROR_NOT_FOUND || maxIdx == 0) {
        /* Empty log (fresh singleton / genesis with no config churn):
         * nothing to reconstruct. */
        return KVIDX_OK;
    }

    /* Entries at or before lastIncludedIndex are covered by the bound, so
     * the fold starts strictly after it, over the configuration the
     * restore already folded from the durable record (a fold may start
     * from a recorded value — the same rule as the refold after a
     * truncation, from the other end).  A CUT_SEATED state folds
     * (bound, max] on top of the bound's configuration; a SEAT's body is
     * empty, returned above; a state with no bound folds from index 1.
     * A SEAT record beside a body holding index 1 was never seated (the
     * log wins), so its bound is 0 and the whole history is re-run. */
    const uint64_t start = state->snapshot.lastIncludedIndex + 1;

    JC_LOG("RECONSTRUCT membership from log: start=%" PRIu64 " max=%" PRIu64,
           (uint64_t)start, (uint64_t)maxIdx);

    for (uint64_t i = start; i <= maxIdx; i++) {
        uint64_t term = 0;
        uint64_t cmd = 0;
        const uint8_t *data = NULL;
        size_t len = 0;
        /* logReadLock + copy-out: the config payload is consumed by the
         * membership transition below AFTER release (the critical
         * section stays kvidx call + memcpy only).  BOTH cmds carry one
         * — the START its node list, the END its round key — so neither
         * may be folded without its bytes: an END replayed with no
         * payload cannot name the round it closes and reads as
         * malformed. */
        uint8_t cfgStack[KRAFT_APPLY_ENTRY_COPY_STACK];
        uint8_t *cfgCopy = NULL;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError row =
            kvidxRead(KRAFT_ENTRIES(state), i, &term, &cmd, &data, &len);
        const bool got = row == KVIDX_OK;
        if (got && data && len > 0 &&
            (cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START ||
             cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END ||
             cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
             cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED)) {
            cfgCopy = (len <= sizeof(cfgStack)) ? cfgStack : zmalloc(len);
            if (cfgCopy) {
                memcpy(cfgCopy, data, len);
            }
        }
        pthread_mutex_unlock(&state->logReadLock);
        if (kvidxReadFailed(row)) {
            kraftLogLine("[KRAFT-INTEGRITY] membership reconstruct REFUSED at "
                         "index %" PRIu64 ": the row's read failed (%s)\n",
                         (uint64_t)i, kvidxErrorString(row));
            return row;
        }
        if (!got) {
            /* A MISS INSIDE (bound, max].  On a raft state the boot's chain
             * fold walked this range and refused any hole before this fold
             * runs, so a miss cannot reach here at boot.  A standalone
             * state's chain unfolds without a walk, and its log holds no
             * legitimate hole: its writer appends at tail + 1, and it cuts
             * no prefix (a cut records its bound first, and a
             * standalone state has no bound home, kraftStateTruncateBefore
             * step 5).  So its miss is a log this state did not write
             * whole — a raft directory's cut log booted standalone — and
             * the fold refuses it rather than seat a configuration past a
             * row it never read. */
            if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
                kraftLogLine("[KRAFT-INTEGRITY] membership reconstruct "
                             "REFUSED at index %" PRIu64 ": a standalone "
                             "log holds no entry there (start %" PRIu64
                             ", max %" PRIu64 ")\n",
                             (uint64_t)i, (uint64_t)start, (uint64_t)maxIdx);
                return row;
            }
            continue;
        }
        const bool configRow = cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START ||
                               cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END ||
                               cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
                               cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED;
        if (configRow && len > 0 && !cfgCopy) {
            /* A configuration row whose bytes cannot be copied out is not
             * folded past: the boot refuses rather than skip it. */
            kraftLogLine("[KRAFT-INTEGRITY] membership reconstruct REFUSED at "
                         "index %" PRIu64 ": the configuration copy could "
                         "not be allocated\n",
                         (uint64_t)i);
            return KVIDX_ERROR_NOMEM;
        }
        kvidxError folded = KVIDX_OK;
        if (configRow) {
            /* The epoch this fold records is the LOG ROW'S OWN term,
             * read out of kvidxRead above — the same number the entry
             * carried when it was replicated, so a rebooted node comes
             * up declaring the identical epoch it declared before the
             * restart and the identical one its peers declare. */
            folded = kraftRpcJointConsensusFold(state, i, (kraftTerm)term,
                                                (kraftStorageCmd)cmd, cfgCopy,
                                                (uint32_t)len);
        }
        if (cfgCopy && cfgCopy != cfgStack) {
            zfree(cfgCopy);
        }
        if (folded != KVIDX_OK) {
            kraftLogLine("[KRAFT-INTEGRITY] membership reconstruct REFUSED at "
                         "index %" PRIu64 ": the fold's read failed (%s)\n",
                         (uint64_t)i, kvidxErrorString(folded));
            return folded;
        }
    }

    /* CLOSE THE FOLD.  The live path holds an appended END in its phase
     * until the entry commits, because the swap is what stops the leader
     * addressing the members the round removes.  A boot has no fan-out
     * in flight and no member to keep reachable: the durable log IS this
     * node's configuration (Ongaro §4.1), so the fold must terminate
     * with the swap applied — otherwise every consumer that reads
     * NODES_OLD directly (self voter-eligibility) would come up
     * describing C_old for a round the log already closed.  The END's
     * record is released with the transition: a conflicting AppendEntries
     * that later removes that entry finds a record-less END row and
     * re-folds the log that remains. */
    configUndoCompleteOpenEndPhase(state);
    return KVIDX_OK;
}

/* Order two members by host bytes, then by port. */
static int genesisMemberCompare_(const kraftMemberRecord *a,
                                 const kraftMemberRecord *b) {
    const int hosts = strncmp(a->ip.ip, b->ip.ip, sizeof(a->ip.ip));
    if (hosts != 0) {
        return hosts;
    }
    return (a->ip.port > b->ip.port) - (a->ip.port < b->ip.port);
}

flex *kraftGenesisPayloadBuild(kraftClusterId clusterId,
                               const kraftMemberRecord *members, size_t count) {
    if (!members || count == 0) {
        return NULL;
    }
    /* An index permutation sorted by insertion: founder lists are short,
     * and the caller's array is left as it was given. */
    size_t *order = zcalloc(count, sizeof(*order));
    if (!order) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        size_t at = i;
        while (at > 0 && genesisMemberCompare_(&members[order[at - 1]],
                                               &members[i]) > 0) {
            order[at] = order[at - 1];
            at--;
        }
        order[at] = i;
    }
    flex *f = flexNew();
    if (!f) {
        zfree(order);
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        configRecordEncode_(&f, &members[order[i]]);
    }
    flexPushUnsigned(&f, (uint64_t)clusterId, FLEX_ENDPOINT_TAIL);
    zfree(order);
    return f;
}

/* The genesis validator's reading: the voters the payload names, and
 * whether every record is nameable by this state's derivation. */
typedef struct genesisReading_ {
    const kraftState *state;
    size_t voters;
    bool unnameable;
} genesisReading_;

static bool genesisReadRecord_(void *ud, const kraftMemberRecord *rec) {
    genesisReading_ *r = (genesisReading_ *)ud;
    if (rec->role == KRAFT_MEMBER_VOTER) {
        r->voters++;
    }
    if (configRecordId_(r->state, rec) == 0) {
        r->unnameable = true;
        return false;
    }
    return true;
}

/* A genesis payload is one or more member records followed by exactly
 * one unsigned element (the cluster id), naming at least one voter, and
 * every record NAMEABLE by this state's identity derivation: the fold
 * refuses an entry it cannot name whole, so the producer refuses it
 * first and never writes a first entry that would decide nothing. */
static bool genesisPayloadWellFormed_(const kraftState *state,
                                      const uint8_t *payload, size_t len) {
    if (!state->config.nodeIdForEndpoint) {
        return false;
    }
    bool hasTrailer = false;
    genesisReading_ reading = {.state = state};
    if (!kraftConfigPayloadParse(payload, len, NULL, &hasTrailer, NULL,
                                 genesisReadRecord_, &reading)) {
        return false;
    }
    return hasTrailer && reading.voters > 0 && !reading.unnameable;
}

kraftGenesisOutcome kraftStateBootstrapGenesis(kraftState *state,
                                               const uint8_t *payload,
                                               size_t len) {
    if (!state || !state->self ||
        !genesisPayloadWellFormed_(state, payload, len)) {
        return KRAFT_GENESIS_FAILED;
    }

    /* The emptiness test, the write and the tail move are one step of
     * the boot, before the state is handed to its owner. */
    uint64_t maxIndex = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIndex);
    pthread_mutex_unlock(&state->logReadLock);
    if (kvidxReadFailed(maxRead)) {
        /* Whether the log is empty is unknown: no genesis is written over
         * a body never read, and the boot refuses by name. */
        kraftLogLine("[KRAFT-INTEGRITY] genesis REFUSED: the log's max read "
                     "failed (%s) — GENESIS_FAILED, nothing written\n",
                     kvidxErrorString(maxRead));
        return KRAFT_GENESIS_FAILED;
    }
    const bool holdsEntry = maxRead == KVIDX_OK && maxIndex > 0;
    if (holdsEntry || state->snapshot.lastIncludedIndex > 0) {
        return KRAFT_GENESIS_ALREADY_PRESENT;
    }
    /* THROUGH THE ONE DOOR, like every consensus-log write: at boot no
     * holder can stand on the log, so the Begin cannot meet one — and if
     * it is refused anyway, nothing was written and the boot refuses by
     * name (GENESIS_FAILED) rather than founding on a row it does not
     * own. */
    if (!kraftLogAppendDurable(state, 1, 0, KRAFT_STORAGE_CMD_CONFIG_GENESIS,
                               payload, (uint64_t)len, NULL)) {
        return KRAFT_GENESIS_FAILED;
    }
    /* The row is committed, so the tail restated here names a durable
     * row; the first leader then mints index 2. */
    kraftStateSetLogTail(state, 1, 0);

    const kvidxError folded = kraftRpcJointConsensusFold(
        state, 1, 0, KRAFT_STORAGE_CMD_CONFIG_GENESIS, (uint8_t *)payload,
        (uint32_t)len);
    if (folded != KVIDX_OK) {
        kraftLogLine("[KRAFT-INTEGRITY] genesis written but NOT folded: the "
                     "fold's read failed (%s) — GENESIS_FAILED\n",
                     kvidxErrorString(folded));
        return KRAFT_GENESIS_FAILED;
    }
    return KRAFT_GENESIS_WRITTEN;
}

/* ════════════════════════════════════════════════════════════════════
 * THE FORCED CONFIGURATION ENTRY (contract at the declaration in rpc.h)
 * ==================================================================== */

/* The identity a payload record names: the state's derivation over its
 * endpoint, 0 when the state declares none.  An id of 0 names no member,
 * and the forced electorate is counted by identity, so a voter that
 * derives 0 could never be counted. */
typedef kraftNodeId (*forcedIdOf_)(const char *, size_t, int);

static kraftNodeId forcedRecordId_(const forcedIdOf_ idOf,
                                   const kraftMemberRecord *rec) {
    if (!idOf) {
        return 0;
    }
    return idOf(rec->ip.ip, strnlen(rec->ip.ip, sizeof(rec->ip.ip)),
                rec->ip.port);
}

/* The forced payload's reading: how many voters it names, whether every
 * member (voter or learner) is identifiable — the fold refuses an entry
 * it cannot name whole — whether it names this state's own member as a
 * voter (and never as a learner, so a payload naming self twice with two
 * roles is not read as electing it), and — on the collecting pass, when
 * `voterIds` is set — the voters' ids. */
typedef struct forcedPayloadReading_ {
    forcedIdOf_ idOf;
    kraftNodeId selfId;
    size_t voters;
    bool selfVoter;
    bool selfLearner;
    bool memberUnidentified;
    kraftNodeId *voterIds;
    size_t voterIdsCap;
    size_t voterIdsAt;
} forcedPayloadReading_;

static bool forcedPayloadRead_(void *ud, const kraftMemberRecord *rec) {
    forcedPayloadReading_ *r = (forcedPayloadReading_ *)ud;
    const kraftNodeId id = forcedRecordId_(r->idOf, rec);
    if (id == 0) {
        r->memberUnidentified = true;
    }
    if (rec->role == KRAFT_MEMBER_VOTER) {
        r->voters++;
        if (id != 0 && r->voterIds && r->voterIdsAt < r->voterIdsCap) {
            r->voterIds[r->voterIdsAt++] = id;
        }
    }
    if (id != 0 && id == r->selfId) {
        if (rec->role == KRAFT_MEMBER_VOTER) {
            r->selfVoter = true;
        } else {
            r->selfLearner = true;
        }
    }
    return true;
}

/* Does a payload name `id` (any role)? */
typedef struct forcedIdFind_ {
    forcedIdOf_ idOf;
    kraftNodeId id;
    bool found;
} forcedIdFind_;

static bool forcedIdFindVisit_(void *ud, const kraftMemberRecord *rec) {
    forcedIdFind_ *f = (forcedIdFind_ *)ud;
    if (forcedRecordId_(f->idOf, rec) == f->id) {
        f->found = true;
        return false;
    }
    return true;
}

/* Keep each record of the ARMED payload whose member the NEXT payload
 * also names. */
typedef struct forcedIntersect_ {
    forcedIdOf_ idOf;
    const uint8_t *next;
    size_t nextLen;
    kraftMemberRecord *kept;
    size_t keptCap;
    size_t keptAt;
} forcedIntersect_;

static bool forcedKeepShared_(void *ud, const kraftMemberRecord *rec) {
    forcedIntersect_ *x = (forcedIntersect_ *)ud;
    const kraftNodeId id = forcedRecordId_(x->idOf, rec);
    if (id == 0 || x->keptAt >= x->keptCap) {
        return true;
    }
    forcedIdFind_ f = {.idOf = x->idOf, .id = id};
    (void)kraftConfigPayloadParse(x->next, x->nextLen, NULL, NULL, NULL,
                                  forcedIdFindVisit_, &f);
    if (f.found) {
        x->kept[x->keptAt++] = *rec;
    }
    return true;
}

/* THE COMPOSED ELECTORATE: the records of the armed payload whose member
 * the next payload also names, by identity, in the armed payload's order
 * and roles — so stacked evictions compose to the members neither left
 * out.  NULL with `*outEmpty` when the two share no member; NULL without
 * it on an allocation failure. */
static flex *forcedIntersectPayloads_(const forcedIdOf_ idOf,
                                      const uint8_t *armed, size_t armedLen,
                                      const uint8_t *next, size_t nextLen,
                                      bool *outEmpty) {
    *outEmpty = false;
    size_t members = 0;
    if (!kraftConfigPayloadParse(armed, armedLen, &members, NULL, NULL, NULL,
                                 NULL) ||
        members == 0) {
        *outEmpty = true;
        return NULL;
    }
    forcedIntersect_ x = {.idOf = idOf, .next = next, .nextLen = nextLen};
    x.kept = zcalloc(members, sizeof(*x.kept));
    if (!x.kept) {
        return NULL;
    }
    x.keptCap = members;
    (void)kraftConfigPayloadParse(armed, armedLen, NULL, NULL, NULL,
                                  forcedKeepShared_, &x);
    flex *composed = NULL;
    if (x.keptAt == 0) {
        *outEmpty = true;
    } else {
        composed = kraftConfigPayloadBuild(x.kept, x.keptAt);
    }
    zfree(x.kept);
    return composed;
}

/* The intent's two buffers released and every field zeroed. */
static void forcedIntentClear_(kraftState *state) {
    zfree(KRAFT_VOTE(state).forcedIntent.payload);
    zfree(KRAFT_VOTE(state).forcedIntent.voterIds);
    memset(&KRAFT_VOTE(state).forcedIntent, 0,
           sizeof(KRAFT_VOTE(state).forcedIntent));
}

/* THE OUTCOME, written by the owner under `logReadLock` so an off-owner
 * reader sees one record (kraft.h, kraftVote.forcedOutcome). */
static void forcedOutcomePublish_(kraftState *state,
                                  const kraftForcedStanding standing,
                                  const kraftTerm armedTerm,
                                  const kraftRpcUniqueIndex index,
                                  const kraftTerm term) {
    pthread_mutex_lock(&state->logReadLock);
    KRAFT_VOTE(state).forcedOutcome.standing = (uint8_t)standing;
    KRAFT_VOTE(state).forcedOutcome.armedTerm = armedTerm;
    KRAFT_VOTE(state).forcedOutcome.index = index;
    KRAFT_VOTE(state).forcedOutcome.term = term;
    pthread_mutex_unlock(&state->logReadLock);
}

kraftForcedStanding kraftStateForcedOutcomeRead(kraftState *state,
                                                kraftTerm *outArmedTerm,
                                                kraftRpcUniqueIndex *outIndex,
                                                kraftTerm *outTerm) {
    kraftForcedStanding standing = KRAFT_FORCED_STANDING_NONE;
    kraftTerm armedTerm = 0;
    kraftRpcUniqueIndex index = 0;
    kraftTerm term = 0;
    if (state) {
        pthread_mutex_lock(&state->logReadLock);
        standing =
            (kraftForcedStanding)KRAFT_VOTE(state).forcedOutcome.standing;
        armedTerm = KRAFT_VOTE(state).forcedOutcome.armedTerm;
        index = KRAFT_VOTE(state).forcedOutcome.index;
        term = KRAFT_VOTE(state).forcedOutcome.term;
        pthread_mutex_unlock(&state->logReadLock);
    }
    if (outArmedTerm) {
        *outArmedTerm = armedTerm;
    }
    if (outIndex) {
        *outIndex = index;
    }
    if (outTerm) {
        *outTerm = term;
    }
    return standing;
}

bool kraftForcedIntentNamesVoter(const kraftState *state, kraftNodeId id) {
    if (!state || id == 0 || !KRAFT_VOTE(state).forcedIntent.armed) {
        return false;
    }
    const uint32_t n = KRAFT_VOTE(state).forcedIntent.voterCount;
    for (uint32_t i = 0; i < n; i++) {
        if (KRAFT_VOTE(state).forcedIntent.voterIds[i] == id) {
            return true;
        }
    }
    return false;
}

/* THE WINNER'S FIRST APPEND (rpc.h).  Called by the promotion after the
 * role flip and the seat, before any per-peer seeding, the no-op gate,
 * the leader-change notify or the authority beat: so the entry is the
 * first of the stint, the seeding reads C_new's sets, and the §5.4.2
 * gate sees a log that already ends at the won term. */
kraftForcedPromotion kraftForcedIntentAppendAtPromotion(kraftState *state) {
    if (!state || !state->self || !KRAFT_VOTE(state).forcedIntent.armed) {
        return KRAFT_FORCED_PROMOTION_NOT_ARMED;
    }
    const kraftTerm armedTerm = KRAFT_VOTE(state).forcedIntent.armedTerm;
    const uint32_t voters = KRAFT_VOTE(state).forcedIntent.voterCount;
    /* The leadership term, the one every append of this stint stamps. */
    const kraftTerm term = state->self->consensus.leaderTerm;
    kraftRpcUniqueIndex tail = 0;
    kraftTerm tailTerm = 0;
    const kvidxError tailRead =
        kraftStateReadLastLogEntry(state, &tail, &tailTerm);
    if (tailRead != KVIDX_OK) {
        /* THE TAIL WAS NOT READ, so the forced index is unknown: refused
         * WITHOUT EFFECT — nothing written, the intent left armed, no
         * outcome published — and the caller stands down; the intent's
         * own backoff re-drives the round. */
        kraftLogLine("[KRAFT] FORCED configuration NOT written: group=%" PRIu64
                     " node=%" PRIu64 " the log's tail could not be read (%s); "
                     "nothing written, the intent stands, standing down\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, kvidxErrorString(tailRead));
        return KRAFT_FORCED_PROMOTION_FAILED;
    }
    (void)
        tailTerm; /* the forced entry's term is the won term, not the tail's */
    const kraftRpcUniqueIndex forcedIdx = tail + 1;
    /* THE ROW (rpc.h, THE FORCED ROW): the forced configuration, then the
     * LEFT-OUT set — every member of this state's baseline other than
     * self that the configuration does not name, with its seated address
     * and port — read in ONE membership section.  The baseline has not
     * moved since the intent was armed: while armed only another
     * leader's frame appends to this log, and accepting one supersedes
     * the intent; a round open in either phase leaves OLD at C_old until
     * a commit swaps it, so a member only C_new names is never left out.
     * The entry therefore states the operator's targets, and every log
     * that holds it reads the same set whatever baseline it folded from.
     * The built row is read back whole before the door sees it. */
    const uint8_t *const configuration = KRAFT_VOTE(state).forcedIntent.payload;
    const size_t configurationLen =
        (size_t)KRAFT_VOTE(state).forcedIntent.payloadLen;
    const forcedIdOf_ idOf = state->config.nodeIdForEndpoint;
    kraftForcedLeftOut *leftOut = NULL;
    size_t leftOutCount = 0;
    bool leftOutRead = true;
    kraftMembershipReadBegin(state);
    vecPtr *const baseline = NODES_OLD_NODES(state);
    const uint32_t baselineCount = baseline ? vecPtrCount(baseline) : 0u;
    if (baselineCount > 0) {
        leftOut = zcalloc(baselineCount, sizeof(*leftOut));
        leftOutRead = leftOut != NULL;
    }
    for (uint32_t i = 0; leftOutRead && i < baselineCount; i++) {
        void *raw = NULL;
        if (vecPtrGet(baseline, i, &raw) != VEC_OK || !raw) {
            continue;
        }
        const kraftNode *const member = (const kraftNode *)raw;
        if (member == state->self || member->nodeId == 0) {
            continue;
        }
        forcedIdFind_ named = {.idOf = idOf, .id = member->nodeId};
        (void)kraftConfigPayloadParse(configuration, configurationLen, NULL,
                                      NULL, NULL, forcedIdFindVisit_, &named);
        if (named.found) {
            continue;
        }
        kraftForcedLeftOut *const out = &leftOut[leftOutCount++];
        out->nodeId = (uint64_t)member->nodeId;
        if (member->client) {
            const size_t len =
                strnlen(member->client->ip.ip, sizeof(out->address) - 1);
            memcpy(out->address, member->client->ip.ip, len);
            out->address[len] = '\0';
            out->port = (uint16_t)member->client->ip.port;
        }
    }
    kraftMembershipReadEnd(state);
    flex *row = leftOutRead
                    ? kraftForcedRowBuild(configuration, configurationLen,
                                          leftOut, leftOutCount)
                    : NULL;
    zfree(leftOut);
    const size_t rowLen = row ? flexBytes(row) : 0;
    if (!row || rowLen > UINT32_MAX ||
        !kraftForcedRowRead((const uint8_t *)row, rowLen, NULL, NULL, NULL,
                            NULL, NULL)) {
        /* THE ROW WAS NOT BUILT (or does not read back): refused WITHOUT
         * EFFECT, as an unread tail is — nothing written, the intent left
         * armed, no outcome published; the caller stands down and the
         * intent's own backoff re-drives the round. */
        if (row) {
            flexFree(row);
        }
        kraftLogLine(
            "[KRAFT] FORCED configuration NOT written: group=%" PRIu64
            " node=%" PRIu64 " the forced row (the configuration and its "
            "%zu left-out members) could not be built; nothing written, "
            "the intent stands, standing down\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            leftOutCount);
        return KRAFT_FORCED_PROMOTION_FAILED;
    }
    /* THROUGH THE ONE DOOR (kraftLogAppendDurable): the log's EXCLUSIVE
     * bracket, opened by this owner.  A bracket another thread holds on
     * this log REFUSES the write — it never joins that transaction (whose
     * owner's rollback would take a forced row back after it was counted)
     * and never waits for it (this owner runs every frame and timer of
     * the groups it owns).  So `appended` means COMMITTED by this owner's
     * own transaction, and the tail restated below names a durable row. */
    kraftSubmitRefusal why = KRAFT_SUBMIT_REFUSAL_NONE;
    const bool appended = kraftLogAppendDurable(state, forcedIdx, term,
                                                KRAFT_STORAGE_CMD_CONFIG_FORCED,
                                                row, rowLen, &why);
    if (!appended) {
        flexFree(row);
        forcedIntentClear_(state);
        forcedOutcomePublish_(state, KRAFT_FORCED_STANDING_FAILED, armedTerm, 0,
                              0);
        kraftLogLine(
            "[KRAFT] FORCED configuration FAILED: group=%" PRIu64
            " node=%" PRIu64 " the append at index %" PRIu64 " term %" PRIu64
            " was refused by the log (%s); the won term stays burnt, "
            "nothing written, standing down\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            (uint64_t)forcedIdx, (uint64_t)term, kraftSubmitRefusalName(why));
        return KRAFT_FORCED_PROMOTION_FAILED;
    }
    kraftStateSetLogTail(state, forcedIdx, term);
    kraftLogLine(
        "[KRAFT] FORCED configuration written: group=%" PRIu64 " node=%" PRIu64
        " index=%" PRIu64 " term=%" PRIu64 " voters=%" PRIu32 " left_out=%zu\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)forcedIdx, (uint64_t)term, voters, leftOutCount);
    /* THE FOLD, at append as every configuration entry's: an open round
     * in either phase unwound first, then the named members replace the
     * baseline and the epoch moves to (term, forcedIdx).  Through the one
     * dispatch every append reaches. */
    const kvidxError folded = kraftRpcJointConsensusFold(
        state, forcedIdx, term, KRAFT_STORAGE_CMD_CONFIG_FORCED, (uint8_t *)row,
        (uint32_t)rowLen);
    flexFree(row);
    if (folded != KVIDX_OK) {
        /* A whole fold reads no row (its digest is a vouch, "not stated"
         * on a failure), so this arm is a fold that refused by its code:
         * the promotion is refused and the node stands down.  The row the
         * door committed stands unfolded, so the configuration is owed
         * from it, as from every row no fold took: until the latch's
         * driver folds it, no reader takes this state's view for the
         * log's. */
        kraftStateConfigRefoldOwe(state, forcedIdx, folded);
        forcedIntentClear_(state);
        forcedOutcomePublish_(state, KRAFT_FORCED_STANDING_FAILED, armedTerm,
                              forcedIdx, term);
        kraftLogLine("[KRAFT] FORCED configuration written at index %" PRIu64
                     " but NOT folded (%s); standing down\n",
                     (uint64_t)forcedIdx, kvidxErrorString(folded));
        return KRAFT_FORCED_PROMOTION_FAILED;
    }
    forcedIntentClear_(state);
    forcedOutcomePublish_(state, KRAFT_FORCED_STANDING_WRITTEN, armedTerm,
                          forcedIdx, term);
    /* A SOLE VOTER IS ITS OWN MAJORITY, and no acknowledgement will ever
     * arrive to drive its commit: the same self-commit every sole-voter
     * leader append takes (rpcLeader.c), with the same inline-apply
     * predicate — the entry is of this term, so the guarded verdict
     * commits it.  A larger electorate commits it on its followers'
     * acknowledgements, as any entry. */
    if (kraftQuorumViewSoleVoter(state)) {
        const bool applyInline =
            !(state->internals.apply.inline_unsafe &&
              state->internals.apply.inline_unsafe(
                  state->internals.apply.inline_unsafe_ctx));
        (void)commitIfNecessaryEx(state, forcedIdx, applyInline);
    }
    return KRAFT_FORCED_PROMOTION_WRITTEN;
}

/* ANOTHER LEADER WAS INSTALLED (kraftStateLeaderInstall): a frame from a
 * leader at a term at or above this node's, which is above the term the
 * electorate was armed at — so a leader the forced electorate did not
 * elect, whose log now stands.  Nothing of the force was written. */
void kraftForcedIntentSupersede(kraftState *state) {
    if (!state || !state->self || !KRAFT_VOTE(state).forcedIntent.armed) {
        return;
    }
    const kraftTerm armedTerm = KRAFT_VOTE(state).forcedIntent.armedTerm;
    forcedIntentClear_(state);
    forcedOutcomePublish_(state, KRAFT_FORCED_STANDING_SUPERSEDED, armedTerm, 0,
                          0);
    kraftLogLine("[KRAFT] FORCED electorate SUPERSEDED: group=%" PRIu64
                 " node=%" PRIu64 " armed_term=%" PRIu64 " term=%" PRIu64
                 " — another leader's frame was accepted; nothing of the "
                 "force was written and nothing is removed by it\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId, (uint64_t)armedTerm,
                 (uint64_t)kraftNodeTermRelaxed(state->self));
}

/* A VOTE DENIAL FROM THE FORCED ELECTORATE, read as a REPORT.  A denial
 * on log currency carries the refuser's last entry (kraftRpcReplyError);
 * one that beats this node's own last entry by §5.4.1 says this node is
 * behind a voter of the electorate, so a campaign of its can win only if
 * a majority is no further ahead.  Recorded, and named once per campaign
 * term; it decides nothing. */
void kraftForcedIntentNoteDenied(kraftState *state, const kraftRpc *rpc) {
    if (!state || !state->self || !rpc ||
        !kraftForcedIntentNamesVoter(state, rpc->nodeId)) {
        return;
    }
    kraftRpcUniqueIndex selfIdx = 0;
    kraftTerm selfTerm = 0;
    if (kraftStateReadLastLogEntry(state, &selfIdx, &selfTerm) != KVIDX_OK) {
        /* This node's own last entry did not read: no report is made
         * from a comparison never made. */
        return;
    }
    const bool ahead = !rpcLogPairAtLeast_(
        selfIdx, selfTerm, rpc->previousIndex, rpc->previousTerm);
    if (!ahead) {
        return;
    }
    KRAFT_VOTE(state).forcedIntent.refusedBy = rpc->nodeId;
    KRAFT_VOTE(state).forcedIntent.refusedLastIndex = rpc->previousIndex;
    KRAFT_VOTE(state).forcedIntent.refusedLastTerm = rpc->previousTerm;
    const kraftTerm campaign = kraftNodeTermRelaxed(state->self);
    if (KRAFT_VOTE(state).forcedIntent.refusalReportedTerm == campaign) {
        return;
    }
    KRAFT_VOTE(state).forcedIntent.refusalReportedTerm = campaign;
    kraftLogLine("[KRAFT] FORCED campaign group=%" PRIu64 " term=%" PRIu64
                 ": voter %" PRIu64 " refused — its log is more up-to-date "
                 "than this node's (%" PRIu64 ",%" PRIu64 ") against (%" PRIu64
                 ",%" PRIu64 "); a forced configuration is written only by a "
                 "member at least as current as a majority of it — force from "
                 "such a member; a group that has a leader removes a peer "
                 "only by a round its embedder proposes\n",
                 (uint64_t)(uintptr_t)state->userData, (uint64_t)campaign,
                 (uint64_t)rpc->nodeId, (uint64_t)rpc->previousIndex,
                 (uint64_t)rpc->previousTerm, (uint64_t)selfIdx,
                 (uint64_t)selfTerm);
}

kraftForcedOutcome kraftStateForceConfiguration(kraftState *state,
                                                const uint8_t *payload,
                                                size_t len) {
    if (!state || !state->self) {
        return KRAFT_FORCED_FAILED;
    }
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): a forced electorate's arm
     * and its campaign. */
    (void)kraftStateOwnerNoteEntry(state, "kraftStateForceConfiguration");

    /* THE PAYLOAD, read by the ONE parser every fold reads with: whole
     * records, no trailer (a trailer is the genesis shape, and a forced
     * entry is not a founding), at least one voter. */
    bool hasTrailer = false;
    const forcedIdOf_ idOf = state->config.nodeIdForEndpoint;
    forcedPayloadReading_ reading = {
        .idOf = idOf,
        .selfId = state->self->nodeId,
    };
    if (!kraftConfigPayloadParse(payload, len, NULL, &hasTrailer, NULL,
                                 forcedPayloadRead_, &reading) ||
        hasTrailer || reading.voters == 0) {
        return KRAFT_FORCED_REFUSED_PAYLOAD;
    }

    /* SELF IS A VOTER OF WHAT IT WRITES.  The forcing member campaigns
     * under the electorate the entry names, so a configuration that does
     * not let it vote leaves nobody to drive it.  With no identity
     * derivation the payload cannot be read as naming anyone, so the
     * refusal is the honest answer there too. */
    if (!idOf || !reading.selfVoter || reading.selfLearner) {
        return KRAFT_FORCED_REFUSED_SELF_NOT_VOTER;
    }

    /* EVERY MEMBER IDENTIFIABLE: the electorate is counted by identity,
     * and a voter that derives no id could never be counted — arming it
     * would arm an electorate no campaign can win; and the fold seats an
     * entry whole or not at all, so a learner that derives no id would
     * make the written entry one no member can fold. */
    if (reading.memberUnidentified) {
        return KRAFT_FORCED_REFUSED_PAYLOAD;
    }

    /* SELF CAN CAMPAIGN.  The campaign runs under the configuration this
     * state holds now (nothing is folded before a win), and a self that
     * is not an eligible voter of it is refused at the campaign's own
     * gate on every attempt. */
    if (!state->selfVoterEligible) {
        return KRAFT_FORCED_REFUSED_SELF_NOT_VOTER;
    }

    /* AN OPEN ROUND IS OVERRIDDEN, IN EITHER PHASE.  A round whose
     * majority is dead can close in neither phase: an uncommitted START
     * needs a majority of C_old AND of C_new, an uncommitted END a
     * majority of C_new — and that dead majority is exactly the operator's
     * assertion.  Refusing a START phase left such a group with no way
     * out at all (no round can commit, and nothing else rewrites a
     * configuration), so the winner's fold unwinds whichever phase is
     * open by the reverts a truncation applies (configUnwindOpenRound_ —
     * END then START) before the whole fold runs, on the winner and on
     * every survivor that receives the entry with the round open.  The
     * campaign counts the forced electorate alone in any phase.  The
     * forced entry is the next configuration of C_old's survivors: the
     * caller names its members, and the round's C_new is superseded with
     * the round.  Under an open round whose C_new is not C_old the
     * overlap with a C_new majority is the operator's assertion (rpc.h). */

    /* THE ELECTORATE: the payload, or — when one is already armed — the
     * members BOTH name (stacked evictions compose), which must still
     * name self as a voter. */
    kraftVote *const vote = &KRAFT_VOTE(state);
    const uint8_t *electorate = payload;
    size_t electorateLen = len;
    flex *composed = NULL;
    if (vote->forcedIntent.armed) {
        bool empty = false;
        composed = forcedIntersectPayloads_(
            idOf, vote->forcedIntent.payload,
            (size_t)vote->forcedIntent.payloadLen, payload, len, &empty);
        if (!composed) {
            return empty ? KRAFT_FORCED_REFUSED_SELF_NOT_VOTER
                         : KRAFT_FORCED_FAILED;
        }
        electorate = (const uint8_t *)composed;
        electorateLen = flexBytes(composed);
        reading = (forcedPayloadReading_){.idOf = idOf,
                                          .selfId = state->self->nodeId};
        if (!kraftConfigPayloadParse(electorate, electorateLen, NULL, NULL,
                                     NULL, forcedPayloadRead_, &reading) ||
            reading.voters == 0 || !reading.selfVoter || reading.selfLearner) {
            flexFree(composed);
            return KRAFT_FORCED_REFUSED_SELF_NOT_VOTER;
        }
    }

    /* The owned copy and the voters' ids, taken before anything moves:
     * an allocation failure arms nothing and leaves an armed electorate
     * as it stood. */
    kraftNodeId *const ids = zcalloc(reading.voters, sizeof(*ids));
    uint8_t *const copy = zmalloc(electorateLen);
    if (!ids || !copy) {
        zfree(ids);
        zfree(copy);
        if (composed) {
            flexFree(composed);
        }
        return KRAFT_FORCED_FAILED;
    }
    memcpy(copy, electorate, electorateLen);
    if (composed) {
        flexFree(composed);
    }
    forcedPayloadReading_ collect = {.idOf = idOf,
                                     .selfId = state->self->nodeId,
                                     .voterIds = ids,
                                     .voterIdsCap = reading.voters};
    (void)kraftConfigPayloadParse(copy, electorateLen, NULL, NULL, NULL,
                                  forcedPayloadRead_, &collect);

    /* LEAVE ANY ROLE THIS NODE HOLDS IN THE TERM IT IS ABOUT TO LEAVE.
     * A leader or candidate at currentTerm must not carry that role into
     * the campaign below, which refuses a leader outright.  Through the
     * one step-down funnel (role, transfer marker, timers, read rounds),
     * as one more step of this owner act: the funnel takes no lock, and
     * nothing below needs the role held. */
    state->leader = NULL;
    kraftStepDownToFollower(state);

    /* ARM.  A fresh electorate is named by the term it is armed at — the
     * campaign below raises the term before anything can resolve it, so
     * the next fresh arm is at a strictly higher term; a composed one
     * keeps the first's. */
    const bool fresh = !vote->forcedIntent.armed;
    const kraftTerm armedTerm = fresh ? kraftNodeTermRelaxed(state->self)
                                      : vote->forcedIntent.armedTerm;
    forcedIntentClear_(state);
    vote->forcedIntent.armed = true;
    vote->forcedIntent.armedTerm = armedTerm;
    vote->forcedIntent.payload = copy;
    vote->forcedIntent.payloadLen = (uint64_t)electorateLen;
    vote->forcedIntent.voterIds = ids;
    vote->forcedIntent.voterCount = (uint32_t)collect.voterIdsAt;
    forcedOutcomePublish_(state, KRAFT_FORCED_STANDING_CAMPAIGNING, armedTerm,
                          0, 0);
    kraftLogLine("[KRAFT] FORCED electorate armed: group=%" PRIu64
                 " node=%" PRIu64 " armed_term=%" PRIu64 " voters=%" PRIu32
                 "%s — nothing is written until a campaign counted over it "
                 "wins\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId, (uint64_t)armedTerm,
                 vote->forcedIntent.voterCount, fresh ? "" : " (composed)");

    /* CAMPAIGN through the one campaign body: term + 1 and the self-vote
     * bound durably as every campaign binds them, the round counted over
     * the forced electorate (rpcCandidate.c).  A sole voter's round is
     * decided inside this call and promotes, and the promotion writes the
     * entry; a larger electorate is asked, and the election backoff this
     * arms re-drives the round until one wins or another leader's frame
     * supersedes it.  A campaign refused here (a persist failure) leaves
     * the backoff to retry under the same electorate. */
    (void)kraftRpcRequestVote(state);

    kraftTerm outcomeArmed = 0;
    const kraftForcedStanding standing =
        kraftStateForcedOutcomeRead(state, &outcomeArmed, NULL, NULL);
    if (outcomeArmed == armedTerm) {
        if (standing == KRAFT_FORCED_STANDING_WRITTEN) {
            return KRAFT_FORCED_WRITTEN;
        }
        if (standing == KRAFT_FORCED_STANDING_FAILED) {
            return KRAFT_FORCED_FAILED;
        }
    }
    return KRAFT_FORCED_CAMPAIGNING;
}

/* ════════════════════════════════════════════════════════════════════
 * THE PREFIX RE-FOLD AFTER A WHOLE ENTRY IS TRUNCATED (rpc.h contracts)
 * ==================================================================== */

/* Does the journal hold a record for the round row at `idx`? */
static bool refoldJournalHolds_(kraftState *state, uint64_t idx,
                                kraftConfigUndoKind kind) {
    bool held = false;
    kraftMembershipReadBegin(state);
    const size_t count = state->configUndoCount;
    for (size_t r = 0; r < count; r++) {
        if (state->configUndo[r].idx == (kraftRpcUniqueIndex)idx &&
            state->configUndo[r].kind == kind) {
            held = true;
            break;
        }
    }
    kraftMembershipReadEnd(state);
    return held;
}

kvidxError kraftLogReadRemovalNeedsRefold(kraftState *state,
                                          kraftRpcUniqueIndex fromIndex,
                                          bool *owed) {
    if (!state || fromIndex == 0) {
        *owed = false;
        return KVIDX_OK;
    }
    uint64_t hi = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &hi);
    pthread_mutex_unlock(&state->logReadLock);
    if (maxRead == KVIDX_ERROR_NOT_FOUND) {
        *owed = false;
        return KVIDX_OK;
    }
    if (maxRead != KVIDX_OK) {
        return maxRead; /* never "no refold owed" from a max never read */
    }
    for (uint64_t idx = (uint64_t)fromIndex; idx <= hi; idx++) {
        uint64_t cmd = 0;
        const uint8_t *data = NULL;
        size_t len = 0;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError row =
            kvidxRead(KRAFT_ENTRIES(state), idx, NULL, &cmd, &data, &len);
        pthread_mutex_unlock(&state->logReadLock);
        if (row == KVIDX_ERROR_NOT_FOUND) {
            continue;
        }
        if (row != KVIDX_OK) {
            return row; /* a failed row is never skipped as "not a config" */
        }
        if (cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
            cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED) {
            *owed = true;
            return KVIDX_OK;
        }
        /* A round row whose transition has no record: its effect came
         * from a re-fold or was superseded by an override, so the
         * journal's rollback cannot take it back either. */
        if ((cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START &&
             !refoldJournalHolds_(state, idx, KRAFT_CFG_UNDO_START)) ||
            (cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END &&
             !refoldJournalHolds_(state, idx, KRAFT_CFG_UNDO_END))) {
            *owed = true;
            return KVIDX_OK;
        }
    }
    *owed = false;
    return KVIDX_OK;
}

/* Copy the row at `idx` out of the log: its term, cmd and payload, the
 * payload in a fresh allocation the caller frees with zfree.  KVIDX_OK
 * with the copy; KVIDX_ERROR_NOT_FOUND when the row is absent; NOMEM when
 * its payload cannot be copied; else the read's failure class — a failed
 * copy carries its own code, never "the row is absent". */
[[nodiscard]] static kvidxError
refoldRowReadCopy_(kraftState *state, uint64_t idx, uint64_t *term,
                   uint64_t *cmd, uint8_t **copy, size_t *len) {
    const uint8_t *data = NULL;
    *copy = NULL;
    *len = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError got =
        kvidxRead(KRAFT_ENTRIES(state), idx, term, cmd, &data, len);
    if (got == KVIDX_OK && data && *len > 0) {
        *copy = zmalloc(*len);
        if (*copy) {
            memcpy(*copy, data, *len);
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (got == KVIDX_OK && *len > 0 && !*copy) {
        return KVIDX_ERROR_NOMEM;
    }
    return got;
}

/* A WHOLE FOLD'S MATERIALS, read before any section: the entry the
 * fold's epoch names, its chain digest, and the payload whose members it
 * seats.  `entry` is the reader's allocation and its holder's to free. */
typedef struct refoldBase {
    kraftRpcUniqueIndex idx;
    kraftTerm term;
    uint64_t digest;
    bool overridesOpenRound;
    uint8_t *entry;
    uint32_t entryLen;
} refoldBase;

/* A base read whole is folded whole: the seat, its publication, the
 * transport hook.  A refused whole fold is still folded for this caller:
 * the refusal is named at the fold, and a window above it must stay open
 * for its END. */
static void refoldBaseFold_(kraftState *state, refoldBase *base) {
    (void)configWholeFold_(state, base->idx, base->term, base->digest,
                           base->overridesOpenRound, base->entry,
                           base->entryLen);
    zfree(base->entry);
    base->entry = NULL;
}

/* A FORCED ROW'S CONFIGURATION AS ITS OWN HEAP COPY, replacing `*payload`
 * (which is freed): the readers below hand a configuration to an owner
 * that frees it, and a forced row's configuration lies inside the row.
 * False, with `*payload` freed and NULL, when the row does not read whole
 * (kraftForcedRowRead) or the copy cannot be allocated. */
static bool forcedRowTakeConfiguration_(uint8_t **payload, size_t *payloadLen) {
    const uint8_t *configuration = NULL;
    size_t configurationLen = 0;
    uint8_t *copy = NULL;
    if (kraftForcedRowRead(*payload, *payloadLen, &configuration,
                           &configurationLen, NULL, NULL, NULL) &&
        configurationLen > 0) {
        copy = zmalloc(configurationLen);
        if (copy) {
            memcpy(copy, configuration, configurationLen);
        }
    }
    zfree(*payload);
    *payload = copy;
    *payloadLen = copy ? configurationLen : 0;
    return copy != NULL;
}

/* READ the baseline a whole row or an END row names, for a WHOLE fold: a
 * whole row's own members at its own epoch; an END's round's START
 * members at the END's epoch, which is where the END arm stamped it.
 * Nothing is folded here: the caller folds `*out` (refoldBaseFold_, or
 * the one-publication arm of the re-fold).
 * KVIDX_OK read; the code of a row that did not read; CORRUPT for a log
 * fact a whole log never shows (the row read back as another command, an
 * END with no readable round key, or one naming a START the log lacks:
 * a CUT names one whole configuration, never inside a round,
 * kraftStateCutFloorAtOrBelow, so an END above the bound names a START
 * above it).  Each refusal is logged.
 *
 * A refused whole fold is still folded for this caller: the refusal is
 * named at the fold, and the window above it must stay open for its
 * END — the caller reopens a START over the emptied baseline, which
 * decides nothing, and the round's END names that window. */
[[nodiscard]] static kvidxError
refoldReadBaselineRow_(kraftState *state, kraftRpcUniqueIndex fromIndex,
                       uint64_t idx, uint64_t term, uint64_t cmd,
                       refoldBase *out) {
    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    uint64_t rowTerm = 0, rowCmd = 0;
    const kvidxError row = refoldRowReadCopy_(state, idx, &rowTerm, &rowCmd,
                                              &payload, &payloadLen);
    if (row != KVIDX_OK || rowCmd != cmd) {
        zfree(payload);
        const kvidxError why = kvidxReadFailed(row) ? row : KVIDX_ERROR_CORRUPT;
        kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from "
                     "index %" PRIu64 ": the configuration row at %" PRIu64
                     " could not be read (%s); membership NOT re-folded\n",
                     (uint64_t)fromIndex, idx, kvidxErrorString(why));
        return why;
    }

    if (cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED &&
        !forcedRowTakeConfiguration_(&payload, &payloadLen)) {
        kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from "
                     "index %" PRIu64 ": the FORCED configuration row at "
                     "%" PRIu64 " does not read as a configuration and its "
                     "left-out members; membership NOT re-folded\n",
                     (uint64_t)fromIndex, idx);
        return KVIDX_ERROR_CORRUPT;
    }
    if (cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
        cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED) {
        *out = (refoldBase){
            .idx = (kraftRpcUniqueIndex)idx,
            .term = (kraftTerm)term,
            .digest =
                kraftLogChainViewDigestAt(state, (kraftRpcUniqueIndex)idx),
            .overridesOpenRound = cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED,
            .entry = payload,
            .entryLen = (uint32_t)payloadLen,
        };
        JC_LOG("REFOLD after truncation from %" PRIu64
               ": whole configuration at idx=%" PRIu64,
               (uint64_t)fromIndex, idx);
        return KVIDX_OK;
    }

    kraftRpcUniqueIndex roundStart = 0;
    const bool keyed =
        jointEndRoundKeyDecode_(payload, (uint32_t)payloadLen, &roundStart);
    zfree(payload);
    uint64_t startTerm = 0;
    uint64_t startCmd = 0;
    uint8_t *startPayload = NULL;
    size_t startLen = 0;
    kvidxError start = KVIDX_ERROR_CORRUPT;
    if (keyed && roundStart < idx) {
        start = refoldRowReadCopy_(state, roundStart, &startTerm, &startCmd,
                                   &startPayload, &startLen);
    }
    if (start == KVIDX_OK &&
        startCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        *out = (refoldBase){
            .idx = (kraftRpcUniqueIndex)idx,
            .term = (kraftTerm)term,
            .digest =
                kraftLogChainViewDigestAt(state, (kraftRpcUniqueIndex)idx),
            .overridesOpenRound = false,
            .entry = startPayload,
            .entryLen = (uint32_t)startLen,
        };
        JC_LOG("REFOLD after truncation from %" PRIu64 ": round START=%" PRIu64
               " END=%" PRIu64,
               (uint64_t)fromIndex, (uint64_t)roundStart, idx);
        return KVIDX_OK;
    }
    zfree(startPayload);
    const kvidxError why =
        kvidxReadFailed(start) && start != KVIDX_ERROR_CORRUPT
            ? start
            : KVIDX_ERROR_CORRUPT;
    kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from index "
                 "%" PRIu64 ": the END at %" PRIu64
                 " names no START the log holds (%s); membership NOT "
                 "re-folded\n",
                 (uint64_t)fromIndex, idx, kvidxErrorString(why));
    return why;
}

/* THE BOUND'S RECORD AS THE FOLD'S BASE: when no configuration row
 * survives in (bound, below), the configuration of the surviving log is
 * the one the snapshot bound recorded (Raft §7: the bound is the log's
 * entry at its index, and it carries the configuration in effect there),
 * folded WHOLE as the seat folds it (boundSeatAndFold_) — its members at
 * its epoch and digest — and then the rows above it.  KVIDX_OK read into
 * `*out`, which the caller folds; KVIDX_ERROR_NOT_FOUND when no bound
 * record stands; NOMEM when its copy cannot be allocated.  The record's
 * bytes are copied under logReadLock, the lock its writers take, and
 * folded after release. */
[[nodiscard]] static kvidxError refoldReadBoundRecord_(kraftState *state,
                                                       refoldBase *out) {
    pthread_mutex_lock(&state->logReadLock);
    const size_t len = state->snapshot.boundConfigLen;
    const kraftViewConfigEpoch epoch = state->snapshot.boundEpoch;
    const uint64_t epochDigest = state->snapshot.boundEpochDigest;
    uint8_t *record = NULL;
    const bool held = state->snapshot.boundConfig && len != 0;
    if (held) {
        record = zmalloc(len);
        if (record) {
            memcpy(record, state->snapshot.boundConfig, len);
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (!held) {
        return KVIDX_ERROR_NOT_FOUND;
    }
    if (!record) {
        return KVIDX_ERROR_NOMEM;
    }
    *out = (refoldBase){
        .idx = epoch.index,
        .term = epoch.term,
        .digest = epochDigest,
        .overridesOpenRound = false,
        .entry = record,
        .entryLen = (uint32_t)len,
    };
    return KVIDX_OK;
}

/* ════════════════════════════════════════════════════════════════════
 * THE LOG'S CHAIN — INV-A-LOG-POSITION-IS-ITS-PREFIX (the definition at
 * kraftLogChainDigest and the vector's contract at `logChain`, kraft.h;
 * the readers' contracts in rpc.h)
 * ==================================================================== */

/* THE TUPLE'S LAYOUT, one row per field in fold order, each a fixed-width
 * little-endian u64; the tuple's size is derived from the table. */
typedef enum kraftLogChainTupleField {
    KRAFT_LOG_CHAIN_TUPLE_INDEX = 0,
    KRAFT_LOG_CHAIN_TUPLE_TERM,
    KRAFT_LOG_CHAIN_TUPLE_CMD,
    KRAFT_LOG_CHAIN_TUPLE_PAYLOAD_HASH,
    KRAFT_LOG_CHAIN_TUPLE__COUNT
} kraftLogChainTupleField;

/* A fold result of 0 is stated as this, so 0 stays "not stated". */
#define KRAFT_LOG_CHAIN_ZERO_RESTATED UINT64_C(1)

/* The first capacity of a growable position array (the vector, its stage
 * and a fold's build); each growth doubles it. */
#define KRAFT_LOG_CHAIN_FIRST_CAP ((size_t)64)

uint64_t kraftLogChainPayloadHash(const void *data, const uint64_t len) {
    if (!data || len == 0) {
        return 0;
    }
    return (uint64_t)XXH64(data, (size_t)len, 0);
}

uint64_t kraftLogChainDigest(const uint64_t previous,
                             const kraftRpcUniqueIndex index,
                             const kraftTerm term, const uint64_t cmd,
                             const uint64_t payloadHash) {
    const uint64_t fields[KRAFT_LOG_CHAIN_TUPLE__COUNT] = {
        [KRAFT_LOG_CHAIN_TUPLE_INDEX] = (uint64_t)index,
        [KRAFT_LOG_CHAIN_TUPLE_TERM] = (uint64_t)term,
        [KRAFT_LOG_CHAIN_TUPLE_CMD] = cmd,
        [KRAFT_LOG_CHAIN_TUPLE_PAYLOAD_HASH] = payloadHash,
    };
    uint8_t tuple[KRAFT_LOG_CHAIN_TUPLE__COUNT * sizeof(uint64_t)];
    for (size_t f = 0; f < (size_t)KRAFT_LOG_CHAIN_TUPLE__COUNT; f++) {
        for (size_t b = 0; b < sizeof(uint64_t); b++) {
            tuple[f * sizeof(uint64_t) + b] =
                (uint8_t)(fields[f] >> (CHAR_BIT * b));
        }
    }
    const uint64_t digest = (uint64_t)XXH64(tuple, sizeof(tuple), previous);
    return digest != 0 ? digest : KRAFT_LOG_CHAIN_ZERO_RESTATED;
}

/* Grow a position array to hold `need`, doubling; false (the array
 * untouched) when the allocation is refused. */
static bool chainReserve_(kraftLogChainPosition **at, size_t *cap,
                          const size_t need) {
    if (need <= *cap) {
        return true;
    }
    size_t grown = *cap ? *cap : KRAFT_LOG_CHAIN_FIRST_CAP;
    while (grown < need) {
        grown *= 2;
    }
    kraftLogChainPosition *const moved = zrealloc(*at, grown * sizeof(**at));
    if (!moved) {
        return false;
    }
    *at = moved;
    *cap = grown;
    return true;
}

/* A LOST CHAIN NEVER LEADS (INV-A-LOST-CHAIN-NEVER-LEADS): at every point
 * of the owner where no kraft log bracket stands, a lost log derivation
 * (kraftStateLogDerivationLost) is not LEADER.  Called where the chain
 * latch rises and at a bracket's close; while a bracket stands the role
 * is kept, so no deposition lands inside a log transaction, and the close
 * that leaves none stands the leader down.  The step-down is the funnel's
 * (kraftStepDownIfLeader), quorum-free and false on a non-leader, so a
 * second call for one raise does nothing. */
static void chainLostStandsDown_(kraftState *state) {
    if (state->logChain.brackets != 0 || !kraftStateLogDerivationLost(state)) {
        return;
    }
    const kraftTerm term = state->self ? kraftNodeTermRelaxed(state->self) : 0;
    if (kraftStepDownIfLeader(state)) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": a LEADER whose chain is LOST stands down at term "
                     "%" PRIu64 " — it leads nothing until the next boot "
                     "fold\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)term);
    }
}

/* THE ONE ESCAPE (`logChain.unfolded`): the vector stops answering and
 * every lookup reads the store, with no digest stated, until the next
 * boot fold.  `announce` is false for the arms that are expected — a
 * state that states no position (STANDALONE), and a log opened without
 * the boot fold, which the fold rebuilds — and true for a change the
 * vector could not follow, which is a defect named on the integrity
 * channel once and, on a RAFT state, raises `logChain.lost`.  A leader
 * stands down here, or at its bracket's close when one stands
 * (INV-A-LOST-CHAIN-NEVER-LEADS, chainLostStandsDown_). */
static void chainUnfold_(kraftState *state, const char *why,
                         const bool announce) {
    const bool fault = announce && state->mode.runningAs == KRAFT_RUN_MODE_RAFT;
    pthread_mutex_lock(&state->logReadLock);
    const bool was = state->logChain.unfolded;
    state->logChain.unfolded = true;
    state->logChain.vouched = false;
    state->logChain.count = 0;
    pthread_mutex_unlock(&state->logReadLock);
    state->logChain.staged = false;
    state->logChain.stagedCount = 0;
    state->logChain.answered = false;
    if (fault) {
        /* FAIL CLOSED (kraft.h, `logChain.lost`): until the next boot
         * fold this member answers no AppendEntries, install, ballot or
         * campaign (kraftStateLogDerivationLost).  Stored release: the
         * accessor reads it off the owner. */
        atomic_store_explicit(&state->logChain.lost, true,
                              memory_order_release);
    }
    if (!was && fault) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": the log's chain vector is LOST (%s) — this member "
                     "refuses every AppendEntries, install, ballot and "
                     "campaign, unanswered, until the next boot fold\n",
                     (uint64_t)(uintptr_t)state->userData,
                     state->self ? (uint64_t)state->self->nodeId : 0, why);
    }
    if (fault) {
        chainLostStandsDown_(state);
    }
}

/* THE OWNER'S FIRST CHAIN STEP on a vector nobody has vouched for
 * (`logChain.vouched`): the vector covers the body only if the store holds
 * nothing above its tail.  A log opened without the boot fold is unfolded
 * here, before any reader could trust an empty vector over its rows; a
 * STANDALONE state states no position and is unfolded for good. */
static void chainVouch_(kraftState *state) {
    if (state->logChain.unfolded || state->logChain.vouched) {
        return;
    }
    if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
        chainUnfold_(state, "a standalone state states no position", false);
        return;
    }
    uint64_t maxIdx = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    /* A FAILED max read vouches nothing: the vector is unfolded with no
     * announce, so no latch rises and every reader answers from the
     * store (positions state no digest, "not stated"). */
    const bool covers =
        maxRead == KVIDX_ERROR_NOT_FOUND ||
        (maxRead == KVIDX_OK &&
         maxIdx <= (uint64_t)(state->logChain.base + state->logChain.count));
    if (covers) {
        state->logChain.vouched = true;
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (!covers) {
        chainUnfold_(state,
                     maxRead == KVIDX_OK ? "the log holds rows no fold has read"
                                         : "the log's max could not be read",
                     false);
    }
}

/* Is the vector the chain of the body?  The one predicate: read by the
 * owner unlocked (it is the flags' one writer) and by every other reader
 * under `logReadLock`, which every write of the flags holds. */
bool kraftLogChainFolded(const kraftState *state) {
    return !state->logChain.unfolded && state->logChain.vouched;
}

/* The owner view's last index: the stage's when one stands. */
static kraftRpcUniqueIndex chainViewTail_(const kraftState *state) {
    if (state->logChain.staged) {
        return state->logChain.stagedFrom - 1 + state->logChain.stagedCount;
    }
    return state->logChain.base + state->logChain.count;
}

bool kraftLogChainViewAt(kraftState *state, const kraftRpcUniqueIndex idx,
                         kraftLogChainPosition *pos) {
    chainVouch_(state);
    if (!kraftLogChainFolded(state) || idx <= state->logChain.base) {
        return false;
    }
    if (state->logChain.staged && idx >= state->logChain.stagedFrom) {
        const uint64_t at = (uint64_t)(idx - state->logChain.stagedFrom);
        if (at >= state->logChain.stagedCount) {
            return false;
        }
        *pos = state->logChain.stagedAt[at];
        return true;
    }
    const uint64_t at = (uint64_t)(idx - state->logChain.base - 1);
    if (at >= state->logChain.count) {
        return false;
    }
    *pos = state->logChain.at[at];
    return true;
}

uint64_t kraftLogChainViewDigestAt(kraftState *state,
                                   const kraftRpcUniqueIndex idx) {
    chainVouch_(state);
    if (!kraftLogChainFolded(state)) {
        return 0;
    }
    if (idx == state->logChain.base) {
        return state->logChain.baseDigest;
    }
    kraftLogChainPosition pos = {0};
    return kraftLogChainViewAt(state, idx, &pos) ? pos.digest : 0;
}

/* THE PUBLICATION of the stage into the vector, under `logReadLock`: the
 * published entries below the stage's first index are kept, the stage's
 * replace everything from it. */
static void chainPublish_(kraftState *state) {
    if (!state->logChain.staged) {
        return;
    }
    if (state->logChain.unfolded) {
        state->logChain.staged = false;
        state->logChain.stagedCount = 0;
        return;
    }
    const size_t keep =
        (size_t)(state->logChain.stagedFrom - state->logChain.base - 1);
    const size_t total = keep + state->logChain.stagedCount;
    pthread_mutex_lock(&state->logReadLock);
    if (!chainReserve_(&state->logChain.at, &state->logChain.cap, total)) {
        pthread_mutex_unlock(&state->logReadLock);
        chainUnfold_(state, "the vector could not grow", true);
        return;
    }
    if (state->logChain.stagedCount != 0) {
        memcpy(&state->logChain.at[keep], state->logChain.stagedAt,
               state->logChain.stagedCount * sizeof(*state->logChain.at));
    }
    state->logChain.count = total;
    pthread_mutex_unlock(&state->logReadLock);
    state->logChain.staged = false;
    state->logChain.stagedCount = 0;
}

/* A change made with no kraft bracket open is its row's own transaction:
 * published at once. */
static void chainSettle_(kraftState *state) {
    if (state->logChain.brackets == 0) {
        chainPublish_(state);
    }
}

void kraftLogChainBracketOpen(kraftState *state) {
    state->logChain.brackets++;
}

void kraftLogChainBracketClose(kraftState *state, const bool committed) {
    if (state->logChain.brackets > 0) {
        state->logChain.brackets--;
    }
    /* Before the publication, whose own failure lowers it. */
    state->logChain.answered = committed;
    if (committed) {
        chainPublish_(state);
    } else {
        state->logChain.staged = false;
        state->logChain.stagedCount = 0;
    }
    /* The close that leaves no bracket over a lost derivation stands a
     * leader down (INV-A-LOST-CHAIN-NEVER-LEADS): the latch a raise inside
     * the bracket deferred, or one this publish raised. */
    chainLostStandsDown_(state);
}

/* STAGE AN APPEND at `index`: folded from the view's digest at index - 1
 * and the entry's own (term, cmd, payload hash), the inputs the store
 * binds for the row.  An index that does not continue the view is a write
 * the vector cannot follow. */
static void chainStageAppend_(kraftState *state,
                              const kraftRpcUniqueIndex index,
                              const kraftTerm term, const uint64_t cmd,
                              const void *data, const uint64_t len) {
    if (!kraftLogChainFolded(state)) {
        return;
    }
    if (index != chainViewTail_(state) + 1) {
        chainUnfold_(state, "an append the vector's tail does not precede",
                     true);
        return;
    }
    const uint64_t previous = kraftLogChainViewDigestAt(state, index - 1);
    const uint64_t digest =
        previous ? kraftLogChainDigest(previous, index, term, cmd,
                                       kraftLogChainPayloadHash(data, len))
                 : 0;
    if (!state->logChain.staged) {
        state->logChain.staged = true;
        state->logChain.stagedFrom = index;
        state->logChain.stagedCount = 0;
    }
    if (!chainReserve_(&state->logChain.stagedAt, &state->logChain.stagedCap,
                       state->logChain.stagedCount + 1)) {
        chainUnfold_(state, "the stage could not grow", true);
        return;
    }
    state->logChain.stagedAt[state->logChain.stagedCount++] =
        (kraftLogChainPosition){.term = term, .digest = digest};
    chainSettle_(state);
}

/* STAGE A REMOVAL of every index at or above `idx`: exactly the indices
 * the store's removal takes. */
static void chainStageTrimFrom_(kraftState *state, kraftRpcUniqueIndex idx) {
    if (!kraftLogChainFolded(state)) {
        return;
    }
    if (idx <= state->logChain.base) {
        idx = state->logChain.base + 1;
    }
    if (!state->logChain.staged) {
        const kraftRpcUniqueIndex publishedNext =
            state->logChain.base + state->logChain.count + 1;
        state->logChain.staged = true;
        state->logChain.stagedFrom = idx < publishedNext ? idx : publishedNext;
        state->logChain.stagedCount = 0;
    } else if (idx >= state->logChain.stagedFrom) {
        const uint64_t keep = (uint64_t)(idx - state->logChain.stagedFrom);
        if (keep < state->logChain.stagedCount) {
            state->logChain.stagedCount = (size_t)keep;
        }
    } else {
        state->logChain.stagedFrom = idx;
        state->logChain.stagedCount = 0;
    }
    chainSettle_(state);
}

/* REBASE the vector at a bound placed at `bound` (the cut): the indices at
 * or below it leave the vector and the bound's stated digest becomes the
 * seed.  A bound is placed outside every bracket.  CALLER HOLDS
 * `logReadLock`. */
static void chainRebaseLocked_(kraftState *state,
                               const kraftRpcUniqueIndex bound,
                               const uint64_t boundDigest) {
    if (bound <= state->logChain.base) {
        return;
    }
    const uint64_t drop = (uint64_t)(bound - state->logChain.base);
    if (drop < state->logChain.count) {
        memmove(state->logChain.at, state->logChain.at + drop,
                (state->logChain.count - (size_t)drop) *
                    sizeof(*state->logChain.at));
        state->logChain.count -= (size_t)drop;
    } else {
        state->logChain.count = 0;
    }
    state->logChain.base = bound;
    state->logChain.baseDigest = boundDigest;
}

/* RESET the vector at a bound placed over a body (an install's completion,
 * a seat, the restore): empty, seeded at `boundDigest`, and vouched only
 * when the store holds nothing above the bound — rows above it are owed
 * the boot fold, so the vector is unfolded until it runs.  CALLER HOLDS
 * `logReadLock`; the caller is the owner (the stage is dropped). */
static void chainResetLocked_(kraftState *state,
                              const kraftRpcUniqueIndex bound,
                              const uint64_t boundDigest) {
    uint64_t maxIdx = 0;
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    /* Empty above the bound only on an answer: a FAILED max read is no
     * proof the body holds nothing, so the vector is left unfolded (and
     * not vouched), never vouched over rows it never read. */
    const bool empty = maxRead == KVIDX_ERROR_NOT_FOUND ||
                       (maxRead == KVIDX_OK && maxIdx <= (uint64_t)bound);
    state->logChain.base = bound;
    state->logChain.baseDigest = boundDigest;
    state->logChain.count = 0;
    state->logChain.unfolded = !empty;
    state->logChain.vouched = empty;
    state->logChain.answered = false;
    state->logChain.staged = false;
    state->logChain.stagedCount = 0;
}

/* The door's REMOVE_THROUGH, committed: rebase at the standing CUT bound
 * (a no-op when the bound's own placement already rebased). */
static void chainRebaseAtBound_(kraftState *state) {
    pthread_mutex_lock(&state->logReadLock);
    if (state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT) {
        chainRebaseLocked_(state, state->snapshot.lastIncludedIndex,
                           state->snapshot.lastIncludedDigest);
    }
    pthread_mutex_unlock(&state->logReadLock);
}

bool kraftLogTrimFrom(kraftState *state, const kraftRpcUniqueIndex idx) {
    chainVouch_(state);
    const bool removed =
        kvidxRemoveAfterNInclusive(KRAFT_ENTRIES(state), (uint64_t)idx);
    if (removed) {
        chainStageTrimFrom_(state, idx);
    }
    return removed;
}

/* ONE FOLD's build: the rows must arrive at `next`, each the next index;
 * `digest` is the running digest at next - 1 (0: unstated, which every
 * later digest inherits). */
typedef struct chainFold_ {
    kraftRpcUniqueIndex next;
    uint64_t digest;
    kraftLogChainPosition *at;
    size_t count;
    size_t cap;
    kraftRpcUniqueIndex holeFound; /* the index found where `next` was owed */
    bool nomem;
} chainFold_;

static bool chainFoldRow_(void *ctx, const kraftRpcUniqueIndex index,
                          const kraftTerm term, const uint64_t cmd,
                          const uint64_t payloadHash) {
    chainFold_ *const f = ctx;
    if (index != f->next) {
        f->holeFound = index;
        return false;
    }
    if (!chainReserve_(&f->at, &f->cap, f->count + 1)) {
        f->nomem = true;
        return false;
    }
    f->digest = f->digest ? kraftLogChainDigest(f->digest, index, term, cmd,
                                                payloadHash)
                          : 0;
    f->at[f->count++] =
        (kraftLogChainPosition){.term = term, .digest = f->digest};
    f->next++;
    return true;
}

/* THE FOLD SOURCE: the embedder's projection (persistState
 * .loadPayloadHashes), or the library's own walk, which reads each row's
 * payload and hashes it by the store's rule.  KVIDX_OK when the source
 * walked to its end (or the row callback stopped it, which `f` names);
 * else the read's failure class.  The projection answers a bool, mapped
 * BY NAME: its false is a read error the embedder named, IO; its true is
 * OK.  A failed getNext is never the log's end. */
[[nodiscard]] static kvidxError
chainFoldWalkRead_(kraftState *state, const kraftRpcUniqueIndex from,
                   const kraftRpcUniqueIndex through, chainFold_ *f) {
    if (state->internals.persistState.loadPayloadHashes) {
        const bool projected = state->internals.persistState.loadPayloadHashes(
            state, from, through, chainFoldRow_, f);
        return projected ? KVIDX_OK : KVIDX_ERROR_IO;
    }
    uint64_t key = (uint64_t)from - 1;
    for (;;) {
        uint64_t next = 0;
        uint64_t term = 0;
        uint64_t cmd = 0;
        const uint8_t *data = NULL;
        size_t len = 0;
        pthread_mutex_lock(&state->logReadLock);
        const kvidxError got = kvidxReadNext(KRAFT_ENTRIES(state), key, &next,
                                             &term, &cmd, &data, &len);
        const uint64_t payloadHash =
            got == KVIDX_OK ? kraftLogChainPayloadHash(data, (uint64_t)len) : 0;
        pthread_mutex_unlock(&state->logReadLock);
        if (kvidxReadFailed(got)) {
            return got;
        }
        if (got == KVIDX_ERROR_NOT_FOUND ||
            (through != 0 && next > (uint64_t)through)) {
            return KVIDX_OK;
        }
        if (!chainFoldRow_(f, (kraftRpcUniqueIndex)next, (kraftTerm)term, cmd,
                           payloadHash)) {
            return KVIDX_OK;
        }
        key = next;
    }
}

bool kraftStateLogChainRestore(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
        chainUnfold_(state, "a standalone state states no position", false);
        return true;
    }
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    const uint64_t boundDigest = state->snapshot.lastIncludedDigest;
    const kraftSnapshotBoundShape shape = state->snapshot.boundShape;
    if (shape == KRAFT_BOUND_SHAPE_SEAT) {
        /* A SEAT seeds nothing and holds no body above its bound. */
        chainResetLocked_(state, bound, 0);
        pthread_mutex_unlock(&state->logReadLock);
        return true;
    }
    pthread_mutex_unlock(&state->logReadLock);

    const bool cut = shape == KRAFT_BOUND_SHAPE_CUT && bound != 0;
    const kraftRpcUniqueIndex base = cut ? bound : 0;
    const uint64_t seed = cut ? boundDigest : KRAFT_LOG_CHAIN_SEED;
    chainFold_ f = {.next = base + 1, .digest = seed};
    const kvidxError walked = chainFoldWalkRead_(state, base + 1, 0, &f);
    const char *why = walked != KVIDX_OK
                          ? "the fold source could not read the log"
                      : f.nomem     ? "the vector could not be allocated"
                      : f.holeFound ? "a hole above the bound"
                                    : NULL;
    if (why) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": the chain's boot fold REFUSED: %s (%s; index %" PRIu64
                     " owed, %" PRIu64 " found, above bound %" PRIu64
                     ") — a log with a hole is no prefix any peer holds\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, why,
                     kvidxErrorString(walked), (uint64_t)f.next,
                     (uint64_t)f.holeFound, (uint64_t)base);
        zfree(f.at);
        chainUnfold_(state, why, false);
        return false;
    }
    pthread_mutex_lock(&state->logReadLock);
    kraftLogChainPosition *const old = state->logChain.at;
    state->logChain.at = f.at;
    state->logChain.count = f.count;
    state->logChain.cap = f.cap;
    state->logChain.base = base;
    state->logChain.baseDigest = seed;
    state->logChain.unfolded = false;
    state->logChain.vouched = true;
    pthread_mutex_unlock(&state->logReadLock);
    state->logChain.answered = false;
    state->logChain.staged = false;
    state->logChain.stagedCount = 0;
    /* The rebuilt vector names every position again: the fail-closed
     * refusal an announced unfold raised is released here, and only here
     * — the chain's latch only.  The configuration's latch
     * (`configRefoldOwedFrom`) is released only by a driver's refold
     * (INV-EACH-LATCH-RELEASED-BY-ITS-OWN-DERIVATION). */
    atomic_store_explicit(&state->logChain.lost, false, memory_order_release);
    zfree(old);
    return true;
}

/* FOLD the store's rows from `from` through `through` (0: the log's end)
 * over the digest below them, and publish them as the vector from there
 * up.  False, the vector untouched, when the rows could not be read to
 * their end, one is missing, or the fold could not be held. */
static bool chainFoldFrom_(kraftState *state, const kraftRpcUniqueIndex from,
                           const kraftRpcUniqueIndex through) {
    chainFold_ f = {.next = from,
                    .digest = kraftLogChainViewDigestAt(state, from - 1)};
    const kvidxError walked = chainFoldWalkRead_(state, from, through, &f);
    const bool whole = walked == KVIDX_OK && !f.nomem && !f.holeFound &&
                       (through == 0 || f.next == through + 1) &&
                       chainReserve_(&state->logChain.stagedAt,
                                     &state->logChain.stagedCap, f.count);
    if (whole) {
        if (f.count != 0) {
            memcpy(state->logChain.stagedAt, f.at, f.count * sizeof(*f.at));
        }
        state->logChain.staged = true;
        state->logChain.stagedFrom = from;
        state->logChain.stagedCount = f.count;
        chainPublish_(state);
    }
    zfree(f.at);
    return whole;
}

void kraftLogChainFoldAppended(kraftState *state,
                               const kraftRpcUniqueIndex from,
                               const kraftRpcUniqueIndex through) {
    /* The writer's own commits: this state never read their answers. */
    state->logChain.answered = false;
    if (!kraftLogChainFolded(state) || through < from) {
        return;
    }
    if (state->logChain.staged || from != chainViewTail_(state) + 1) {
        chainUnfold_(state, "rows the vector's tail does not precede", true);
        return;
    }
    if (!chainFoldFrom_(state, from, through)) {
        chainUnfold_(state, "the writer's rows could not be folded", true);
    }
}

void kraftLogChainRestateFrom(kraftState *state,
                              const kraftRpcUniqueIndex from) {
    /* `from` continues the vector or lies inside it: the first index a
     * bracket appended or removed at, above every bound. */
    if (!kraftLogChainFolded(state) || from <= state->logChain.base ||
        from > chainViewTail_(state) + 1) {
        return;
    }
    if (!chainFoldFrom_(state, from, 0)) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": the chain was NOT restated from index %" PRIu64
                     " after a failed commit (the log could not be read) — a "
                     "row that commit landed stays unnamed, and its "
                     "re-delivery is refused until the next boot fold\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)from);
    }
}

kvidxError kraftLogReadPositionAtLocked(kraftState *state,
                                        const kraftRpcUniqueIndex idx,
                                        kraftTerm *term, uint64_t *digest) {
    *term = 0;
    *digest = 0;
    if (idx == 0) {
        return KVIDX_ERROR_NOT_FOUND;
    }
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    if (state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT && bound != 0) {
        if (idx == bound) {
            *term = state->snapshot.lastIncludedTerm;
            *digest = state->snapshot.lastIncludedDigest;
            return KVIDX_OK;
        }
        if (idx < bound) {
            return KVIDX_ERROR_NOT_FOUND;
        }
    }
    if (kraftLogChainFolded(state)) {
        if (idx <= state->logChain.base ||
            (uint64_t)(idx - state->logChain.base) > state->logChain.count) {
            return KVIDX_ERROR_NOT_FOUND;
        }
        const kraftLogChainPosition *const p =
            &state->logChain.at[idx - state->logChain.base - 1];
        *term = p->term;
        *digest = p->digest;
        return KVIDX_OK;
    }
    /* UNFOLDED: the store states the pair, and no digest; a failed read
     * answers its class, never "not held". */
    uint64_t t = 0;
    uint64_t cmd = 0;
    const uint8_t *data = NULL;
    size_t len = 0;
    const kvidxError read =
        kvidxRead(KRAFT_ENTRIES(state), (uint64_t)idx, &t, &cmd, &data, &len);
    if (read != KVIDX_OK) {
        return read;
    }
    *term = (kraftTerm)t;
    return KVIDX_OK;
}

kraftLogPositionVerdict kraftLogPositionLocked(kraftState *state,
                                               const kraftRpcUniqueIndex idx,
                                               const kraftTerm term,
                                               const uint64_t digest) {
    if (state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT &&
        idx <= state->snapshot.lastIncludedIndex) {
        return kraftLogPositionAtBound(
            state->snapshot.lastIncludedIndex, state->snapshot.lastIncludedTerm,
            state->snapshot.lastIncludedDigest, idx, term, digest);
    }
    kraftTerm heldTerm = 0;
    uint64_t heldDigest = 0;
    const kvidxError held =
        kraftLogReadPositionAtLocked(state, idx, &heldTerm, &heldDigest);
    if (kvidxReadFailed(held)) {
        return KRAFT_LOG_POSITION_UNREAD; /* never NOT_HELD's arm */
    }
    if (held != KVIDX_OK) {
        return KRAFT_LOG_POSITION_NOT_HELD; /* no entry: a hole or beyond */
    }
    if (heldTerm != term) {
        return KRAFT_LOG_POSITION_OTHER_TERM;
    }
    if (digest == 0 || heldDigest == 0) {
        return KRAFT_LOG_POSITION_PAIR_ONLY;
    }
    if (digest != heldDigest) {
        return KRAFT_LOG_POSITION_DIGEST_DIFFERS;
    }
    return KRAFT_LOG_POSITION_HELD;
}

kvidxError kraftStateReadLogChainPositionAt(kraftState *state,
                                            const kraftRpcUniqueIndex index,
                                            kraftTerm *term, uint64_t *digest) {
    kraftTerm t = 0;
    uint64_t d = 0;
    kvidxError named = KVIDX_ERROR_NOT_FOUND;
    if (state) {
        pthread_mutex_lock(&state->logReadLock);
        named = kraftLogReadPositionAtLocked(state, index, &t, &d);
        pthread_mutex_unlock(&state->logReadLock);
    }
    if (term) {
        *term = t;
    }
    if (digest) {
        *digest = d;
    }
    return named;
}

/* ════════════════════════════════════════════════════════════════════
 * THE SNAPSHOT BOUND — ONE RECORD, SEAT OR CUT (contracts in rpc.h)
 *
 * Capture and seat are two readings of what the refold above already
 * reads — "the baseline a whole row or an END row names: a whole row's
 * own members at its own epoch; an END's round's START members at the
 * END's epoch" — returned as a value instead of folded, and folded back
 * through the one whole fold (configWholeFold_).  No new record kind, no
 * log command, no second fold.  The forget captures a SEAT
 * (kraftStateBoundCapture, with its END raise); the truncation captures
 * a CUT (kraftStateCutCapture, no raise, never inside a round) and
 * writes it before it deletes; the install's completion writes a CUT at
 * the covered index.  Every reader of "the log's first entry" reads the
 * bound instead: the first index is `lastIncludedIndex + 1`, DERIVED,
 * never scanned.
 * ==================================================================== */

bool kraftStorageCmdIsConfiguration(const uint64_t cmd) {
    return cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
           cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED ||
           cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START ||
           cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END;
}

/* The term and cmd of the row at `idx`: a scalar probe under the read
 * lock, nothing borrowed escapes.  KVIDX_OK, NOT_FOUND, or the read's
 * failure class. */
[[nodiscard]] static kvidxError boundRowReadScalars_(kraftState *state,
                                                     const uint64_t idx,
                                                     uint64_t *term,
                                                     uint64_t *cmd) {
    const uint8_t *data = NULL;
    size_t len = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError got =
        kvidxRead(KRAFT_ENTRIES(state), idx, term, cmd, &data, &len);
    pthread_mutex_unlock(&state->logReadLock);
    return got;
}

/* The LAST configuration row (whole, START or END) at or below `at` that
 * the body holds: its index, term and cmd.  Scalar probes only: a
 * configuration row's payload is copied by the caller that needs it.  The
 * walk stops ABOVE the bound, in both shapes, because at or below it the
 * bound's own record is the configuration (boundConfigAt_, and the
 * re-fold's no-row arm, kraftRpcConfigRefoldReadFrom).  KVIDX_OK found;
 * NOT_FOUND when none lies in (bound, at]; else the failure class of the
 * first row whose read failed: the walk never skips a failed row to an
 * older configuration, so the capture refuses and the re-fold is owed. */
[[nodiscard]] static kvidxError
boundReadLastConfigRowAtOrBelow_(kraftState *state, const uint64_t at,
                                 uint64_t *outIdx, uint64_t *outTerm,
                                 uint64_t *outCmd) {
    pthread_mutex_lock(&state->logReadLock);
    const uint64_t floor = (uint64_t)state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    for (uint64_t idx = at; idx > floor; idx--) {
        uint64_t term = 0;
        uint64_t cmd = 0;
        const kvidxError row = boundRowReadScalars_(state, idx, &term, &cmd);
        if (kvidxReadFailed(row)) {
            return row;
        }
        if (row == KVIDX_OK && kraftStorageCmdIsConfiguration(cmd)) {
            *outIdx = idx;
            *outTerm = term;
            *outCmd = cmd;
            return KVIDX_OK;
        }
    }
    return KVIDX_ERROR_NOT_FOUND;
}

/* WHERE THE WALK FOR THE CONFIGURATION AT `at` MAY START: the state's last
 * configuration entry, when the state proves that no other lies above it
 * at or below `at`; else `at`.  A start at or below the bound walks nothing.
 *
 * INV-THE-EPOCH-NAMES-THE-LAST-CONFIGURATION-ENTRY: with no round open and
 * no derivation lost, the view's epoch is the last entry that changed this
 * state's configuration, since every arm that changes it moves the epoch
 * in the same section, and a row no fold took raises the latch.  An END
 * that closed no round changed nothing and is passed.  THE PAIR IS CHECKED,
 * NOT TRUSTED: the chain's digest at the entry must be the one stored
 * beside the pair, which covers the row and its whole prefix; at or below
 * the bound, where no row is left, the pair must be the bound's own epoch.
 *
 * ASKED BY A CUT, never before a boot's membership fold: until that fold
 * the epoch is the bound's over a chain already folded, and the rows
 * between are read by nobody.  The epoch is the owner's to read, so a
 * caller off the owner walks from `at`. */
static uint64_t configWalkFrom_(kraftState *state, const uint64_t at) {
    if (!kraftStateOnOwner(state) || kraftStateLogDerivationLost(state) ||
        kraftOperatingUnderJointConsensusAny(state)) {
        return at;
    }
    const kraftRpcUniqueIndex last = state->viewConfigEpochIndex;
    const kraftTerm lastTerm = state->viewConfigEpochTerm;
    if (last == 0 || (uint64_t)last > at) {
        return at;
    }
    bool named = false;
    pthread_mutex_lock(&state->logReadLock);
    if (kraftLogChainFolded(state)) {
        if (last <= state->snapshot.lastIncludedIndex) {
            named = last == state->snapshot.boundEpoch.index &&
                    lastTerm == state->snapshot.boundEpoch.term;
        } else {
            kraftTerm term = 0;
            uint64_t digest = 0;
            named = kraftLogReadPositionAtLocked(state, last, &term, &digest) ==
                        KVIDX_OK &&
                    term == lastTerm && digest != 0 &&
                    digest == state->viewConfigEpochDigest;
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    return named ? (uint64_t)last : at;
}

/* The state's own record of its bound, copied out under `logReadLock`
 * (the never-regress arm), shape included.  False when this state holds
 * no record with a configuration. */
static bool boundCopyRecorded_(kraftState *state, kraftSnapshotBound *out) {
    pthread_mutex_lock(&state->logReadLock);
    if (state->snapshot.lastIncludedIndex == 0 ||
        !state->snapshot.boundConfig || state->snapshot.boundConfigLen == 0) {
        pthread_mutex_unlock(&state->logReadLock);
        return false;
    }
    uint8_t *copy = zmalloc(state->snapshot.boundConfigLen);
    if (!copy) {
        pthread_mutex_unlock(&state->logReadLock);
        return false;
    }
    memcpy(copy, state->snapshot.boundConfig, state->snapshot.boundConfigLen);
    out->index = state->snapshot.lastIncludedIndex;
    out->term = state->snapshot.lastIncludedTerm;
    out->epoch = state->snapshot.boundEpoch;
    out->epochDigest = state->snapshot.boundEpochDigest;
    out->config = copy;
    out->configLen = state->snapshot.boundConfigLen;
    out->shape = state->snapshot.boundShape;
    out->digest = state->snapshot.lastIncludedDigest;
    pthread_mutex_unlock(&state->logReadLock);
    return true;
}

/* THE CONFIGURATION IN EFFECT AT `cut`, as a value: the last
 * configuration row the body holds at or below it — a whole row's own
 * members at its own epoch, an END's round's START members at the END's
 * epoch, exactly the pair refoldReadBaselineRow_ folds — or, when the body
 * holds none above the bound, the bound's own record (the fold a member
 * starting above the bound began from).  False — nothing allocated —
 * when the row in effect is a START (the cut lies INSIDE a round, where
 * one configuration is not the membership), when a row cannot be read,
 * or when neither the body nor a record names one.
 *
 * `from` is where the walk starts: `cut` itself, for a walk over every row,
 * or the lower start the caller proved for it (configWalkFrom_).
 *
 * THE EPOCH'S DIGEST COMES WITH IT, never from the live record (the cut's
 * configuration can be older than the live one): the published chain at
 * the body row, read under `logReadLock` (an install producer's capture
 * runs off the owner, on the embedder's worker, so no owner-only chain
 * view is read here), or the recorded bound's `epochDigest`, copied in
 * the same hold as its epoch.  The row is at or below the cut and so
 * published; an unfolded chain answers 0, "not stated". */
static bool boundConfigAt_(kraftState *state, const uint64_t cut,
                           const uint64_t from, kraftViewConfigEpoch *epoch,
                           uint64_t *epochDigest, uint8_t **config,
                           size_t *configLen) {
    *epoch = (kraftViewConfigEpoch){0};
    *epochDigest = 0;
    *config = NULL;
    *configLen = 0;

    uint64_t rowIdx = 0;
    uint64_t rowTerm = 0;
    uint64_t rowCmd = 0;
    const kvidxError walk = boundReadLastConfigRowAtOrBelow_(
        state, from, &rowIdx, &rowTerm, &rowCmd);
    if (kvidxReadFailed(walk)) {
        return false; /* a row in the walk did not read: no capture */
    }
    if (walk == KVIDX_ERROR_NOT_FOUND) {
        kraftSnapshotBound recorded = {0};
        if (!boundCopyRecorded_(state, &recorded) ||
            (uint64_t)recorded.index > cut) {
            kraftSnapshotBoundRelease(&recorded);
            return false;
        }
        *epoch = recorded.epoch;
        *epochDigest = recorded.epochDigest;
        *config = recorded.config;
        *configLen = recorded.configLen;
        return true;
    }
    if (rowCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        return false;
    }

    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    uint64_t copyTerm = 0;
    uint64_t copyCmd = 0;
    if (refoldRowReadCopy_(state, rowIdx, &copyTerm, &copyCmd, &payload,
                           &payloadLen) != KVIDX_OK ||
        copyCmd != rowCmd) {
        zfree(payload);
        return false;
    }
    if (rowCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END) {
        kraftRpcUniqueIndex roundStart = 0;
        const bool keyed =
            jointEndRoundKeyDecode_(payload, (uint32_t)payloadLen, &roundStart);
        zfree(payload);
        payload = NULL;
        payloadLen = 0;
        if (!keyed || (uint64_t)roundStart >= rowIdx ||
            refoldRowReadCopy_(state, (uint64_t)roundStart, &copyTerm, &copyCmd,
                               &payload, &payloadLen) != KVIDX_OK ||
            copyCmd != KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
            zfree(payload);
            return false;
        }
    }
    /* A forced row's configuration is its CONFIGURATION part; a row that
     * does not read whole names none, and nothing is captured. */
    if (rowCmd == KRAFT_STORAGE_CMD_CONFIG_FORCED &&
        !forcedRowTakeConfiguration_(&payload, &payloadLen)) {
        return false;
    }
    if (!payload || payloadLen == 0) {
        zfree(payload);
        return false;
    }
    /* The epoch row's position, read by code: any answer but KVIDX_OK
     * states digest 0, "not stated" — the value its unfolded success
     * states too — and the capture proceeds; no bound records a digest
     * from a read never made. */
    kraftTerm chainTerm = 0;
    uint64_t chainDigest = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError named = kraftLogReadPositionAtLocked(
        state, (kraftRpcUniqueIndex)rowIdx, &chainTerm, &chainDigest);
    pthread_mutex_unlock(&state->logReadLock);
    *epoch = (kraftViewConfigEpoch){.term = (kraftTerm)rowTerm,
                                    .index = (kraftRpcUniqueIndex)rowIdx};
    *epochDigest =
        named == KVIDX_OK && chainTerm == (kraftTerm)rowTerm ? chainDigest : 0;
    *config = payload;
    *configLen = payloadLen;
    return true;
}

void kraftSnapshotBoundRelease(kraftSnapshotBound *bound) {
    if (!bound) {
        return;
    }
    zfree(bound->config);
    *bound = (kraftSnapshotBound){0};
}

bool kraftStateBoundCapture(kraftState *state, kraftSnapshotBound *out) {
    if (!out) {
        return false;
    }
    *out = (kraftSnapshotBound){0};
    if (!state || !state->self) {
        return false;
    }

    /* THE CUT: the commit index — every entry at or below it is on the
     * lineage every future leader holds (Leader Completeness), which is
     * what lets a bound at it refuse a conflict there (rpcFollower.c).
     *
     * RAISED to the END the state's CLOSED view names when that END lies
     * above the commit index.  Its producers are the completions
     * without a commit in the log (configUndoCompleteOpenEndPhase): the
     * tail END a boot fold completed, and the END the
     * self-retire fold installed on proof outside the log — a
     * NOT_A_MEMBER refusal carrying the epoch of a COMMITTED
     * configuration that excludes this node (kraftStateExcludedByRefusal,
     * kraftRpcCompleteOpenEndPhaseSelfRemoved), which proves this END
     * committed only on the equal branch — and the state already operates
     * under that END's configuration.  Cutting below it would record the
     * configuration BEFORE the round, which this node's own fold has
     * already left.  So the raised bound is a SEAT that attests nothing:
     * a vote floor at this log's currency, never a commit. */
    uint64_t cut = (uint64_t)kraftStateCommitIndexRelaxed(state);
    const kraftViewConfigEpoch view = kraftStateViewConfigEpoch(state);
    if (!kraftOperatingUnderJointConsensusAny(state) &&
        (uint64_t)view.index > cut) {
        uint64_t rowTerm = 0;
        uint64_t rowCmd = 0;
        const kvidxError viewRow = boundRowReadScalars_(
            state, (uint64_t)view.index, &rowTerm, &rowCmd);
        if (kvidxReadFailed(viewRow)) {
            /* Whether the cut owes the END's raise is unknown: no capture
             * from a read never made. */
            return false;
        }
        if (viewRow == KVIDX_OK &&
            rowCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END &&
            (kraftTerm)rowTerm == view.term) {
            cut = (uint64_t)view.index;
        }
    }

    /* THE BOUND NEVER REGRESSES.  A state whose standing bound is at or
     * above the cut — a seat whose commit index is 0, or a CUT member
     * forgotten with nothing committed past its cut — answers that bound
     * from its own record, as a SEAT: whatever shape the record had, a
     * forget's capture is the seat's. */
    if (boundCopyRecorded_(state, out)) {
        if ((uint64_t)out->index >= cut) {
            out->shape = KRAFT_BOUND_SHAPE_SEAT;
            out->digest = 0; /* a SEAT states no position */
            kraftStateBoundStampAcknowledged(state, out);
            return true;
        }
        kraftSnapshotBoundRelease(out);
    }
    if (cut == 0) {
        return false; /* nothing committed: no bound to keep */
    }

    /* THE CONFIGURATION IN EFFECT AT THE CUT (boundConfigAt_).  A START
     * there means the cut lies INSIDE a round — refused, never clipped
     * below the START: a clip would drop committed entries this node may
     * have acknowledged in a configuration that names it, and record a
     * configuration whose quorums the caller's evidence never covered.
     * The caller then keeps the whole log. */
    uint64_t cutTerm = 0;
    uint64_t cutCmd = 0;
    if (boundRowReadScalars_(state, cut, &cutTerm, &cutCmd) != KVIDX_OK) {
        return false;
    }
    kraftViewConfigEpoch epoch = {0};
    uint64_t epochDigest = 0;
    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    if (!boundConfigAt_(state, cut, cut, &epoch, &epochDigest, &payload,
                        &payloadLen)) {
        return false;
    }

    out->index = (kraftRpcUniqueIndex)cut;
    out->term = (kraftTerm)cutTerm;
    out->epoch = epoch;
    out->epochDigest = epochDigest;
    out->config = payload;
    out->configLen = payloadLen;
    out->shape = KRAFT_BOUND_SHAPE_SEAT;
    kraftStateBoundStampAcknowledged(state, out);
    return true;
}

bool kraftStateBoundCaptureAtTail(kraftState *state, kraftSnapshotBound *out) {
    if (!out) {
        return false;
    }
    *out = (kraftSnapshotBound){0};
    if (!state || !state->self) {
        return false;
    }

    /* NEVER INSIDE AN OPEN JOINT ROUND: the bound carries ONE
     * configuration, and every round open on this state starts at or
     * below its tail. */
    if (state->jointConsensusStartIndex != 0 ||
        state->jointConsensusEndIndex != 0) {
        return false;
    }

    /* THE CUT IS THE LOG'S LAST ENTRY, as the Election Restriction reads
     * it (kraftStateReadLastLogEntry: the body's tail, or the bound where
     * the body does not pass it).  A seat at it advertises exactly the
     * (index, term) the log did, so every vote it grants or refuses is
     * the vote the log would have — Leader Completeness holds over the
     * entries it no longer stores, acknowledged or not (Log Matching: a
     * candidate holding (index, term) holds the prefix beneath it).  A
     * FAILED tail read refuses the capture before the recorded bound is
     * consulted: a failure would otherwise capture the old bound as a
     * SEAT over a tail never read. */
    kraftRpcUniqueIndex tail = 0;
    kraftTerm tailTerm = 0;
    if (kraftStateReadLastLogEntry(state, &tail, &tailTerm) != KVIDX_OK) {
        return false;
    }

    /* THE BOUND NEVER REGRESSES: a standing bound at the tail (an empty
     * body) answers from its own record, as a SEAT. */
    if (boundCopyRecorded_(state, out)) {
        if ((uint64_t)out->index >= (uint64_t)tail) {
            out->shape = KRAFT_BOUND_SHAPE_SEAT;
            out->digest = 0; /* a SEAT states no position */
            kraftStateBoundStampAcknowledged(state, out);
            return true;
        }
        kraftSnapshotBoundRelease(out);
    }
    if (tail == 0) {
        return false; /* an empty log: nothing to keep */
    }

    kraftViewConfigEpoch epoch = {0};
    uint64_t epochDigest = 0;
    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    if (!boundConfigAt_(state, (uint64_t)tail, (uint64_t)tail, &epoch,
                        &epochDigest, &payload, &payloadLen)) {
        return false;
    }
    out->index = tail;
    out->term = tailTerm;
    out->epoch = epoch;
    out->epochDigest = epochDigest;
    out->config = payload;
    out->configLen = payloadLen;
    out->shape = KRAFT_BOUND_SHAPE_SEAT;
    kraftStateBoundStampAcknowledged(state, out);
    return true;
}

bool kraftStateCutCapture(kraftState *state, const kraftRpcUniqueIndex cut,
                          kraftSnapshotBound *out) {
    if (!out) {
        return false;
    }
    *out = (kraftSnapshotBound){0};
    if (!state || !state->self || cut == 0) {
        return false;
    }

    /* [S] THE CUT SITS ON A COMMITTED, APPLIED INDEX — never raised to
     * anything above (the forget's END raise is the forget's alone): an
     * entry at or below the cut is on every future leader's log, and its
     * effect is in this member's store. */
    if (cut > kraftStateCommitIndexRelaxed(state) ||
        cut > kraftStateLastAppliedRelaxed(state)) {
        return false;
    }

    /* THE BOUND NEVER REGRESSES: a cut at or below the standing bound has
     * nothing to say. */
    pthread_mutex_lock(&state->logReadLock);
    const uint64_t standing = (uint64_t)state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    if ((uint64_t)cut <= standing) {
        return false;
    }

    /* NEVER INSIDE AN OPEN JOINT ROUND.  The bound carries ONE
     * configuration; a round that spans the cut has two, and a member
     * starting from either alone would count the wrong quorums.  The cut
     * waits for the round to commit or be undone, which is finite. */
    const kraftRpcUniqueIndex roundStart =
        state->jointConsensusStartIndex
            ? state->jointConsensusStartIndex
            : (state->jointConsensusEndIndex
                   ? state->jointConsensusEndRoundStart
                   : 0);
    if (roundStart != 0 && roundStart <= cut) {
        return false;
    }

    uint64_t cutTerm = 0;
    uint64_t cutCmd = 0;
    if (boundRowReadScalars_(state, (uint64_t)cut, &cutTerm, &cutCmd) !=
        KVIDX_OK) {
        return false;
    }
    /* PD-5, THE CUT STATES ITS OWN CHAIN'S VALUE: the published vector's
     * digest at `cut`, which `cut` <= applied puts inside (bound, tail],
     * so it is the chain folded from the standing bound's stated seed.  A
     * vector that names another term there has drifted from the rows it
     * must equal (PD-1): no cut is taken over it.  An unfolded vector
     * states no digest (0), which no durable home accepts for a CUT. */
    kraftTerm chainTerm = 0;
    uint64_t chainDigest = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError position =
        kraftLogReadPositionAtLocked(state, cut, &chainTerm, &chainDigest);
    pthread_mutex_unlock(&state->logReadLock);
    if (kvidxReadFailed(position)) {
        return false; /* the cut's own position was not read: no cut */
    }
    const bool named = position == KVIDX_OK;
    if (named && chainTerm != (kraftTerm)cutTerm) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": a cut at %" PRIu64 " was asked over a chain vector "
                     "naming term %" PRIu64 " where the row holds %" PRIu64
                     " — REFUSED, the vector is not the chain of the rows\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)cut,
                     (uint64_t)chainTerm, cutTerm);
        return false;
    }
    kraftViewConfigEpoch epoch = {0};
    uint64_t epochDigest = 0;
    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    if (!boundConfigAt_(state, (uint64_t)cut,
                        configWalkFrom_(state, (uint64_t)cut), &epoch,
                        &epochDigest, &payload, &payloadLen)) {
        return false;
    }

    out->index = cut;
    out->term = (kraftTerm)cutTerm;
    out->epoch = epoch;
    out->epochDigest = epochDigest;
    out->config = payload;
    out->configLen = payloadLen;
    out->shape = KRAFT_BOUND_SHAPE_CUT;
    out->digest = named ? chainDigest : 0;
    return true;
}

/* THE ADMISSIBLE CUT FLOOR AT OR BELOW `hi` (contract in rpc.h): the
 * greatest x in (bound, hi] at which a CUT names ONE whole
 * configuration — never inside a joint round, open or closed — or the
 * standing bound when no such x exists.  The two round readings the
 * capture above refuses on, walked instead of refused:
 *   - an OPEN round starting at s admits nothing at or above s (the
 *     capture's "never inside an open joint round" arm), so x <- s - 1;
 *   - a position whose governing configuration row is a
 *     JOINT_CONSENSUS_START at s is inside that round whether or not the
 *     round has since closed (boundConfigAt_: the configuration in effect
 *     there is the joint pair, which no bound carries), so x <- s - 1.
 * Each step lowers x past a START, and a START's own position is never
 * revisited, so the walk ends at an admissible x or at the bound.  Each
 * walk starts at the state's last configuration entry where that is proved
 * (configWalkFrom_), so with no round since the bound no row is read.  Read
 * on the state's owner (the round fields are owner-written). */
kraftRpcUniqueIndex kraftStateCutFloorAtOrBelow(kraftState *state,
                                                const kraftRpcUniqueIndex hi) {
    if (!state || !state->self) {
        return 0;
    }
    pthread_mutex_lock(&state->logReadLock);
    const uint64_t bound = (uint64_t)state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    const uint64_t openStart =
        state->jointConsensusStartIndex
            ? (uint64_t)state->jointConsensusStartIndex
            : (state->jointConsensusEndIndex
                   ? (uint64_t)state->jointConsensusEndRoundStart
                   : 0);
    uint64_t x = (uint64_t)hi;
    while (x > bound) {
        if (openStart != 0 && openStart <= x) {
            x = openStart - 1;
            continue;
        }
        uint64_t rowIdx = 0;
        uint64_t rowTerm = 0;
        uint64_t rowCmd = 0;
        const kvidxError walk = boundReadLastConfigRowAtOrBelow_(
            state, configWalkFrom_(state, x), &rowIdx, &rowTerm, &rowCmd);
        if (kvidxReadFailed(walk)) {
            /* Whether a round spans x is unknown: the floor is the
             * standing bound, so no cut is placed over a read never made
             * (never inside a round, CLOSED included). */
            return (kraftRpcUniqueIndex)bound;
        }
        if (walk == KVIDX_OK &&
            rowCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
            x = rowIdx - 1;
            continue;
        }
        return (kraftRpcUniqueIndex)x;
    }
    return (kraftRpcUniqueIndex)bound;
}

/* The bounded log's counters (contracts in kraft.h).  Process-wide;
 * moved only by the truncation below and the install section. */
static _Atomic uint64_t g_kraft_install_shipped;
static _Atomic uint64_t g_kraft_install_applied;
static _Atomic uint64_t g_kraft_install_refused;
static _Atomic uint64_t g_kraft_log_truncations;
static _Atomic uint64_t g_kraft_log_truncated_entries;
static _Atomic uint64_t g_kraft_log_truncate_refused;
static _Atomic uint64_t g_kraft_log_cut_above_floor;

void kraftNoteInstallShipped(void) {
    atomic_fetch_add_explicit(&g_kraft_install_shipped, 1,
                              memory_order_relaxed);
}

uint64_t kraftInstallShippedTotal(void) {
    return atomic_load_explicit(&g_kraft_install_shipped, memory_order_relaxed);
}

uint64_t kraftInstallAppliedTotal(void) {
    return atomic_load_explicit(&g_kraft_install_applied, memory_order_relaxed);
}

uint64_t kraftInstallRefusedTotal(void) {
    return atomic_load_explicit(&g_kraft_install_refused, memory_order_relaxed);
}

uint64_t kraftLogTruncationsTotal(void) {
    return atomic_load_explicit(&g_kraft_log_truncations, memory_order_relaxed);
}

uint64_t kraftLogTruncatedEntriesTotal(void) {
    return atomic_load_explicit(&g_kraft_log_truncated_entries,
                                memory_order_relaxed);
}

uint64_t kraftLogTruncateRefusedTotal(void) {
    return atomic_load_explicit(&g_kraft_log_truncate_refused,
                                memory_order_relaxed);
}

uint64_t kraftLogCutAboveFloorTotal(void) {
    return atomic_load_explicit(&g_kraft_log_cut_above_floor,
                                memory_order_relaxed);
}

/* Is `b` a bound value at all: a non-zero index, a configuration that
 * fits a fold, an epoch at or below the index, and a shape. */
static bool boundValueWellFormed_(const kraftSnapshotBound *b) {
    return b && b->index != 0 && b->config && b->configLen != 0 &&
           b->configLen <= UINT32_MAX && b->epoch.index != 0 &&
           b->epoch.index <= b->index &&
           (b->shape == KRAFT_BOUND_SHAPE_SEAT ||
            b->shape == KRAFT_BOUND_SHAPE_CUT);
}

/* SEAT THE BOUND IN MEMORY AND FOLD ITS CONFIGURATION — the one body both
 * shapes' seats share.  THE BOUND FIRST, the configuration second: from
 * the instant the configuration names members, the vote-currency floor
 * already stands, so no reader meets the view without its floor.  THE
 * ONE WHOLE FOLD: the named members replace the baseline and the view
 * epoch becomes the bound's (term, index), so the state declares the
 * epoch every member that folded that entry declares.  Raises NO
 * applied, commit or materialized index.  The fold reads the record's
 * own bytes; the record keeps them.  False — the prior bound restored,
 * nothing kept — when the whole fold's verdict is false (refused by name
 * at its arm); the refused fold leaves its emptied baseline and moved
 * epoch, which every caller then refuses by name (NOT_SEATED). */
static bool boundSeatAndFold_(kraftState *state, const kraftSnapshotBound *b) {
    uint8_t *record = zmalloc(b->configLen);
    if (!record) {
        return false;
    }
    memcpy(record, b->config, b->configLen);

    /* A SEAT states no position; a CUT states its record's digest. */
    const uint64_t digest = b->shape == KRAFT_BOUND_SHAPE_CUT ? b->digest : 0;
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex priorIndex = state->snapshot.lastIncludedIndex;
    const kraftTerm priorTerm = state->snapshot.lastIncludedTerm;
    const uint64_t priorDigest = state->snapshot.lastIncludedDigest;
    const kraftSnapshotBoundShape priorShape = state->snapshot.boundShape;
    state->snapshot.lastIncludedIndex = b->index;
    state->snapshot.lastIncludedTerm = b->term;
    state->snapshot.lastIncludedDigest = digest;
    state->snapshot.boundShape = b->shape;
    kraftStateSnapshotBoundPublish(state);
    pthread_mutex_unlock(&state->logReadLock);

    const bool folded = configWholeFold_(
        state, b->epoch.index, b->epoch.term, b->epochDigest,
        /*overridesOpenRound=*/false, record, (uint32_t)b->configLen);
    pthread_mutex_lock(&state->logReadLock);
    if (!folded) {
        state->snapshot.lastIncludedIndex = priorIndex;
        state->snapshot.lastIncludedTerm = priorTerm;
        state->snapshot.lastIncludedDigest = priorDigest;
        state->snapshot.boundShape = priorShape;
        kraftStateSnapshotBoundPublish(state);
        pthread_mutex_unlock(&state->logReadLock);
        zfree(record);
        return false;
    }
    zfree(state->snapshot.boundConfig);
    state->snapshot.boundConfig = record;
    state->snapshot.boundConfigLen = b->configLen;
    state->snapshot.boundEpoch = b->epoch;
    state->snapshot.boundEpochDigest = b->epochDigest;
    /* THE CHAIN SEEDED AT THE SEATED BOUND, in the hold that seats it: a
     * body above the bound is owed the boot fold (kraftStateLogChainRestore),
     * so the vector answers nothing for it until the fold runs. */
    chainResetLocked_(state, b->index, digest);
    pthread_mutex_unlock(&state->logReadLock);
    /* THE ACKNOWLEDGED FLOOR the value carries stands on the seated state
     * (kraftSnapshotBound.ackIndex), outside the read lock: its raise is a
     * membership section. */
    kraftStateAcknowledgedFloorRaise(state, b->ackIndex, b->ackTerm);
    return true;
}

bool kraftStateSeatAtBound(kraftState *state, const kraftSnapshotBound *b) {
    if (!state || !state->self || !boundValueWellFormed_(b) ||
        b->shape != KRAFT_BOUND_SHAPE_SEAT) {
        return false;
    }

    /* NEVER OVER A BODY THAT REACHES THE BOUND.  The stop between the
     * bound's durable write and the body's removal is judged by the boot
     * restore before it calls this (boundSeatSeat_: a body holding index
     * 1 wins, one without it is removed first), so a caller that still
     * holds such a body seats nothing. */
    uint64_t maxIdx = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    pthread_mutex_unlock(&state->logReadLock);
    if (kvidxReadFailed(maxRead)) {
        /* Whether a body reaches the bound is unknown: no seat over a
         * body never read. */
        return false;
    }
    const bool haveMax = maxRead == KVIDX_OK;
    if (haveMax && maxIdx >= (uint64_t)b->index) {
        return false;
    }
    if (kraftOperatingUnderJointConsensusAny(state)) {
        return false; /* a seat is placed before anything opened a round */
    }

    /* The store is empty: nothing is applied, so no frontier moves, and
     * the seat refuses every AppendEntries until an install at or above
     * its bound turns it into a CUT (rpcFollower.c). */
    if (!boundSeatAndFold_(state, b)) {
        return false;
    }
    kraftLogLine(
        "[KRAFT-MEMBERSHIP] group=%" PRIu64 " node=%" PRIu64
        " seated at its snapshot bound (%" PRIu64 ",%" PRIu64
        ") epoch=(%" PRIu64 ",%" PRIu64 ") over a body ending at %" PRIu64 "\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)b->index, (uint64_t)b->term, (uint64_t)b->epoch.term,
        (uint64_t)b->epoch.index, haveMax ? maxIdx : 0);
    return true;
}

/* THE CUT SHAPE'S SEAT, at boot (L4's CUT arm).  The record is the log's
 * start: the body is empty or begins at `index + 1`, and the store the
 * caller attests holds the fold through at least `index`.
 *
 *   - store floor below the bound           → NOT_SEATED: the prefix the
 *     bound says is gone is not in the store either (a hole between the
 *     store and the log).
 *   - body holds `index` at the bound's term → the truncation's crash
 *     window (the record was written and the prefix delete had not run):
 *     the bound is seated and the delete COMPLETED here.
 *   - THE INSTALL'S CRASH SHAPE: body non-empty and NOT holding the
 *     bound's pair — it holds `index` at another term, or it ends below
 *     `index` — over a store floor at or above it: the install's crash
 *     window (kraftStateInstallComplete makes the CUT bound durable, THEN
 *     removes the whole body), or the same shape a refused body removal
 *     left live.  The install is COMPLETED here: the whole body removed
 *     through the door, then the bound seated.  Unambiguous: a truncation
 *     captures its bound FROM its body (kraftStateCutCapture reads the
 *     pair at cut <= lastApplied) and deletes its prefix in ascending
 *     batches whose last removes `cut` itself, so its every crash point
 *     leaves the pair in the body or nothing at or below it; an entry at
 *     or below the commit index is never rewritten at another term; and
 *     an install is taken only by a state that does NOT hold the pair
 *     (the receive step answers INSTALL_OK at once to one that does).
 *     Loses no committed entry: entries at or below `index` are in the
 *     store (its floor, synced before the bound); an entry above it in a
 *     body that does not hold the pair is uncommitted (Log Matching:
 *     agreement at a committed index above would imply agreement at
 *     `index`).  The node's last entry becomes the committed pair, so its
 *     votes are the completed install's.  Removed BEFORE the seat and
 *     before the boot's membership fold reads the body, so no
 *     configuration transition of the removed rows needs reverting.  A
 *     refused removal keeps the shape and refuses the boot by name.
 *   - body holds rows below `index` and above it but not `index`, or
 *     begins above `index + 1` → NOT_SEATED: a hole between the bound
 *     and the body.
 *   - otherwise                              → CUT_SEATED.
 * Every NOT_SEATED is announced on the integrity channel. */
static kraftBoundRestore boundSeatCut_(kraftState *state,
                                       const kraftSnapshotBound *b,
                                       const kraftRpcUniqueIndex storeFloor) {
    const char *why = NULL;
    uint64_t atTerm = 0;
    uint64_t atCmd = 0;
    const uint8_t *atData = NULL;
    size_t atLen = 0;
    uint64_t maxIdx = 0;
    kraftRpcUniqueIndex belowIdx = 0;
    kraftTerm belowTerm = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError at = kvidxRead(KRAFT_ENTRIES(state), (uint64_t)b->index,
                                    &atTerm, &atCmd, &atData, &atLen);
    const kvidxError below =
        kvidxReadPrev(KRAFT_ENTRIES(state), (uint64_t)b->index, &belowIdx,
                      &belowTerm, NULL, NULL, NULL);
    const kvidxError max = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    const kvidxError next =
        kvidxReadExists(KRAFT_ENTRIES(state), (uint64_t)b->index + 1);
    pthread_mutex_unlock(&state->logReadLock);

    /* THE FOUR READS DECIDE THE VERDICT AND, ON THE INSTALL'S SHAPE, A
     * BODY REMOVAL: a failed one decides nothing — UNREADABLE, the boot
     * refuses by name, and no row is removed on a read never made. */
    const kvidxError failed = kvidxReadFailed(at)      ? at
                              : kvidxReadFailed(below) ? below
                              : kvidxReadFailed(max)   ? max
                              : kvidxReadFailed(next)  ? next
                                                       : KVIDX_OK;
    if (failed != KVIDX_OK) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": CUT bound (%" PRIu64 ",%" PRIu64
                     ") UNREADABLE: the body's reads at the bound failed "
                     "(%s); nothing removed, nothing seated\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)b->index,
                     (uint64_t)b->term, kvidxErrorString(failed));
        return KRAFT_BOUND_RESTORE_UNREADABLE;
    }
    const bool haveAt = at == KVIDX_OK;
    const bool haveBelow = below == KVIDX_OK;
    const bool haveMax = max == KVIDX_OK;
    const bool haveNext = next == KVIDX_OK;

    /* THE INSTALL'S CRASH SHAPE (the docblock): a non-empty body that does
     * not hold the bound's pair — the index at another term, or a body
     * ending below it — over a store floor that covers the bound. */
    const bool installShape =
        storeFloor >= b->index &&
        ((haveAt && (kraftTerm)atTerm != b->term) ||
         (!haveAt && haveBelow && haveMax && maxIdx < (uint64_t)b->index));
    bool installCompleted = false;
    if (storeFloor < b->index) {
        why = "the store's floor is below the bound — a hole between the "
              "store and the log";
    } else if (installShape) {
        if (kraftOperatingUnderJointConsensusAny(state)) {
            why = "a joint round is already open on the state";
        } else {
            kraftSubmitRefusal bodyWhy = KRAFT_SUBMIT_REFUSAL_NONE;
            if (!kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_FROM, 1,
                                       &bodyWhy)) {
                kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                             ": completing the interrupted install at (%" PRIu64
                             ",%" PRIu64 ") failed (%s): the body stays\n",
                             (uint64_t)(uintptr_t)state->userData,
                             (uint64_t)state->self->nodeId, (uint64_t)b->index,
                             (uint64_t)b->term,
                             kraftSubmitRefusalName(bodyWhy));
                why = "the interrupted install's body removal was refused";
            } else {
                installCompleted = true;
            }
        }
    } else if (!haveAt && haveBelow) {
        why = "the body holds rows below and above the bound but not the "
              "bound — a hole at the bound";
    } else if (haveMax && maxIdx > (uint64_t)b->index && !haveNext) {
        why = "the body begins above the bound's successor — a hole "
              "between the bound and the log";
    } else if (kraftOperatingUnderJointConsensusAny(state)) {
        why = "a joint round is already open on the state";
    }
    if (why) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": CUT bound (%" PRIu64 ",%" PRIu64
                     ") NOT SEATED: %s (store floor %" PRIu64
                     ", body max %" PRIu64 ")\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)b->index,
                     (uint64_t)b->term, why, (uint64_t)storeFloor,
                     haveMax ? maxIdx : 0);
        return KRAFT_BOUND_RESTORE_NOT_SEATED;
    }

    if (!boundSeatAndFold_(state, b)) {
        return KRAFT_BOUND_RESTORE_NOT_SEATED;
    }
    if (haveAt && !installCompleted) {
        /* THE INTERRUPTED TRUNCATION, COMPLETED, through the door: the
         * delete is its own transaction, so it can never ride one another
         * holder stands on this log.  The bound and the store both cover
         * the prefix, so its rows are redundant; a refused or failed
         * delete removes nothing, and the rows it leaves are ones the
         * bound's readers never consult (every one prefers the bound at
         * or below it) and the next truncation's first batch removes. */
        kraftSubmitRefusal cutWhy = KRAFT_SUBMIT_REFUSAL_NONE;
        if (!kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_THROUGH, b->index,
                                   &cutWhy)) {
            kraftLogLine("[KRAFT-LOG] group=%" PRIu64 " node=%" PRIu64
                         ": completing the cut at %" PRIu64
                         " failed (%s); the covered rows stay until the next "
                         "truncation\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)state->self->nodeId, (uint64_t)b->index,
                         kraftSubmitRefusalName(cutWhy));
        }
    }
    kraftLogLine(
        "[KRAFT-LOG] group=%" PRIu64 " node=%" PRIu64
        " seated at its CUT bound (%" PRIu64 ",%" PRIu64 ") epoch=(%" PRIu64
        ",%" PRIu64 ") store floor %" PRIu64 " — the log starts at %" PRIu64
        "%s\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)b->index, (uint64_t)b->term, (uint64_t)b->epoch.term,
        (uint64_t)b->epoch.index, (uint64_t)storeFloor, (uint64_t)b->index + 1,
        installCompleted ? " (an interrupted install completed)"
        : haveAt         ? " (an interrupted cut completed)"
                         : "");
    return KRAFT_BOUND_RESTORE_CUT_SEATED;
}

/* THE SEAT SHAPE'S SEAT, at boot (the restore's SEAT arm).  A SEAT record
 * is written BEFORE its writer removes the body it summarises (kraft.h,
 * saveSnapshotBound), so a stop between the two leaves the record beside
 * that body.  What decides is whether the body stands as a log without
 * the record:
 *   - the body holds index 1 → LOG_WINS, wherever it ends: a log whole
 *     from index 1 folds with no record beneath it and is what this node
 *     acknowledged — a boot may have served it since, and a leader may
 *     have trimmed it below the record — so the record is never seated
 *     over it.  Nothing moves; the boot fold reads the body.  The record
 *     stays unread until a writer replaces it, and every removal of
 *     index 1 writes its own record first.
 *   - the body is empty → seated (kraftStateSeatAtBound).
 *   - THE REMOVAL'S CRASH SHAPE: a body that holds rows and NOT index 1.
 *     No record covers its prefix (this SEAT replaced the one that did),
 *     so no fold can read it and no boot ran on it: a seat takes no
 *     entry, and every removal of a prefix writes its record first, under
 *     this same key.  The removal is COMPLETED here — the whole body
 *     through the door, one transaction — and the state seated at the
 *     record, the state the writer's removal leads to.  A refused removal
 *     keeps the shape and refuses the boot by name (NOT_SEATED); the next
 *     boot completes it.
 * A read that failed decides nothing: UNREADABLE, nothing removed.  Every
 * UNREADABLE and NOT_SEATED is announced on the integrity channel. */
static kraftBoundRestore boundSeatSeat_(kraftState *state,
                                        const kraftSnapshotBound *b) {
    uint64_t maxIdx = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError max = kvidxReadMaxKey(KRAFT_ENTRIES(state), &maxIdx);
    const kvidxError first = kvidxReadExists(KRAFT_ENTRIES(state), 1);
    pthread_mutex_unlock(&state->logReadLock);
    const kvidxError failed = kvidxReadFailed(max)     ? max
                              : kvidxReadFailed(first) ? first
                                                       : KVIDX_OK;
    if (failed != KVIDX_OK) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": SEAT bound (%" PRIu64 ",%" PRIu64
                     ") UNREADABLE: the body's reads failed (%s); nothing "
                     "removed, nothing seated\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)b->index,
                     (uint64_t)b->term, kvidxErrorString(failed));
        return KRAFT_BOUND_RESTORE_UNREADABLE;
    }
    if (first == KVIDX_OK) {
        return KRAFT_BOUND_RESTORE_LOG_WINS;
    }
    if (max == KVIDX_OK) {
        kraftSubmitRefusal why = KRAFT_SUBMIT_REFUSAL_NONE;
        if (!kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_FROM, 1, &why)) {
            kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                         ": SEAT bound (%" PRIu64 ",%" PRIu64
                         ") NOT SEATED: completing the interrupted removal "
                         "of a body through %" PRIu64
                         " that does not hold index 1 was refused (%s); the "
                         "body stays\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)state->self->nodeId, (uint64_t)b->index,
                         (uint64_t)b->term, maxIdx,
                         kraftSubmitRefusalName(why));
            return KRAFT_BOUND_RESTORE_NOT_SEATED;
        }
        kraftLogLine(
            "[KRAFT-LOG] group=%" PRIu64 " node=%" PRIu64
            ": the interrupted removal of a body through %" PRIu64
            " beside its SEAT bound (%" PRIu64 ",%" PRIu64 ") completed\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            maxIdx, (uint64_t)b->index, (uint64_t)b->term);
    }
    if (!kraftStateSeatAtBound(state, b)) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": SEAT bound (%" PRIu64 ",%" PRIu64
                     ") NOT SEATED over an empty body: the seat refused it "
                     "(its read of the body failed, a round is open, or its "
                     "configuration did not fold, named at its arm)\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)b->index,
                     (uint64_t)b->term);
        return KRAFT_BOUND_RESTORE_NOT_SEATED;
    }
    return KRAFT_BOUND_RESTORE_SEATED;
}

void kraftStateBoundStampAcknowledged(kraftState *state,
                                      kraftSnapshotBound *b) {
    if (!state || !b) {
        return;
    }
    kraftRpcUniqueIndex index = state->ackFloorIndex;
    kraftTerm term = state->ackFloorTerm;
    /* A REBUILD'S OWN FLOOR: (d - 1, u) below the least divergence d its
     * record names.  Every entry this log holds below d is its leader's
     * (the disposition meets d first, rpcFollower.c), and an
     * acknowledgement of any of them may have carried an earlier leader's
     * commit; u is the term this log names at d - 1 (an entry, or its CUT
     * bound), else the contradicted entry's own term, which no position
     * this log holds below d exceeds. */
    const kraftRpcUniqueIndex d = state->committedConflictRecordDivergence;
    if (d > 1 && kraftStateCommittedConflictLatchAcquire(state) ==
                     KRAFT_COMMITTED_CONFLICT_REBUILD) {
        kraftTerm below = 0;
        if (kraftStateReadLogChainPositionAt(state, d - 1, &below, NULL) !=
                KVIDX_OK ||
            below == 0) {
            below = state->committedConflictRecordStoredTerm;
        }
        if (d - 1 > index) {
            index = d - 1;
        }
        if (below > term) {
            term = below;
        }
    }
    if (b->ackIndex > index) {
        index = b->ackIndex;
    }
    if (b->ackTerm > term) {
        term = b->ackTerm;
    }
    /* Nothing to carry, or the bound's own position holds it already as
     * the log's last entry (§5.4.1). */
    if (index == 0 || term == 0 ||
        rpcLogPairAtLeast_(b->index, b->term, index, term)) {
        return;
    }
    b->ackIndex = index;
    b->ackTerm = term;
}

void kraftStateHoldsEndWhereReached(kraftState *state) {
    if (!state || (state->heldIndex == 0 && state->ackFloorIndex == 0)) {
        return;
    }
    bool endHeld = false;
    bool endFloor = false;
    pthread_mutex_lock(&state->logReadLock);
    if (state->heldIndex != 0 && state->heldTerm != 0 &&
        state->heldDigest != 0) {
        const kraftLogPositionVerdict at = kraftLogPositionLocked(
            state, state->heldIndex, state->heldTerm, state->heldDigest);
        endHeld =
            at == KRAFT_LOG_POSITION_HELD || at == KRAFT_LOG_POSITION_COVERED;
    }
    if (state->ackFloorIndex != 0) {
        /* ANY ENTRY AT THE INDEX, or a CUT bound over it: a digest of 0
         * asks the pair alone, so the verdict names the log's reach. */
        const kraftLogPositionVerdict at = kraftLogPositionLocked(
            state, state->ackFloorIndex, state->ackFloorTerm, 0);
        endFloor = at != KRAFT_LOG_POSITION_NOT_HELD &&
                   at != KRAFT_LOG_POSITION_UNREAD;
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (!endHeld && !endFloor) {
        return;
    }
    const kraftRpcUniqueIndex heldEnded = endHeld ? state->heldIndex : 0;
    const kraftRpcUniqueIndex floorEnded = endFloor ? state->ackFloorIndex : 0;
    kraftMembershipMutateBegin(state);
    if (endHeld) {
        state->heldIndex = 0;
        state->heldTerm = 0;
        state->heldDigest = 0;
    }
    if (endFloor) {
        state->ackFloorIndex = 0;
        state->ackFloorTerm = 0;
    }
    state->heldDenialTerm = 0;
    /* Nothing else is written: the exit's re-derivation raises the flag
     * where the other conjuncts allow. */
    kraftMembershipMutateEnd(state);
    kraftLogLine(
        "[KRAFT] HELD POSITION ENDED group=%" PRIu64 " node=%" PRIu64
        ": this log reaches the held index %" PRIu64
        " and the acknowledged index %" PRIu64 " (0: not ended here)\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)heldEnded, (uint64_t)floorEnded);
}

/* THE BOUND'S ONE WRITE.  `ordered`: the cut's (kraft.h,
 * orderSnapshotBound), whose rows go next and which no other node is told
 * of; else on the device when it returns true. */
static bool boundRecord_(kraftState *state, const kraftSnapshotBound *b,
                         const bool ordered) {
    if (!state || !boundValueWellFormed_(b)) {
        return false;
    }
    /* No durable home: refuse, so the caller keeps the body the bound
     * would have replaced. */
    if (!state->internals.persistState.saveSnapshotBound) {
        return false;
    }
    /* THE RECORD CARRIES THE ACKNOWLEDGED FLOOR
     * (kraftStateBoundStampAcknowledged), stamped on a copy: the caller's
     * value stays the caller's. */
    kraftSnapshotBound stamped = *b;
    kraftStateBoundStampAcknowledged(state, &stamped);
    return ordered && state->internals.persistState.orderSnapshotBound
               ? state->internals.persistState.orderSnapshotBound(state,
                                                                  &stamped)
               : state->internals.persistState.saveSnapshotBound(state,
                                                                 &stamped);
}

bool kraftStatePersistSnapshotBound(kraftState *state,
                                    const kraftSnapshotBound *b) {
    return boundRecord_(state, b, /*ordered=*/false);
}

kraftBoundRestore
kraftStateRestoreSnapshotBound(kraftState *state,
                               const kraftRpcUniqueIndex storeFloor,
                               kraftSnapshotBound *seen) {
    if (seen) {
        *seen = (kraftSnapshotBound){0};
    }
    if (!state || !state->self) {
        return KRAFT_BOUND_RESTORE_UNREADABLE;
    }
    if (!state->internals.persistState.loadSnapshotBound) {
        return KRAFT_BOUND_RESTORE_ABSENT;
    }
    kraftSnapshotBound b = {0};
    bool present = false;
    if (!state->internals.persistState.loadSnapshotBound(state, &b, &present)) {
        kraftSnapshotBoundRelease(&b);
        return KRAFT_BOUND_RESTORE_UNREADABLE;
    }
    if (!present) {
        kraftSnapshotBoundRelease(&b);
        return KRAFT_BOUND_RESTORE_ABSENT;
    }

    kraftBoundRestore outcome;
    if (!boundValueWellFormed_(&b)) {
        /* A record without a shape, or with a configuration no fold can
         * take, is a record this node wrote and cannot read. */
        outcome = KRAFT_BOUND_RESTORE_UNREADABLE;
    } else if (b.shape == KRAFT_BOUND_SHAPE_CUT) {
        outcome = boundSeatCut_(state, &b, storeFloor);
    } else {
        outcome = boundSeatSeat_(state, &b);
    }
    if (seen) {
        *seen = b; /* the caller releases it */
    } else {
        kraftSnapshotBoundRelease(&b);
    }
    return outcome;
}

/* A DURABLE LOG'S REFUSAL at RESUME, named on the integrity channel. */
static void rpcResumeDurableRefused_(const kraftState *state,
                                     const kraftRpcUniqueIndex index,
                                     const kraftTerm term,
                                     const kraftRpcUniqueIndex extent,
                                     const char *why) {
    kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                 ": RESUME REFUSED — the store attests (%" PRIu64 ",%" PRIu64
                 ") and this log, whose every append is durable before it is "
                 "acknowledged, %s (its extent %" PRIu64 "): the log or the "
                 "store is not this node's history; nothing is moved\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId, (uint64_t)index, (uint64_t)term,
                 why, (uint64_t)extent);
}

kraftBootResume kraftStateResumeAtAttested(kraftState *state,
                                           const kraftRpcUniqueIndex index,
                                           const kraftTerm term,
                                           const uint64_t digest,
                                           const kraftLogDurability durability,
                                           kraftRpcUniqueIndex *outExtent) {
    if (outExtent) {
        *outExtent = 0;
    }
    /* AN INDEX ALONE ATTESTS A FLOOR AND NOTHING ELSE: BOUND judged it. */
    if (!state || !state->self || index == 0 || term == 0 || digest == 0) {
        return KRAFT_BOOT_RESUME_NONE;
    }

    /* THE LOG'S EXTENT: the body's last index, or the CUT bound where the
     * body does not pass it (a SEAT names no entry). */
    uint64_t bodyMax = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &bodyMax);
    const kraftRpcUniqueIndex bound =
        state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT
            ? state->snapshot.lastIncludedIndex
            : 0;
    pthread_mutex_unlock(&state->logReadLock);
    if (kvidxReadFailed(maxRead)) {
        return KRAFT_BOOT_RESUME_UNREADABLE;
    }
    const bool haveBody = maxRead == KVIDX_OK;
    const kraftRpcUniqueIndex extent =
        haveBody && (kraftRpcUniqueIndex)bodyMax > bound
            ? (kraftRpcUniqueIndex)bodyMax
            : bound;
    if (outExtent) {
        *outExtent = extent;
    }

    /* A DURABLE LOG NEVER ENDS BELOW WHAT ITS STORE APPLIED: the store
     * applies an entry only after the log appended it durably, and no
     * compaction or install shortens a log below its store's floor.  An
     * extent below the attested index is a log replaced or truncated
     * outside the library, or a store from another history: refused by
     * name, nothing moved. */
    if (index > extent && durability == KRAFT_LOG_DURABLE) {
        rpcResumeDurableRefused_(state, index, term, extent,
                                 "ends below that index");
        return KRAFT_BOOT_RESUME_DURABLE_BELOW;
    }
    kraftBootResume verdict = KRAFT_BOOT_RESUME_ABOVE;
    if (index <= extent) {
        /* THE POSITION PREDICATE (kraftLogPositionLocked) judges the
         * attested position against the log, the CUT bound by its pure
         * arm: the compare the follower's two CUT arms make. */
        pthread_mutex_lock(&state->logReadLock);
        const kraftLogPositionVerdict position =
            kraftLogPositionLocked(state, index, term, digest);
        pthread_mutex_unlock(&state->logReadLock);
        switch (position) {
        case KRAFT_LOG_POSITION_UNREAD:
            return KRAFT_BOOT_RESUME_UNREADABLE;
        case KRAFT_LOG_POSITION_HELD:
            return KRAFT_BOOT_RESUME_NONE; /* the log names the position */
        case KRAFT_LOG_POSITION_PAIR_ONLY:
            /* The log states no digest there (an unfolded chain, a bound
             * recorded before its digest): its pair names the position,
             * the meaning RESUME gave it before the verdict split. */
            return KRAFT_BOOT_RESUME_NONE;
        case KRAFT_LOG_POSITION_COVERED:
            return KRAFT_BOOT_RESUME_NONE; /* below the bound: BOUND judged */
        case KRAFT_LOG_POSITION_NOT_HELD:
            /* An index the extent covers that the log does not name: a
             * hole no attested position can be judged against. */
            return KRAFT_BOOT_RESUME_CONTRADICTS;
        case KRAFT_LOG_POSITION_DIGEST_DIFFERS:
            /* The same term over another prefix: two leaders of one term
             * (premise (b) broke); no copy is provably the group's. */
            return KRAFT_BOOT_RESUME_CONTRADICTS;
        case KRAFT_LOG_POSITION_OTHER_TERM:
            break;
        }
        /* ANOTHER TERM AT THE CUT BOUND contradicts: the bound was written
         * durable at an index this store applied.  ANOTHER TERM INSIDE THE
         * BODY, lower or higher: on a DURABLE log the applied entry was
         * durable before its apply and a log never replaces an entry at or
         * below its seeded commit, so another entry there is a log or a
         * store from another history (a higher term is no overwrite such a
         * log could have lost) — refused by name, nothing moved.  On a
         * NOT_DURABLE log it is a truncation this log lost: an install
         * replaces log and store whole, so an entry at the attested index
         * other than the applied one predates the store's apply, and every
         * entry from it on is uncommitted, whatever its term. */
        if (index <= bound) {
            return KRAFT_BOOT_RESUME_CONTRADICTS;
        }
        if (durability == KRAFT_LOG_DURABLE) {
            rpcResumeDurableRefused_(state, index, term, extent,
                                     "names that index at another term");
            return KRAFT_BOOT_RESUME_DURABLE_OTHER_TERM;
        }
        verdict = KRAFT_BOOT_RESUME_OTHER_TERM;
    }

    /* THE RECORD: a CUT at the attested position, carrying the one
     * configuration this log folds to where it still names entries.  No
     * configuration entry lies above that point and at or below the
     * position, so it is the membership the store applied under; a round
     * spanning it refuses (boundConfigAt_ answers none for a START).  EVERY
     * ROW IS WALKED: the boot's membership fold runs after this step, so
     * the view's epoch is still the bound's and names no row above it. */
    kraftSnapshotBound b = {0};
    const kraftRpcUniqueIndex at = index < extent ? index : extent;
    if (!boundConfigAt_(state, (uint64_t)at, (uint64_t)at, &b.epoch,
                        &b.epochDigest, &b.config, &b.configLen)) {
        return KRAFT_BOOT_RESUME_NO_CONFIGURATION;
    }
    b.index = index;
    b.term = term;
    b.digest = digest;
    b.shape = KRAFT_BOUND_SHAPE_CUT;

    /* DURABLE, THEN SEATED BY BOUND'S OWN CUT ARM: once the record
     * is durable the log is in the install's crash shape (a CUT record
     * over a body ending below it, or holding it at another term, or no
     * body at all, the store attesting the record's index), and
     * boundSeatCut_ is the one path that seats that shape: it removes the
     * body through the door, seats the bound, folds its configuration and
     * resets the chain.  A refusal there keeps the record, which the next
     * boot's BOUND completes the same way. */
    if (!kraftStatePersistSnapshotBound(state, &b)) {
        kraftSnapshotBoundRelease(&b);
        return KRAFT_BOOT_RESUME_NOT_WRITTEN;
    }
    const kraftBoundRestore seated = boundSeatCut_(state, &b, index);
    kraftSnapshotBoundRelease(&b);
    if (seated == KRAFT_BOUND_RESTORE_UNREADABLE) {
        return KRAFT_BOOT_RESUME_UNREADABLE;
    }
    if (seated != KRAFT_BOUND_RESTORE_CUT_SEATED) {
        return KRAFT_BOOT_RESUME_NOT_SEATED;
    }
    kraftLogLine(
        "[KRAFT-LOG] group=%" PRIu64 " node=%" PRIu64
        " resumed its log at the attested position (%" PRIu64 ",%" PRIu64
        ") %s its extent %" PRIu64 " — the log starts at %" PRIu64 "\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)index, (uint64_t)term,
        verdict == KRAFT_BOOT_RESUME_ABOVE ? "above" : "over another term at",
        (uint64_t)extent, (uint64_t)index + 1);
    return verdict;
}

void kraftStateSnapshotBoundRead(kraftState *state, kraftRpcUniqueIndex *index,
                                 kraftTerm *term,
                                 kraftSnapshotBoundShape *shape) {
    /* THE STANDING PUBLICATION, copied whole: a copy the next writes
     * overwrote reads the newer cursor and copies again.  Cursor 0 (no
     * publication) is the bound of a state that has none. */
    kraftSnapshotBoundRecord r = {0};
    for (uint64_t n = state ? ownedSeqCursor(&state->snapshotBoundRecord) : 0;
         n != 0; n = ownedSeqCursor(&state->snapshotBoundRecord)) {
        size_t len = 0;
        if (ownedSeqReadAt(&state->snapshotBoundRecord, n, &r, sizeof(r),
                           &len) == OWNED_SEQ_VALID &&
            len == sizeof(r)) {
            break;
        }
        r = (kraftSnapshotBoundRecord){0};
    }
    if (index) {
        *index = (kraftRpcUniqueIndex)r.index;
    }
    if (term) {
        *term = (kraftTerm)r.term;
    }
    if (shape) {
        *shape = (kraftSnapshotBoundShape)r.shape;
    }
}

void kraftStateSnapshotBoundPublish(kraftState *state) {
    if (!state) {
        return;
    }
    const kraftSnapshotBoundRecord r = {
        .index = (uint64_t)state->snapshot.lastIncludedIndex,
        .term = (uint64_t)state->snapshot.lastIncludedTerm,
        .shape = (uint64_t)state->snapshot.boundShape,
    };
    (void)ownedSeqPublish(&state->snapshotBoundRecord, &r, sizeof(r));
}

bool kraftStateSnapshotBoundConfigRead(kraftState *state,
                                       kraftSnapshotBound *out) {
    if (!out) {
        return false;
    }
    *out = (kraftSnapshotBound){0};
    if (!state) {
        return false;
    }
    bool ok = false;
    /* ONE hold of the lock every writer of the record takes, so the
     * (index, term, shape) and the configuration copied are one record's,
     * never a bound beside the configuration of the one it replaced. */
    pthread_mutex_lock(&state->logReadLock);
    const size_t len = state->snapshot.boundConfigLen;
    if (state->snapshot.boundShape != KRAFT_BOUND_SHAPE_NONE &&
        state->snapshot.boundConfig && len != 0) {
        uint8_t *const copy = zmalloc(len);
        if (copy) {
            memcpy(copy, state->snapshot.boundConfig, len);
            out->index = state->snapshot.lastIncludedIndex;
            out->term = state->snapshot.lastIncludedTerm;
            out->epoch = state->snapshot.boundEpoch;
            out->epochDigest = state->snapshot.boundEpochDigest;
            out->config = copy;
            out->configLen = len;
            out->shape = state->snapshot.boundShape;
            out->digest = state->snapshot.lastIncludedDigest;
            ok = true;
        }
    }
    pthread_mutex_unlock(&state->logReadLock);
    return ok;
}

kvidxError kraftLogReadMaxIndexLocked(kraftState *state,
                                      kraftRpcUniqueIndex *out) {
    uint64_t bodyMax = 0;
    const kvidxError read = kvidxReadMaxKey(KRAFT_ENTRIES(state), &bodyMax);
    if (read == KVIDX_ERROR_NOT_FOUND) {
        bodyMax = 0; /* an empty body: the bound is the log's last index */
    } else if (read != KVIDX_OK) {
        return read; /* never the bound from a read never made */
    }
    const uint64_t bound = (uint64_t)state->snapshot.lastIncludedIndex;
    *out = (kraftRpcUniqueIndex)(bodyMax > bound ? bodyMax : bound);
    return KVIDX_OK;
}

kvidxError kraftLogReadEntryBeforeLocked(kraftState *state,
                                         const kraftRpcUniqueIndex idx,
                                         kraftRpcUniqueIndex *prevIndex,
                                         kraftTerm *prevTerm,
                                         uint64_t *prevDigest) {
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    const bool cut =
        state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT && bound != 0;
    uint64_t digest = 0;
    bool found = false;
    if (kraftLogChainFolded(state) &&
        state->snapshot.boundShape != KRAFT_BOUND_SHAPE_SEAT && idx > 0) {
        /* THE VECTOR, a memory read: the greatest index below `idx` the
         * log holds is min(idx - 1, tail) — the body is gapless above the
         * base — and at the base it is the CUT bound itself. */
        const kraftRpcUniqueIndex tail =
            state->logChain.base + state->logChain.count;
        const kraftRpcUniqueIndex p = idx - 1 < tail ? idx - 1 : tail;
        if (p > state->logChain.base) {
            const kraftLogChainPosition *const pos =
                &state->logChain.at[p - state->logChain.base - 1];
            *prevIndex = p;
            *prevTerm = pos->term;
            digest = pos->digest;
            found = true;
        } else if (cut && p == bound) {
            *prevIndex = bound;
            *prevTerm = state->snapshot.lastIncludedTerm;
            digest = state->snapshot.lastIncludedDigest;
            found = true;
        }
    } else {
        /* UNFOLDED: the store's neighbour, the pair alone — or the CUT
         * bound's own position where the body holds nothing above it.  A
         * FAILED neighbour read answers its class, never "no previous
         * entry" and never the bound in its place. */
        kraftRpcUniqueIndex bi = 0;
        kraftTerm bt = 0;
        const kvidxError neighbour = kvidxReadPrev(KRAFT_ENTRIES(state), idx,
                                                   &bi, &bt, NULL, NULL, NULL);
        if (kvidxReadFailed(neighbour)) {
            if (prevDigest) {
                *prevDigest = 0;
            }
            return neighbour;
        }
        const bool hit = neighbour == KVIDX_OK;
        if (cut && idx > bound && (!hit || bi < bound)) {
            *prevIndex = bound;
            *prevTerm = state->snapshot.lastIncludedTerm;
            digest = state->snapshot.lastIncludedDigest;
            found = true;
        } else if (hit) {
            *prevIndex = bi;
            *prevTerm = bt;
            found = true;
        }
    }
    if (prevDigest) {
        *prevDigest = found ? digest : 0;
    }
    return found ? KVIDX_OK : KVIDX_ERROR_NOT_FOUND;
}

kvidxError kraftLogReadStatesPairLocked(kraftState *state,
                                        const kraftRpcUniqueIndex idx,
                                        const kraftTerm term) {
    if (state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT &&
        idx < state->snapshot.lastIncludedIndex) {
        return KVIDX_OK;
    }
    kraftTerm heldTerm = 0;
    uint64_t heldDigest = 0;
    const kvidxError held =
        kraftLogReadPositionAtLocked(state, idx, &heldTerm, &heldDigest);
    if (held != KVIDX_OK) {
        return held; /* NOT_FOUND: not stated; a failure states nothing */
    }
    return heldTerm == term ? KVIDX_OK : KVIDX_ERROR_NOT_FOUND;
}

kvidxError kraftStateReadLastLogEntry(kraftState *state,
                                      kraftRpcUniqueIndex *outIndex,
                                      kraftTerm *outTerm) {
    uint64_t lastIndex = 0;
    uint64_t lastTerm = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead =
        kvidxReadMaxKey(KRAFT_ENTRIES(state), &lastIndex);
    kvidxError answer = maxRead == KVIDX_ERROR_NOT_FOUND ? KVIDX_OK : maxRead;
    if (maxRead == KVIDX_OK) {
        uint64_t cmd = 0;
        const uint8_t *data = NULL;
        size_t len = 0;
        const kvidxError row = kvidxRead(KRAFT_ENTRIES(state), lastIndex,
                                         &lastTerm, &cmd, &data, &len);
        /* A max key whose row does not read is no last entry: the read's
         * class, or INTERNAL for a row the max named and the store then
         * did not hold under the same hold.  No fallback to the restated
         * tail: the comparison this feeds refuses instead. */
        answer = row == KVIDX_ERROR_NOT_FOUND ? KVIDX_ERROR_INTERNAL : row;
    }
    /* THE SNAPSHOT BOUND IS THE LOG'S LAST ENTRY WHEN THE BODY DOES NOT
     * PASS IT (Raft §7: the last entry a log holds includes the one its
     * snapshot covers), in both shapes. */
    if (answer == KVIDX_OK &&
        lastIndex < (uint64_t)state->snapshot.lastIncludedIndex) {
        lastIndex = (uint64_t)state->snapshot.lastIncludedIndex;
        lastTerm = (uint64_t)state->snapshot.lastIncludedTerm;
    }
    pthread_mutex_unlock(&state->logReadLock);
    if (answer != KVIDX_OK) {
        return answer;
    }
    *outIndex = (kraftRpcUniqueIndex)lastIndex;
    *outTerm = (kraftTerm)lastTerm;
    return KVIDX_OK;
}

kraftTruncateOutcome
kraftStateTruncateBefore(kraftState *state, const kraftRpcUniqueIndex cut,
                         const kraftRpcUniqueIndex storeFloor,
                         const uint64_t batchEntries) {
    if (!state || !state->self || cut == 0) {
        atomic_fetch_add_explicit(&g_kraft_log_truncate_refused, 1,
                                  memory_order_relaxed);
        return KRAFT_TRUNCATE_REFUSED_CAPTURE;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftStateTruncateBefore");

    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex standing = state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    if (cut <= standing) {
        return KRAFT_TRUNCATE_NOOP; /* the bound never regresses */
    }

    /* [D] THE STORE COVERS THE PREFIX FIRST.  A cut above the floor the
     * caller attests would drop entries the store has not folded: the
     * rail, and nothing moves. */
    if (cut > storeFloor) {
        atomic_fetch_add_explicit(&g_kraft_log_cut_above_floor, 1,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&g_kraft_log_truncate_refused, 1,
                                  memory_order_relaxed);
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": a cut at %" PRIu64
                     " was asked above the attested store floor %" PRIu64
                     " — REFUSED, nothing removed\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)cut,
                     (uint64_t)storeFloor);
        return KRAFT_TRUNCATE_REFUSED_FLOOR;
    }

    /* [L] A CUT NOTHING CAN INSTALL PAST STRANDS EVERY MEMBER BELOW IT. */
    if (!state->internals.snapshot.ship_install) {
        atomic_fetch_add_explicit(&g_kraft_log_truncate_refused, 1,
                                  memory_order_relaxed);
        return KRAFT_TRUNCATE_REFUSED_NO_INSTALL;
    }

    kraftSnapshotBound b = {0};
    if (!kraftStateCutCapture(state, cut, &b)) {
        atomic_fetch_add_explicit(&g_kraft_log_truncate_refused, 1,
                                  memory_order_relaxed);
        return KRAFT_TRUNCATE_REFUSED_CAPTURE;
    }

    /* [D] THE BOUND BEFORE ANY ROW IT COVERS, in the device's order
     * (INV-A-COVERED-ROW-GOES-AFTER-ITS-BOUND): a power loss that keeps a
     * row's deletion keeps the record, and one that takes the record takes
     * the deletions with it, leaving the log whole from the older bound. */
    if (!boundRecord_(state, &b, /*ordered=*/true)) {
        kraftSnapshotBoundRelease(&b);
        atomic_fetch_add_explicit(&g_kraft_log_truncate_refused, 1,
                                  memory_order_relaxed);
        return KRAFT_TRUNCATE_REFUSED_PERSIST;
    }

    /* THE BOUND IN MEMORY BEFORE THE DELETE, so a reader that meets a
     * deleted row below it already reads the bound in its place (the
     * catch-up then installs instead of resetting).  THE CHAIN REBASED AT
     * IT IN THE SAME HOLD: the indices at or below the cut leave the
     * vector and the digest the capture read from it there — the chain's
     * own value at the cut — becomes the seed. */
    pthread_mutex_lock(&state->logReadLock);
    state->snapshot.lastIncludedIndex = b.index;
    state->snapshot.lastIncludedTerm = b.term;
    state->snapshot.lastIncludedDigest = b.digest;
    state->snapshot.boundShape = KRAFT_BOUND_SHAPE_CUT;
    kraftStateSnapshotBoundPublish(state);
    state->snapshot.boundEpoch = b.epoch;
    state->snapshot.boundEpochDigest = b.epochDigest;
    zfree(state->snapshot.boundConfig);
    state->snapshot.boundConfig = b.config;
    state->snapshot.boundConfigLen = b.configLen;
    chainRebaseLocked_(state, b.index, b.digest);
    pthread_mutex_unlock(&state->logReadLock);
    b.config = NULL;
    b.configLen = 0;

    /* THE PREFIX, from the derived first index, in bounded batches, EACH
     * THROUGH THE DOOR (kraftLogRemoveDurable): its own transaction, so a
     * batch never rides one another holder stands on this log, and a
     * refused or failed batch removed nothing.  Each DELETE serializes
     * with the log's appends, so a batch bounds how long one holds the
     * store.  Zero is one batch.  A refused or failed batch stops the
     * loop and leaves covered rows the bound's readers never consult; the
     * next cut's first batch (which removes everything at or below its
     * upper end) takes them. */
    const kraftRpcUniqueIndex first = standing + 1;
    bool deleted = true;
    kraftSubmitRefusal cutWhy = KRAFT_SUBMIT_REFUSAL_NONE;
    if (batchEntries == 0) {
        deleted = kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_THROUGH, cut,
                                        &cutWhy);
    } else {
        for (uint64_t upTo = (uint64_t)first + batchEntries - 1;;
             upTo += batchEntries) {
            const uint64_t step = upTo < (uint64_t)cut ? upTo : (uint64_t)cut;
            if (!kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_THROUGH,
                                       (kraftRpcUniqueIndex)step, &cutWhy)) {
                deleted = false;
                break;
            }
            if (step == (uint64_t)cut) {
                break;
            }
        }
    }

    atomic_fetch_add_explicit(&g_kraft_log_truncations, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_kraft_log_truncated_entries,
                              (uint64_t)(cut - standing), memory_order_relaxed);
    kraftLogLine(
        "[KRAFT-LOG] group=%" PRIu64 " node=%" PRIu64 ": truncated (%" PRIu64
        ",%" PRIu64 "] behind store floor "
        "%" PRIu64 " — CUT bound (%" PRIu64 ",%" PRIu64 ") epoch=(%" PRIu64
        ",%" PRIu64 ")%s%s%s\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)standing, (uint64_t)cut, (uint64_t)storeFloor,
        (uint64_t)b.index, (uint64_t)b.term, (uint64_t)b.epoch.term,
        (uint64_t)b.epoch.index,
        deleted ? "" : " (the row delete failed; covered rows stay; ",
        deleted ? "" : kraftSubmitRefusalName(cutWhy), deleted ? "" : ")");
    return KRAFT_TRUNCATE_DONE;
}

/* WHY THIS IS THE FOLD OF THE SURVIVING LOG, WITHOUT REPLAYING IT.
 *
 * Let w be the lowest whole entry the removal took (w >= fromIndex).
 * Its fold moved the baseline with no record, and it ran either on a
 * closed window, or — a forced entry — after unwinding the open round
 * and CONSUMING that round's records (configUnwindOpenRound_).  Every
 * other round the removal took has a record, and the rollback that ran
 * before this call reverted them in descending order, so:
 *
 *   - If a joint round is open now, it was reopened by the revert of an
 *     END record below w (a record captured before w), or it was already
 *     open when a genesis entry arrived and that fold refused.  Either
 *     way the configuration is already the fold of the surviving log:
 *     nothing to do.  (An overridden round cannot be reopened here: its
 *     records are gone.)
 *   - Otherwise the configuration the surviving log defines is the one
 *     its LAST configuration row c < fromIndex names:
 *       c a whole row — its members, at its epoch;
 *       c an END      — its round's START members, at the END's epoch;
 *       c a START     — the baseline the row below it names, with the
 *                       round reopened over it by the START itself.
 *     Folding that is exact where the removal left w's baseline, and
 *     idempotent where a reverted record already restored it.
 *
 * THE END READING IS DELIBERATE, and it is the case a truncated
 * override produces: a forced entry that overrode a round whose END was
 * appended but uncommitted, itself removed by a later leader's log.  The
 * END row is in the surviving log, so its configuration is what that
 * prefix folds to; whether the END committed is not knowable from the
 * prefix, and the boot fold of the same prefix closes a tail END the
 * same way (configUndoCompleteOpenEndPhase).  A
 * leader that holds the END re-drives nothing; a leader that does not
 * truncates it next, and that truncation re-folds again.
 *
 * A full boot fold (kraftReconstructMembershipReadFromLog) would reach the
 * same set, but on a LIVE state it is not available: it re-runs every
 * historical round over a state that already holds their result (with a
 * window open, the START arm's overlapping-window assert fires), and it
 * re-runs every committed END's commit transition — GOAWAY to departed
 * members, their release, notify_self_removed — which are irrevocable
 * acts a truncation must not repeat. */
kvidxError kraftRpcConfigRefoldReadFrom(kraftState *state,
                                        kraftRpcUniqueIndex fromIndex) {
    if (!state || !state->self || fromIndex == 0) {
        return KVIDX_OK;
    }
    if (kraftOperatingUnderJointConsensusAny(state)) {
        /* An open window is already the fold of the surviving log (the
         * proof above). */
        return KVIDX_OK;
    }

    uint64_t idx = 0, term = 0, cmd = 0;
    /* A removal reaches no index at or below the bound: every entry a CUT
     * covers is committed, and a SEAT receives none to remove. */
    const kvidxError last = boundReadLastConfigRowAtOrBelow_(
        state, (uint64_t)fromIndex - 1, &idx, &term, &cmd);
    if (kvidxReadFailed(last)) {
        kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from index "
                     "%" PRIu64 ": a configuration row below it could not be "
                     "read (%s); membership NOT re-folded\n",
                     (uint64_t)fromIndex, kvidxErrorString(last));
        return last;
    }
    if (last == KVIDX_ERROR_NOT_FOUND) {
        /* NO CONFIGURATION ROW SURVIVES above the bound: the base is the
         * bound's recorded configuration, folded whole. */
        refoldBase base = {0};
        const kvidxError bound = refoldReadBoundRecord_(state, &base);
        if (bound != KVIDX_ERROR_NOT_FOUND) {
            if (bound == KVIDX_OK) {
                refoldBaseFold_(state, &base);
                kraftLogLine("[KRAFT] re-fold after truncation from index "
                             "%" PRIu64 ": no configuration entry survives "
                             "above the bound; the bound's recorded "
                             "configuration is folded\n",
                             (uint64_t)fromIndex);
            }
            return bound;
        }
        /* WITH NO BOUND RECORD AND NO ROW, THE SEED IS THE CONFIGURATION:
         * the configuration before the log's first entry is the
         * embedder's seed, which no log row and no bound record names, so
         * the membership the removal found already is the fold of the
         * surviving log.  The replacement entries the caller is about to
         * append are the only configuration this log will name.  No
         * product log reaches this arm: every product log holds its
         * genesis at index 1, and the seat, the CUT and the install each
         * record `boundConfig`. */
        kraftLogLine("[KRAFT] re-fold after truncation from index %" PRIu64
                     ": no configuration entry survives below it and no "
                     "bound record stands; membership left as the removal "
                     "found it (the seed)\n",
                     (uint64_t)fromIndex);
        return KVIDX_OK;
    }

    if (cmd != KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        refoldBase base = {0};
        const kvidxError read =
            refoldReadBaselineRow_(state, fromIndex, idx, term, cmd, &base);
        if (read == KVIDX_OK) {
            refoldBaseFold_(state, &base);
        }
        return read;
    }

    /* THE PREFIX ENDS INSIDE A ROUND: its last configuration row is a
     * START whose END the prefix does not hold — a round an override
     * closed (a forced fold on a receiver that held the START alone; the
     * override consumed the round's records), or one whose completed END
     * the removal took (a completion keeps no record).  The boot fold's
     * reading is
     * rebuilt as ONE PUBLICATION, in three steps:
     *   1. READ, outside every section: the baseline the row below the
     *      START names (the bound's record when no row lies between it
     *      and the START) and the START row, each with its chain digest.
     *      A read that fails returns here, with nothing mutated.
     *   2. SEAT, in one section: the baseline whole, then the START over
     *      it (the window reopened, its record journaled exactly as an
     *      append does).  Only this section's exit publishes, so no
     *      reader meets the baseline alone — a view that omits a member
     *      BOTH sides name when the round added it, this node included,
     *      on which an embedder reads "not a member".
     *   3. CONNECT, after the section (a leaf): the transport hook for
     *      the baseline's members, then for the START's. */
    const uint64_t startIdx = idx;
    const uint64_t startTerm = term;
    refoldBase base = {0};
    const kvidxError below = boundReadLastConfigRowAtOrBelow_(
        state, startIdx - 1, &idx, &term, &cmd);
    kvidxError read = below;
    if (below == KVIDX_OK && cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        read = KVIDX_ERROR_CORRUPT; /* a START over a START: never authored */
    } else if (below == KVIDX_OK) {
        read = refoldReadBaselineRow_(state, fromIndex, idx, term, cmd, &base);
    } else if (below == KVIDX_ERROR_NOT_FOUND) {
        read = refoldReadBoundRecord_(state, &base);
        if (read == KVIDX_ERROR_NOT_FOUND) {
            /* No row below the START and no bound record: the seed is the
             * baseline, which nothing names to fold over; today's reading,
             * named and left. */
            kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from "
                         "index %" PRIu64 ": the START at %" PRIu64
                         " has no configuration below it to open over; "
                         "membership NOT re-folded\n",
                         (uint64_t)fromIndex, startIdx);
            return KVIDX_OK;
        }
    }
    if (read != KVIDX_OK) {
        kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from index "
                     "%" PRIu64 ": the START at %" PRIu64
                     " has no readable configuration below it to open over "
                     "(%s); membership NOT re-folded\n",
                     (uint64_t)fromIndex, startIdx, kvidxErrorString(read));
        return read;
    }
    uint8_t *payload = NULL;
    size_t payloadLen = 0;
    uint64_t rowTerm = 0, rowCmd = 0;
    const kvidxError startRow = refoldRowReadCopy_(
        state, startIdx, &rowTerm, &rowCmd, &payload, &payloadLen);
    if (startRow != KVIDX_OK ||
        rowCmd != KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START) {
        zfree(payload);
        zfree(base.entry);
        /* The walk found a START here under the same owner: a row that
         * now reads absent or as another command is a damaged log. */
        const kvidxError why =
            kvidxReadFailed(startRow) ? startRow : KVIDX_ERROR_CORRUPT;
        kraftLogLine("[KRAFT-INTEGRITY] re-fold after truncation from index "
                     "%" PRIu64 ": the START at %" PRIu64
                     " could not be read (%s); membership NOT re-folded\n",
                     (uint64_t)fromIndex, startIdx, kvidxErrorString(why));
        return why;
    }
    const uint64_t startDigest =
        kraftLogChainViewDigestAt(state, (kraftRpcUniqueIndex)startIdx);

    kraftMembershipMutateBegin(state);
    /* A refused whole fold is still folded for this caller: the START
     * reopens over the emptied baseline, which decides nothing. */
    const bool baseWhole = configWholeFoldSeat_(
        state, base.idx, base.term, base.digest, base.overridesOpenRound,
        base.entry, base.entryLen);
    const bool startWhole = configStartSeat_(
        state, (kraftRpcUniqueIndex)startIdx, (kraftTerm)startTerm, startDigest,
        payload, (uint32_t)payloadLen);
    kraftMembershipMutateEnd(state);

    if (baseWhole) {
        configConnectEntry_(state, base.entry, base.entryLen);
    }
    if (startWhole) {
        configConnectEntry_(state, payload, (uint32_t)payloadLen);
    }
    zfree(base.entry);
    zfree(payload);
    return KVIDX_OK;
}

/* ════════════════════════════════════════════════════════════════════
 * THE CONFIGURATION LATCH (kraft.h, `configRefoldOwedFrom`) — its one
 * raise, the forward re-fold, and the drivers' one body
 * (INV-EACH-LATCH-RELEASED-BY-ITS-OWN-DERIVATION).
 * ==================================================================== */

void kraftStateConfigRefoldOwe(kraftState *state,
                               const kraftRpcUniqueIndex from,
                               const kvidxError why) {
    if (!state || from == 0) {
        return;
    }
    const kraftRpcUniqueIndex owed = atomic_load_explicit(
        &state->configRefoldOwedFrom, memory_order_relaxed);
    if (owed != 0 && owed <= from) {
        return; /* already owed from at or below `from` */
    }
    atomic_store_explicit(&state->configRefoldOwedFrom, from,
                          memory_order_release);
    kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                 ": the configuration fold is LOST from index %" PRIu64
                 " (%s) — this member answers no frame, install, ballot or "
                 "campaign until a refused frame or an election timeout "
                 "re-derives it\n",
                 (uint64_t)(uintptr_t)state->userData,
                 state->self ? (uint64_t)state->self->nodeId : 0,
                 (uint64_t)from, kvidxErrorString(why));
}

bool kraftRpcConfigFoldJournaled(kraftState *state,
                                 const kraftRpcUniqueIndex idx,
                                 const kraftStorageCmd cmd) {
    switch (cmd) {
    case KRAFT_STORAGE_CMD_CONFIG_GENESIS:
    case KRAFT_STORAGE_CMD_CONFIG_FORCED:
        return false; /* a whole entry keeps no record by design */
    case KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START:
        return refoldJournalHolds_(state, (uint64_t)idx, KRAFT_CFG_UNDO_START);
    case KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END:
        return refoldJournalHolds_(state, (uint64_t)idx, KRAFT_CFG_UNDO_END);
    default:
        return true; /* not a configuration row: nothing to take back */
    }
}

kvidxError kraftRpcConfigForwardRefoldReadFrom(kraftState *state,
                                               const kraftRpcUniqueIndex from) {
    if (!state || from == 0) {
        return KVIDX_OK;
    }
    uint64_t hi = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kvidxReadMaxKey(KRAFT_ENTRIES(state), &hi);
    pthread_mutex_unlock(&state->logReadLock);
    if (maxRead == KVIDX_ERROR_NOT_FOUND) {
        return KVIDX_OK;
    }
    if (maxRead != KVIDX_OK) {
        return maxRead;
    }
    for (uint64_t idx = (uint64_t)from; idx <= hi; idx++) {
        uint64_t term = 0;
        uint64_t cmd = 0;
        uint8_t *payload = NULL;
        size_t payloadLen = 0;
        const kvidxError row =
            refoldRowReadCopy_(state, idx, &term, &cmd, &payload, &payloadLen);
        if (row == KVIDX_ERROR_NOT_FOUND) {
            continue;
        }
        if (row != KVIDX_OK) {
            return row;
        }
        kvidxError folded = KVIDX_OK;
        if (cmd == KRAFT_STORAGE_CMD_CONFIG_GENESIS ||
            cmd == KRAFT_STORAGE_CMD_CONFIG_FORCED ||
            cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START ||
            cmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END) {
            /* The append path's fold, on the configuration the rollback
             * left, in index order: the row's own term is its epoch. */
            folded = kraftRpcJointConsensusFold(
                state, (kraftRpcUniqueIndex)idx, (kraftTerm)term,
                (kraftStorageCmd)cmd, payload, (uint32_t)payloadLen);
        }
        zfree(payload);
        if (folded != KVIDX_OK) {
            return folded;
        }
    }
    return KVIDX_OK;
}

kvidxError kraftStateConfigRederiveReadFrom(kraftState *state,
                                            const kraftRpcUniqueIndex from,
                                            const bool refold) {
    /* THE THREE STATEMENTS, in order: every journaled fold at or above
     * `from` taken back (a partial predecessor's included), the prefix
     * re-folded when a record-less fold may stand, then every row the
     * store holds from `from` folded forward.  Each reads only what it
     * must, under logReadLock per read and with no writer scope. */
    kraftRpcConfigUndoRollbackFrom(state, from);
    if (refold) {
        const kvidxError refolded = kraftRpcConfigRefoldReadFrom(state, from);
        if (refolded != KVIDX_OK) {
            return refolded;
        }
    }
    return kraftRpcConfigForwardRefoldReadFrom(state, from);
}

bool kraftStateConfigRefoldDrive(kraftState *state) {
    if (!state) {
        return true;
    }
    const kraftRpcUniqueIndex owed = atomic_load_explicit(
        &state->configRefoldOwedFrom, memory_order_relaxed);
    if (owed == 0) {
        return true; /* no configuration latch: nothing to re-derive */
    }
    const kvidxError rederived =
        kraftStateConfigRederiveReadFrom(state, owed, /*refold=*/true);
    if (rederived != KVIDX_OK) {
        /* f stands: one bounded attempt per refused frame or expiry, the
         * class named at the raise; a permanent CORRUPT waits for the
         * operator's boot, a fresh state. */
        D("configuration latch from %" PRIu64 " not released: %s",
          (uint64_t)owed, kvidxErrorString(rederived));
        return false;
    }
    atomic_store_explicit(&state->configRefoldOwedFrom, 0,
                          memory_order_release);
    kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                 ": the configuration fold owed from index %" PRIu64
                 " is re-derived — the configuration latch is released\n",
                 (uint64_t)(uintptr_t)state->userData,
                 state->self ? (uint64_t)state->self->nodeId : 0,
                 (uint64_t)owed);
    return true;
}

/* §5.1 TERM ADOPTION — "If RPC request or response contains term
 * T > currentTerm: set currentTerm = T, convert to follower."
 *
 * Extracted so it can run on EVERY inbound path rather than only the
 * ones that reach the bottom of the dispatcher.  The rule is stated in
 * the paper over "RPC request OR RESPONSE", and kraft's dispatcher
 * early-returns five commands — TimeoutNow, forwarded ReadIndex and
 * forwarded proposals in both directions — before ever reaching the
 * adoption block.  A deposed leader could therefore keep receiving
 * forwarded traffic stamped with a strictly newer term and never notice
 * it had been superseded.
 *
 * Returns false when the adopted term could not be made durable, which
 * is the caller's signal to DROP the RPC unprocessed: Figure 2 makes
 * currentTerm persistent state, so nothing may be acted on or
 * acknowledged under a term that is not on stable storage.  The sender
 * retries.
 *
 * RequestVote keeps its own inline copy (identical semantics, ordered
 * against its vote bookkeeping) and pre-vote deliberately does NOT
 * adopt — §9.6's whole purpose is that a probe must not move anyone's
 * term. */
static bool kraftAdoptHigherTermIfAny(kraftState *state, kraftRpc *rpc) {
    if (rpc->term <= kraftNodeTermRelaxed(state->self)) {
        return true;
    }

    D("Term higher than our own detected! Installing new term %" PRIu64
      " instead of old term %" PRIu64,
      rpc->term, kraftNodeTermRelaxed(state->self));
    /* THE ADOPTION IS A BINDING (kraft.h, the vote binding): term
     * store, vote clear and the durable write are one act of the
     * state's owner, which also runs the grant path and the campaign.
     *
     * The known leader belongs to the term this adoption leaves — it is
     * definitionally NOT the leader of the adopted term (that
     * leader is unknown until its first AppendEntries arrives and
     * restamps).  Carrying the pointer across the adoption made a
     * deposed leader keep REPORTING ITSELF as leader (STATS
     * leader_node_id) and kept readIndex forwards targeting it;
     * NULL is the honest "unknown" that routes consumers to their
     * no-leader arms.
     *
     * CLEARED FIRST, before the term's release store: a reader on
     * another thread that acquires the new term also sees the clear,
     * so it never pairs the new term with the old leader.  The pairing
     * it can see instead, the old term with no leader, is the
     * campaign's own (cleared before its term store) and every
     * same-term step-down's. */
    state->leader = NULL;
    kraftNodeTermStore(state->self, rpc->term);
    /* CRITICAL: Reset votedFor when entering new term */
    KRAFT_VOTED_FOR(state) = 0;
    /* Role, transfer marker and TIMERS together — see the funnel's
     * contract.  The timers matter most on the forward channels
     * (TimeoutNow / ReadIndex / ProposalForward and their responses),
     * which adopt through here and then RETURN, never reaching the
     * dispatcher's arm site below. */
    kraftStepDownToFollower(state);
    /* Raft Figure 2: the adopted term is persistent state and must
     * be on stable storage before we act under it (append entries,
     * ack the sender, grant anything).  On a store failure, drop
     * the RPC before role dispatch — the sender retries, and no
     * durable acknowledgement escapes under the unpersisted term. */
    if (!kraftStatePersistTermVote(state)) {
        return false;
    }
    /* Adoption is durable: resolve the embedder's older-term
     * commit awaiters NOW, before role dispatch can truncate and
     * re-apply the same indexes under the new chain (see the hook
     * contract in kraft.h). */
    if (state->internals.election.on_term_adopted) {
        state->internals.election.on_term_adopted(state, rpc->term);
    }
    return true;
}

/* §5.1 adoption for the FORWARD channels (TimeoutNow, forwarded
 * ReadIndex / proposal, request and response alike), which return early
 * from the dispatcher and so never reached the adoption block.  Counted
 * separately: a non-zero total is the proof this rule now runs on paths
 * that previously let a stale term persist indefinitely. */
static bool kraftAdoptHigherTermOnForward(kraftState *state, kraftRpc *rpc) {
    if (rpc->term <= kraftNodeTermRelaxed(state->self)) {
        return true;
    }
    const bool adopted = kraftAdoptHigherTermIfAny(state, rpc);
    if (adopted) {
        kraftNoteHigherTermAdoptedOnForward();
    }
    return adopted;
}

/* WHAT A FRAME NEEDS OF ITS SENDER (contract in rpc.h).  The class is a
 * fact about kraft's handlers, each read for its use of `rpc->src`; it
 * lives in kraft rather than in one embedder because every embedder — a
 * production adapter and the simulator alike — reads this one classifier
 * on its receive path.
 *
 * RECORD: a response kraft credits to the responder's PER-PEER RECORD on
 * the state it is dispatched to.  Each handler writes, or tallies
 * against, `rpc->src->consensus.leaderData` (the leader's next/match/ack
 * bookkeeping) or a vote vec keyed by the `kraftNode` OBJECT, so it must
 * never run against a record belonging to a DIFFERENT state: a per-group
 * ack whose sender the group cannot name would otherwise write the
 * group's indexes into the singleton's record for that peer, and
 * per-shard logs run ahead of the singleton's, so the singleton then
 * believes the peer holds entries the singleton never wrote and ships it
 * nothing forever.
 *
 * ADDRESS: a request kraft answers by a send to `rpc->src`.  An
 * AppendEntries installs its sender as leader and is replied to; both
 * ballots are decided, or refused by name through the refusal sink, and
 * replied to; an InstallSnapshot is refused without a source and its
 * completion answers the leader; the two forwarded requests are
 * answered to their requester.
 *
 * NOTHING: a frame kraft acts on by node id, request id or term alone,
 * never sending to `rpc->src`.  A GOAWAY reaches only §5.1 and every
 * role's default arm (it carries its group like any frame, and touches
 * no consensus record); TimeoutNow campaigns over the runs or declines to
 * the inviter resolved by id; its decline is compared by id; the two
 * forward responses resolve a PARKED continuation keyed by REQUEST ID;
 * the two NOT_A_MEMBER replies are counted, and the embedder's
 * self-retire level tallies them BY SENDER NODE ID — the only evidence a
 * departed member ever gets that it left, arriving exactly when its own
 * group tables are the stale ones.  A value that names no wire command
 * is NOTHING too: it reaches §5.1 and the role arms' default drop.
 *
 * THE EMBEDDER'S CONTRACT, per class.  A RECORD or an ADDRESS frame is
 * NEVER handed to kraftRpcProcess with `rpc->src` NULL: a RECORD handler
 * dereferences the record unconditionally, and an ADDRESS frame's answer
 * needs an object to go to.  So a RECORD reply from a sender the
 * receiving state cannot resolve (retired, force-shrunk, or never
 * admitted there) is DROPPED at the embedder — always safe: Raft
 * tolerates the loss of any message, and a reply from a peer this state
 * no longer holds credits no configuration this state is counting; an
 * embedder may also drop one from a known-peers table object, which
 * holds no run record.  An ADDRESS frame from a sender the state cannot
 * resolve is served by an object the embedder adopts into the
 * known-peers table at the handoff.  A NOTHING frame from such a sender
 * is handed over with `rpc->src` NULL, and no object is adopted for it.
 *
 * THE SHAPE, so the compiler names a missing case.  The values outside
 * kraftRpcCmd are tested first: the continued numbering's three commands
 * (declared in kraft.h after kraftRpcCmd, so not its enumerators), then
 * any value kraftRpcCmd cannot hold.  The rest is one switch over
 * kraftRpcCmd with a row per enumerator and no default arm, so -Wswitch
 * names an enumerator added without its row; a value inside the enum's
 * range that names no command (a removed definition) leaves the switch.
 * A command added to the continued numbering is not seen by -Wswitch: it
 * gains its test in the first step and its row in the runner's case
 * (test_SenderNeedNamesEveryWireCommand), which reads every wire command
 * by name and walks every value to one past the highest. */
kraftRpcSenderNeed kraftRpcCmdSenderNeed(const uint64_t cmd) {
    if (cmd == KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER ||
        cmd == KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER ||
        cmd == KRAFT_RPC_TIMEOUT_NOW_DECLINED) {
        return KRAFT_RPC_SENDER_NEEDS_NOTHING;
    }
    /* The extent reply and a refused install's answer raise the leader's
     * record of their sender, as an AppendEntries reply does. */
    if (cmd == KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT ||
        cmd == KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED) {
        return KRAFT_RPC_SENDER_NEEDS_RECORD;
    }

    /* A value the enum cannot hold does not survive the round trip */
    const kraftRpcCmd wire = (kraftRpcCmd)cmd;
    if ((uint64_t)wire != cmd) {
        return KRAFT_RPC_SENDER_NEEDS_NOTHING;
    }

    switch (wire) {
    case KRAFT_RPC_VOTE_REPLY_GRANTED:
    case KRAFT_RPC_VOTE_REPLY_DENIED:
    case KRAFT_RPC_PREVOTE_REPLY_GRANTED:
    case KRAFT_RPC_PREVOTE_REPLY_DENIED:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH:
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_OK:
    case KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK:
        return KRAFT_RPC_SENDER_NEEDS_RECORD;
    case KRAFT_RPC_APPEND_ENTRIES:
    case KRAFT_RPC_REQUEST_VOTE:
    case KRAFT_RPC_REQUEST_PREVOTE:
    case KRAFT_RPC_INSTALL_SNAPSHOT:
    case KRAFT_RPC_READ_INDEX:
    case KRAFT_RPC_PROPOSAL_FORWARD:
        return KRAFT_RPC_SENDER_NEEDS_ADDRESS;
    case KRAFT_RPC_GOAWAY:
    case KRAFT_RPC_TIMEOUT_NOW:
    case KRAFT_RPC_READ_INDEX_RESP:
    case KRAFT_RPC_PROPOSAL_FORWARD_RESP:
        return KRAFT_RPC_SENDER_NEEDS_NOTHING;
    }
    /* Inside the enum's range, but no wire command (a removed definition) */
    return KRAFT_RPC_SENDER_NEEDS_NOTHING;
}

/* The install's receiver (the install section, below). */
static bool rpcInstallReceive_(kraftState *state, kraftRpc *rpc,
                               kraftRpcStatus *status);

/* THE STAMP A FRAME'S CONTACT TAKES: its intake instant when the embedder
 * stated one (kraftRpc.intakeUs), else now — milliseconds on the state's
 * clock, 1 at clock zero (0 is NEVER, kraftStateStampMs's rule), and
 * never later than now. */
static uint64_t rpcIntakeStampMs_(const kraftState *state,
                                  const kraftRpc *rpc) {
    const uint64_t now = kraftStateStampMs(state);
    if (rpc->intakeUs == 0) {
        return now;
    }
    const uint64_t intake = rpc->intakeUs / 1000ULL;
    if (intake == 0) {
        return 1;
    }
    return intake < now ? intake : now;
}

/* A CONTACT ONLY RAISES: the state's owner is the stamp's one writer, so a
 * load, a compare and a release store are a raise, and a frame run after
 * a newer one (a held frame re-run late) never ages the newer contact. */
static void rpcContactRaise_(kraftNode *node, const uint64_t stamp) {
    if (stamp > (uint64_t)kraftNodeLastContactRelaxed(node)) {
        kraftNodeLastContactStore(node, (kraftTimestamp)stamp);
    }
}

/* THE STATE'S LEADER CONTACT, RAISED THE SAME WAY, by every frame that
 * proves its term's leader alive: an AppendEntries at our own term and an
 * InstallSnapshot from the term's leader.  The stamp is the frame's intake
 * (rpcIntakeStampMs_), so a frame that waited credits the leader at its
 * arrival, and a frame run late never ages a newer contact.  This load
 * feeds the store beside it and nothing else: the freshness JUDGE is
 * leaderContactFresh_ alone. */
static void rpcLeaderContactRaise_(kraftState *state, const uint64_t stamp) {
    if (stamp > (uint64_t)atomic_load_explicit(&state->lastLeaderContactMs,
                                               memory_order_relaxed)) {
        atomic_store_explicit(&state->lastLeaderContactMs,
                              (kraftTimestamp)stamp, memory_order_relaxed);
    }
}

/* ====================================================================
 * Process RPC (RPC populated by protocol parsing)
 * ==================================================================== */
bool kraftRpcProcess(kraftState *state, kraftRpc *rpc, kraftRpcStatus *status) {
    KRAFT_VOTE_TRACE("RPC-PROCESS self=%" PRIu64 " cmd=%u groupId=%" PRIu64
                     " term=%" PRIu64 " from=%" PRIu64,
                     (uint64_t)(state && state->self ? state->self->runId : 0),
                     (unsigned)rpc->cmd, (uint64_t)rpc->groupId,
                     (uint64_t)rpc->term, (uint64_t)rpc->runId);
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): a frame is served on the
     * state's owner; counted, never refused. */
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcProcess");
    /* THE TRANSPORT LOOP'S PASS OVER DEFERRED TRANSFER CANCELS.
     *
     * This function is the single chokepoint every inbound consensus
     * frame for this state passes through, on the state's owner — the
     * one place a request raised by the step-down funnel above is
     * guaranteed to be revisited.  It has to be here rather than at the driver
     * alone: the driver runs on the LEADER's heartbeat path and a
     * step-down STOPS that timer, so the node that most needs the
     * drain is exactly the node the driver has stopped visiting, while
     * inbound frames are precisely what a fresh follower keeps
     * receiving.  The drain is total; a pass with nothing pending costs
     * one load. */
    (void)kraftTransferLeadershipCancelDrain(state);
    /* Per-node liveness stamp: ANY RPC from a known peer proves it is
     * alive and talking — including AE rejections from a catching-up
     * follower and vote traffic during elections.  This feeds the
     * peer-liveness oracle (kraftNodeSilenceMs /
     * kraftQuorumSurveyContact); the pre-existing follower-side
     * leader stamp below remains for its own pre-vote timing use. */
    const uint64_t peerTerm = (uint64_t)rpc->term;
    /* AT THE FRAME'S INTAKE, never at its run (kraftRpc.intakeUs): a
     * frame that waited in the embedder's queue proves contact at its
     * arrival, and every silence is read on the intake clock. */
    const uint64_t intakeStampMs = rpcIntakeStampMs_(state, rpc);
    if (rpc->src) {
        rpcContactRaise_(rpc->src, intakeStampMs);
        /* PARTICIPATION, stamped BESIDE lastContact and from the same
         * frame — the two facts arrive together and must never be able
         * to age apart.  Every frame carries the flag (kraftRpcPopulate
         * is the one setter), so this is a plain assignment rather than
         * a latch: the peer's most recent announcement is the level. */
        kraftNodeParticipationStore(
            rpc->src, (rpc->flags & KRAFT_RPC_FLAG_PARTICIPATION_PAUSED)
                          ? KRAFT_PARTICIPATION_PAUSED
                          : KRAFT_PARTICIPATION_ACTIVE);
        /* The peer's withhold-appends level (its apply window full, a
         * held prefix, an install applying, or a re-host owed), from the
         * same frame, by the same rule. */
        kraftNodeApplyWindowFullStore(
            rpc->src, (rpc->flags & KRAFT_RPC_FLAG_APPLY_WINDOW_FULL) != 0);
        /* Term-runaway input, stamped at the ONLY site that sees every
         * inbound frame.  Everything below this point early-returns for
         * one command class or another — vote, pre-vote, TimeoutNow,
         * InstallSnapshot and all four forward channels each leave via
         * their own path — and vote traffic is precisely what a runaway
         * candidate produces, so a stamp placed any lower would miss
         * the case it exists to catch.
         *
         * Monotonic in the peer's own terms: a peer never goes
         * backwards, and taking the max makes a reordered frame
         * harmless. */
        uint64_t seen = atomic_load_explicit(&rpc->src->lastObservedTerm,
                                             memory_order_relaxed);
        while (peerTerm > seen &&
               !atomic_compare_exchange_weak_explicit(
                   &rpc->src->lastObservedTerm, &seen, peerTerm,
                   memory_order_relaxed, memory_order_relaxed)) {
            /* `seen` reloaded by the failed exchange; retry. */
        }
    }

    /* THE STATE-WIDE MAXIMUM, published beside the per-peer stamp and
     * from the SAME frame, so the tripwire's evaluator reads one word
     * instead of walking the membership vecs (contract at
     * `maxObservedPeerTerm`, kraft.h — a plain owner field, raised only).
     * Outside the object guard: §5.1 below adopts the term of every
     * frame, a frame dispatched with no object included (a one-way frame
     * from a sender this state cannot name, kraftRpcCmdSenderNeed), so
     * the maximum is raised for every frame too, or the tripwire would
     * read self's adopted term ahead of every declared one.  Self never
     * lands here: a frame's `src` is the node it came FROM, and a node
     * does not send to itself, and a frame with no object is still a
     * peer's declaration. */
    if (rpc->src != state->self && peerTerm > state->maxObservedPeerTerm) {
        state->maxObservedPeerTerm = peerTerm;
    }

    /* RECEIVE TWIN of kraft_stale_term_rejections_enqueued_total.  The
     * term-bearing AppendEntries rejection has NO handler of its own —
     * it is consumed entirely by the §5.1 adoption below, which steps us
     * down, after which the follower dispatch drops it on its default
     * arm.  That is the correct disposition, but it means the arrival of
     * the one message that can break a stranded-term wedge left no trace
     * whatsoever.  Counted here, before anything can consume it, so the
     * sent total on one node can be reconciled against the received
     * total on another: sent climbing while received stays at zero
     * cluster-wide means the rejection is dying in transit, which wedges
     * a group exactly as thoroughly as never sending it did. */
    if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES_REPLY_TERM_MISMATCH) {
        kraftNoteStaleTermRejectionReceived();
        if (rpc->term <= kraftNodeTermRelaxed(state->self)) {
            /* The rejection exists to carry a HIGHER term back to us; one
             * that does not is either stale (we already advanced past it,
             * a benign no-op) or malformed.  Either way the §5.1 block
             * below will not fire, so say so rather than let it vanish. */
            D("Stale-term rejection received carrying term %" PRIu64
              " which is not above our own %" PRIu64 " — no step-down",
              (uint64_t)rpc->term, (uint64_t)kraftNodeTermRelaxed(state->self));
        }
    }

    /* "If a server receives a request with a stale term number, it rejects the
     * request." */
    /* Modification: we only care about term numbers for APPEND ENTRIES.
     * It's valid for old terms to vote for a node with a newer term. */
    if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES) {
        /* ASSERT-CONVERSION (Class B — was assert(rpc->term > 0)).
         *
         * A term-0 AppendEntries is never emitted by a valid leader: a
         * leader holds term >= 1 (elections increment the term), and the
         * send path copies self->consensus.term.  But term is NOT
         * term-0-safe by codec construction: an embedder's wire
         * decoder may adopt rpc->term verbatim from a
         * flex-packed u64 with no positive-term validation, and the
         * per-group envelope verify authenticates bytes without
         * constraining the term value.  A corrupt / stale / uninitialised
         * / crafted frame can therefore present term 0 on this — the
         * hottest — path.  Reject it as stale rather than abort: a bad
         * packet must never fail-stop the whole node.  (A plain
         * `term < ourTerm` check does NOT cover it: a fresh node at term
         * 0 would see 0 < 0 == false and fall through, so term 0 needs
         * its own explicit reject.) */
        if (rpc->term == 0) {
            kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD);
        }

        if (rpc->term < kraftNodeTermRelaxed(state->self)) {
            kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD);
        }
    } else if (rpc->cmd == KRAFT_RPC_REQUEST_VOTE) {
        /* If vote request, process it. */
        return kraftRpcProcessRequestVote(state, rpc, status);
    } else if (rpc->cmd == KRAFT_RPC_REQUEST_PREVOTE) {
        /* If pre-vote request, process it. */
        return kraftRpcProcessRequestPreVote(state, rpc, status);
    } else if (rpc->cmd == KRAFT_RPC_TIMEOUT_NOW_DECLINED) {
        /* THE INVITATION'S RETURN LEG.  Routed straight to the transfer
         * machine, which applies the three guards and ends the episode
         * the frame names: every decline is STRUCTURAL, so the leader
         * lifts its freeze and never re-invites on one.
         *
         * NO TERM ADOPTION HERE, deliberately, which is why this arm
         * stands apart from the TimeoutNow one below rather than
         * sharing its preamble.  A decline is the target saying it will
         * NOT campaign: it carries the term we INVITED AT so the frame
         * can be matched to one episode, not a term to adopt.  Adopting
         * from it would let a peer end our transfer AND move our term
         * in one frame, which is the deposition primitive the guards
         * exist to deny.
         *
         * The disposition rides `leaderCommit`, which on a
         * non-AppendEntries command is a plain carried value. */
        kraftTransferLeadershipDeclined(
            state, (uint64_t)rpc->nodeId, (uint64_t)rpc->previousTerm,
            (kraftTimeoutNowDeclineReason)rpc->leaderCommit);
        *status = KRAFT_RPC_STATUS_OK;
        return true;
    } else if (rpc->cmd == KRAFT_RPC_TIMEOUT_NOW) {
        /* TimeoutNow RPC for leadership transfer (Raft thesis §3.10).
         * Immediately triggers an election regardless of timer state.
         *
         * §5.1 FIRST.  The transferring leader stamps this frame with
         * its own term, and the target campaigns at ourTerm + 1 — so a
         * target lagging by even one term would campaign AT OR BELOW the
         * leader's term and lose on the term check alone, burning the
         * whole transfer window.  Adopting first makes the campaign
         * strictly newer than the leader we are relieving.
         *
         * THE REFUSALS, in order, each answered on the return leg with a
         * STRUCTURAL decline (so the inviter lifts its freeze now): an
         * announced PAUSE; transfers disabled here; and, for a FOLLOWER
         * or PRE_CANDIDATE, an invitation whose term is below ours (a
         * superseded transfer) and an invitation whose judgement this
         * log is behind.  The frame carries the inviter's last log entry
         * as `previousIndex`/`previousTerm` (the pair its caught-up gate
         * was judged at); a log behind it under the vote rule does not
         * hold the entries the gate credited, so the inviter would deny
         * this node's vote and a campaign here would only bump the term. */
        if (!kraftAdoptHigherTermOnForward(state, rpc)) {
            return false;
        }

        /* ANNOUNCED PAUSE.  A transfer into a stood-down node would
         * install exactly the leader the pause exists to remove, and it
         * bypasses the pre-vote round by design — so the vote arms above
         * cannot stop it and this one must.  Refused through the
         * existing arm, which the sending leader already handles: it
         * unfreezes its writes instead of riding its transfer deadline
         * against a campaign that will never start. */
        if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
            kraftNoteParticipationPausedTimeoutNowRefused();
            /* SAY SO ON THE RETURN LEG.  Without this the sending
             * leader would go on riding its whole deadline for a node
             * that has announced it stood itself down.  The frame is in
             * scope here, so the leader can unfreeze now.
             *
             * STRUCTURAL: a pause is lifted by an operator, never by
             * being asked to campaign a second time. */
            rpcTimeoutNowDeclineStructural_(state, rpc);
            kraftLogLine(
                "[KRAFT-INTEGRITY] TimeoutNow REFUSED: this node has "
                "ANNOUNCED participation PAUSED — accepting the transfer "
                "would install the leader the pause exists to remove; the "
                "sending leader should choose another target\n");
            return false;
        }

        if (!state->config.enableLeadershipTransfer) {
            /* CONFIG ASYMMETRY, and it is not free: the SENDER has
             * transfers enabled, which means it has already frozen its
             * own writes for the whole transfer deadline and is waiting
             * for a target that will never campaign.  Loud, because the
             * only other symptom is a write freeze with no cause.
             *
             * SAY SO, instead of letting the sender ride its deadline.
             * This is the clearest structural refusal there is — a
             * config asymmetry cannot resolve itself — and the frame is
             * right here, so the leader can unfreeze now. */
            rpcTimeoutNowDeclineStructural_(state, rpc);
            kraftLogLine("[KRAFT-INTEGRITY] TimeoutNow REFUSED: leadership "
                         "transfer is DISABLED on this node while the sender "
                         "has it enabled — the sending leader has frozen its "
                         "writes for a full transfer deadline waiting on an "
                         "election we will not start (config asymmetry)\n");
            return false;
        }

        /* ROLE TOTALITY.  This used to be a bare `!IS_FOLLOWER -> ignore`,
         * which silently discarded the RPC for three of the four roles.
         * §3.10 asks the target to "start an election immediately"; what
         * that means per role:
         *
         *  FOLLOWER      — campaign.  The ordinary case.
         *  PRE_CANDIDATE — campaign, ABANDONING the pre-vote probe.  This
         *                  is the arm the old code lost, and losing it is
         *                  a wedge rather than a nuisance: §9.6 makes
         *                  every peer refuse a pre-vote while a
         *                  current-term leader is live, and during a
         *                  transfer the old leader IS live and
         *                  heartbeating.  So a target that happened to be
         *                  mid-probe could NEVER convert on its own, and
         *                  the old leader stayed frozen until the
         *                  transfer deadline expired.  kraftRpcRequestVote
         *                  transitions PRE_CANDIDATE -> CANDIDATE itself.
         *  CANDIDATE     — already campaigning, which is precisely what
         *                  TimeoutNow asks for; its in-flight election is
         *                  live and its backoff re-arm lands well inside
         *                  the transfer deadline.  Re-campaigning would
         *                  only bump the term again for no gain.  PROVEN
         *                  SAFE SILENCE — counted, not acted on.
         *  LEADER        — anomalous.  Either two nodes believe they lead,
         *                  or this is a stale TimeoutNow from a transfer
         *                  we already won.  Stepping down on request would
         *                  hand any peer a remote deposition primitive, so
         *                  we refuse — loudly, because the benign reading
         *                  and the split-brain reading look identical from
         *                  here.
         *
         * Bypassing Pre-Vote on the honored arms is deliberate and
         * unchanged: the leader has already verified the target is caught
         * up (and the target re-checks that judgement against its own log
         * below), this is a coordinated transfer rather than a partition, and
         * a pre-vote would fail against the still-active old leader.
         * Always kraftRpcRequestVote, whatever enablePreVote says. */
        /* ONE load, so the trace and the switch name the same role. */
        const kraftRole timeoutNowRole = kraftNodeRoleAcquire(state->self);
        switch (timeoutNowRole) {
        case KRAFT_FOLLOWER:
        case KRAFT_PRE_CANDIDATE:
            /* A SUPERSEDED INVITATION IS REFUSED.  The adoption above
             * passes a term at or below ours untouched, so an invitation
             * from a leader whose term this node has already moved past
             * would otherwise start a campaign that serves no transfer
             * and bumps the term once more.  This node's log is not
             * behind such a leader's, so the judgement check below
             * cannot catch it: the term alone refuses it. */
            if (rpc->term < kraftNodeTermRelaxed(state->self)) {
                rpcTimeoutNowDeclineStructural_(state, rpc);
                kraftLogLine("[KRAFT-TRANSFER] TimeoutNow REFUSED: the "
                             "invitation's term %" PRIu64
                             " is below ours (%" PRIu64
                             ") — a superseded transfer; declined on the "
                             "return leg\n",
                             (uint64_t)rpc->term,
                             (uint64_t)kraftNodeTermRelaxed(state->self));
                return false;
            }

            /* THE JUDGEMENT THE INVITATION NAMES.  A log behind the
             * inviter's last entry under the vote rule (term first) does
             * not hold the entries the inviter's gate credited — its
             * process restarted with a shorter log, or it acknowledged
             * entries it does not hold — and the inviter would deny its
             * vote.  Declined instead of campaigned on; a frame with no
             * pair, (0, 0), is never ahead. */
            if (rpcTimeoutNowJudgementAhead_(state, rpc)) {
                kraftNoteTimeoutNowDeclinedBehind();
                rpcTimeoutNowDeclineStructural_(state, rpc);
                return false;
            }

            D("Received TimeoutNow RPC (role=%s) - immediately starting "
              "election",
              kraftRoles[timeoutNowRole]);
            /* THE CAMPAIGN IS THIS FRAME'S OWN ACT ON THE STATE'S OWNER
             * (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER: the frame and the
             * election pass are one thread), so it runs here, inline.
             *
             * TALLY THE VERIFIED OUTCOME, NOT THE INTENT.
             * kraftRpcRequestVote refuses without any role change for a
             * non-voting learner, under the learner rule, or on a
             * term/vote persist failure.  In all of them the
             * transferring leader has frozen its writes and is waiting
             * on an election that will never start. */
            if (kraftRpcRequestVote(state)) {
                kraftNoteTimeoutNowHonored();
                return true;
            }

            /* STRUCTURAL: it will refuse again on every tick, so the
             * invitation is ended here — counted, and answered on the
             * return leg while the frame (the inviter and its term) is
             * in scope, so the leader unfreezes its writes now instead
             * of inferring the refusal from an election timeout. */
            kraftNoteCampaignIntentDropped();
            rpcTimeoutNowDeclineStructural_(state, rpc);
            kraftLogLine(
                "[KRAFT-INTEGRITY] TimeoutNow ACCEPTED but no election "
                "started and the refusal is STRUCTURAL (learner, a lost "
                "log derivation, persist failure) — declined on the return "
                "leg so the sending leader unfreezes its writes\n");
            return false;
        case KRAFT_CANDIDATE:
            D("TimeoutNow while CANDIDATE: an election is already in "
              "flight at term %" PRIu64 " — nothing to start",
              (uint64_t)kraftNodeTermRelaxed(state->self));
            kraftNoteTimeoutNowRefused();
            return false;
        case KRAFT_LEADER:
        default:
            kraftNoteTimeoutNowRefused();
            kraftLogLine("[KRAFT-INTEGRITY] TimeoutNow REFUSED at role %s "
                         "(our term=%" PRIu64 ", RPC term=%" PRIu64
                         "): a leader asked to depose itself by another node's "
                         "request — stale transfer, or two nodes believe they "
                         "lead this group\n",
                         kraftRoles[timeoutNowRole],
                         (uint64_t)kraftNodeTermRelaxed(state->self),
                         (uint64_t)rpc->term);
            return false;
        }
    } else if (rpc->cmd == KRAFT_RPC_INSTALL_SNAPSHOT) {
        /* THE RECEIVER OF THE INSTALL (Raft §7) — the whole state machine
         * is the install section below (rpcInstallReceive_): §5.1 first,
         * the stale frame answered with our term, the term's leader
         * stamped, the assembled payload and the authority proven, the
         * covered pair judged against this log, the installing level, the
         * embedder's hook, and the completion that raises and answers
         * INSTALL_OK. */
        return rpcInstallReceive_(state, rpc, status);
    } else if (rpc->cmd == KRAFT_RPC_READ_INDEX) {
        /* Forwarded readIndex request (Raft §6.4).  Read-only: the leader
         * runs its readIndex protocol and replies the confirmed index; a
         * non-leader replies failure so the requester re-resolves.  Handled
         * role-agnostically (like RequestVote) since the request can arrive
         * at any role and the readIndex confirmation gate is the safety
         * boundary, not a term update on a read.
         *
         * §5.1 still applies to the TERM the request carries: a requester
         * forwarding at a strictly newer term proves we are behind, and
         * a stale leader that skipped this check would keep serving the
         * read from its own deposed position. */
        if (!kraftAdoptHigherTermOnForward(state, rpc)) {
            return false;
        }
        kraftReadIndexForwardReceive(state, rpc);
        return true;
    } else if (rpc->cmd == KRAFT_RPC_READ_INDEX_RESP) {
        /* Forwarded readIndex reply arriving back at the requester — hand to
         * the embedder hook to resolve the parked read.
         *
         * A RESPONSE is explicitly in scope for §5.1 ("If RPC request or
         * response contains term T > currentTerm"), and this one comes
         * from the node we believe leads the group — so it is one of the
         * most authoritative term signals we receive. */
        if (!kraftAdoptHigherTermOnForward(state, rpc)) {
            return false;
        }
        kraftReadIndexForwardRespReceive(state, rpc);
        return true;
    } else if (rpc->cmd == KRAFT_RPC_PROPOSAL_FORWARD) {
        /* Forwarded write proposal: the leader appends the carried entry
         * bytes through its normal submit path (the owner's own mint)
         * and replies the assigned [first, last] range; a non-leader
         * replies failure so the requester re-resolves the leader.
         * Handled role-agnostically (like READ_INDEX) since the request
         * can arrive at any role — the IS_LEADER check inside Receive is
         * the safety boundary.
         *
         * §5.1 on the carried term first, and it matters MORE here than
         * on the read path: without it a deposed leader could accept a
         * forwarded proposal and append it under its stale term. */
        if (!kraftAdoptHigherTermOnForward(state, rpc)) {
            return false;
        }
        kraftProposalForwardReceive(state, rpc);
        return true;
    } else if (rpc->cmd == KRAFT_RPC_PROPOSAL_FORWARD_RESP) {
        /* Forwarded proposal reply arriving back at the requester — hand
         * to the embedder hook to resolve the pending await.  §5.1 on the
         * response term for the same reason as READ_INDEX_RESP: it comes
         * from the node we believe leads the group. */
        if (!kraftAdoptHigherTermOnForward(state, rpc)) {
            return false;
        }
        kraftProposalForwardRespReceive(state, rpc);
        return true;
    }

    /* "If RPC request or response contains term T > currentTerm: set
     * currentTerm = T, convert to follower (§5.1)" */
    if (!kraftAdoptHigherTermIfAny(state, rpc)) {
        return false;
    }

    /* APPEND_ENTRIES ONLY — the reset condition is a rule, not a
     * convenience, and the comment that stood here ("reaching here
     * already proves an AppendEntries arrived at our own term") was
     * simply FALSE.  The dispatcher above early-returns for
     * RequestVote, PreVote, TimeoutNow, InstallSnapshot and all four
     * forward channels; everything ELSE falls through to this block —
     * which is to say AppendEntries *plus every reply command in the
     * protocol*: VOTE_REPLY_GRANTED/DENIED, PREVOTE_REPLY_GRANTED/
     * DENIED, APPEND_ENTRIES_REPLY_OK/IDX_TERM_MISMATCH/TERM_MISMATCH,
     * INSTALL_SNAPSHOT_REPLY_OK.  Eight of the nine were not evidence
     * of a leader at all, and two of them are the OPPOSITE of evidence
     * (a peer DENYING us).  Both consequences are real:
     *
     *   - SPURIOUS ELECTION-TIMER RESET.  Figure 2 restarts the
     *     election timeout on AppendEntries from the current leader or
     *     on granting a vote — not on "some peer answered".  A
     *     CANDIDATE that stopped its election slot on purpose had it
     *     silently re-armed by its own peers' vote replies.
     *   - FABRICATED §9.6 LIVENESS.  Worse, because the pre-vote
     *     refusal now READS this stamp: a PRE_CANDIDATE's own denial
     *     replies stamped "a current-term leader is live" on the very
     *     node that had just failed to find one, so a leaderless group
     *     running simultaneous pre-vote rounds cross-stamped itself
     *     into mutual refusal.  The refusal window (one minimum
     *     election timeout) then sat on top of the candidate backoff
     *     cadence, damping exactly the rounds that needed to succeed.
     *
     * Only a current-term AppendEntries proves a current-term leader.
     * Raft admits one leader per term, so an AppendEntries at our own
     * term is that proof and nothing else in the protocol is. */
    if (rpc->cmd == KRAFT_RPC_APPEND_ENTRIES && !IS_LEADER(state->self) &&
        rpc->term == kraftNodeTermRelaxed(state->self)) {
        state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_AGAIN);
        /* Track when we last heard from the leader (for pre-vote decisions).
         *
         * BOTH stamps, and the state-scoped one is NOT optional.  The
         * per-node stamp is skipped whenever `state->leader` is NULL —
         * which the term-adoption block above sets on EVERY adoption —
         * so during a term storm the §9.6 pre-vote refusal lost its
         * clock precisely when it was needed.  The state-scoped stamp
         * is unconditional within this arm: an AppendEntries at our own
         * term proves a legitimate current-term leader is alive,
         * whether or not we have yet resolved which node it is.
         *
         * MONOTONIC, matching the compare in the §9.6 gate. */
        rpcLeaderContactRaise_(state, intakeStampMs);
        if (state->leader) {
            rpcContactRaise_(state->leader, intakeStampMs);
        }
    }

    /* ACQUIRE, ONE load: THE per-role dispatch, on the state's owner, the
     * one thread that also runs every role transition (BECOME, rpc.h).
     * The trace and the switch must name the same role, so they read
     * the same local. */
    const kraftRole processRole = kraftNodeRoleAcquire(state->self);
    D("Processing %s as %s", kraftRpcCmdName((uint64_t)rpc->cmd),
      kraftRoles[processRole]);
    switch (processRole) {
    case KRAFT_FOLLOWER:
        return kraftRpcProcessFollower(state, rpc, status);
    case KRAFT_PRE_CANDIDATE:
        /* PRE_CANDIDATE uses same processing as CANDIDATE */
        return kraftRpcProcessCandidate(state, rpc, status);
    case KRAFT_CANDIDATE:
        return kraftRpcProcessCandidate(state, rpc, status);
    case KRAFT_LEADER:
        return kraftRpcProcessLeader(state, rpc, status);
    default:
        assert(NULL);
    }
}

/* ====================================================================
 * Appending to persistent log
 * ==================================================================== */
kvidxError kraftLogAppendRow(kraftState *state, kraftRpcUniqueIndex index,
                             kraftTerm term, kraftStorageCmd cmd,
                             const void *data, uint64_t len) {
    D("APPENDING TO LOG WITH INDEX, TERM, DATA, LEN, CMD: %" PRIu64 ", %" PRIu64
      ", %p, %" PRIu64 ", (%d)",
      index, term, data, len, cmd);
    /* THE CHAIN FOLLOWS THE ROW (kraft.h, `logChain`): vouched BEFORE the
     * insert, so the first step on a vector nobody vouched for reads the
     * store without this row; staged AFTER it, only for a row that landed,
     * and published at the bracket's commit (or at once with none open). */
    chainVouch_(state);
    const kvidxError inserted =
        kvidxInsertRow(KRAFT_ENTRIES(state), index, term, cmd, data, len);
    if (inserted == KVIDX_OK) {
        chainStageAppend_(state, index, term, (uint64_t)cmd, data, len);
        if (state->logChain.brackets == 0) {
            /* The row's own transaction: its commit's answer is unread. */
            state->logChain.answered = false;
        }
    }
    /* THE STORE ONLY.  The log tail (currentIndex, currentTerm) is NOT
     * restated here: INV-LOG-TAIL-DURABLE (kraft.h, `currentIndex`) puts
     * every restatement AFTER the commit that makes the row durable, at
     * each caller's own terminal — the leader after leaderLogTxnCommit,
     * the follower in followerLogTxnCommit, and every caller of
     * kraftLogAppendDurable after it returns true.  Restating per insert,
     * inside an open transaction, published indexes a later abort then
     * took back. */
    return inserted;
}

/* THE ONE DOOR'S ONE BODY (contract at the declarations in rpc.h): the
 * mutation the caller names, alone in a transaction this call opens.
 * The shape is the follower's terminal (rpcFollower.c,
 * followerLogTxnCommit) for a transaction of one statement: the token is
 * taken before the terminal, both terminals publish, and a failed
 * statement or commit is aborted so the connection is usable again and
 * nothing of the statement survives.  A refused Begin opened nothing and
 * so has no terminal of its own to publish. */
typedef enum kraftLogDoorStatement {
    KRAFT_LOG_DOOR_INSERT = 0,
    KRAFT_LOG_DOOR_REMOVE_THROUGH,
    KRAFT_LOG_DOOR_REMOVE_FROM,
} kraftLogDoorStatement;

typedef struct kraftLogDoorRow {
    kraftRpcUniqueIndex index; /* the row's index, or the range's bound */
    kraftTerm term;
    kraftStorageCmd cmd;
    const void *data;
    uint64_t len;
} kraftLogDoorRow;

static bool kraftLogDoor_(kraftState *state, const kraftLogDoorStatement stmt,
                          const kraftLogDoorRow *row,
                          kraftSubmitRefusal *out_why) {
    if (out_why) {
        *out_why = KRAFT_SUBMIT_REFUSAL_NONE;
    }
    /* THE DOOR IS DURABLE inside a membership round (any statement) and
     * for the insert of a configuration entry (GENESIS, FORCED).  A
     * removal is exempt outside a round: a REMOVE_THROUGH follows a CUT
     * record the device takes before it, and every REMOVE_FROM caller (the
     * install's completion, the boot's completions, the resume) follows a
     * FULL record a later boot completes from, so neither scans its range
     * or flushes in steady state. */
    const bool durable = kraftOperatingUnderJointConsensusAny(state) ||
                         (stmt == KRAFT_LOG_DOOR_INSERT &&
                          kraftStorageCmdIsConfiguration((uint64_t)row->cmd));
    const kvidxError begun = durable
                                 ? kvidxBeginTxnDurable(KRAFT_ENTRIES(state))
                                 : kvidxBeginTxn(KRAFT_ENTRIES(state));
    if (begun != KVIDX_OK) {
        /* The Begin's own class: BEGIN_FOREIGN only for another owner's
         * bracket, else STORE_BUSY, STORE_FAILED or STORE_CLOSED. */
        if (out_why) {
            *out_why = kraftSubmitRefusalOfBegin(begun);
        }
        return false;
    }
    /* THE DOOR'S BRACKET IS A CHAIN BRACKET: the statement's
     * chain change is staged, published at the commit, dropped at either
     * abort. */
    kraftLogChainBracketOpen(state);
    bool done = false;
    kraftSubmitRefusal statementWhy = KRAFT_SUBMIT_REFUSAL_OTHER;
    switch (stmt) {
    case KRAFT_LOG_DOOR_INSERT: {
        /* The insert's own class: INDEX_OCCUPIED only for an occupied
         * index, else its store class. */
        const kvidxError inserted = kraftLogAppendRow(
            state, row->index, row->term, row->cmd, row->data, row->len);
        done = inserted == KVIDX_OK;
        statementWhy = kraftSubmitRefusalOfInsert(inserted);
        break;
    }
    case KRAFT_LOG_DOOR_REMOVE_THROUGH:
        done = kvidxRemoveBeforeNInclusive(KRAFT_ENTRIES(state),
                                           (uint64_t)row->index);
        break;
    case KRAFT_LOG_DOOR_REMOVE_FROM:
        done = kraftLogTrimFrom(state, row->index);
        break;
    }
    if (!done) {
        kvidxAbort(KRAFT_ENTRIES(state));
        kraftLogChainBracketClose(state, false);
        kraftLogTxnWakePublish();
        if (out_why) {
            *out_why = statementWhy;
        }
        return false;
    }
    if (!kvidxCommit(KRAFT_ENTRIES(state))) {
        kvidxAbort(KRAFT_ENTRIES(state));
        kraftLogChainBracketClose(state, false);
        kraftLogTxnWakePublish();
        if (out_why) {
            *out_why = KRAFT_SUBMIT_REFUSAL_TXN_COMMIT_FAILED;
        }
        return false;
    }
    kraftLogChainBracketClose(state, true);
    if (stmt == KRAFT_LOG_DOOR_REMOVE_THROUGH) {
        /* The rows at or below the cut are gone from the store; the
         * vector already rebased at the bound when the bound was placed
         * (kraftStateTruncateBefore), so this rebase is that one's echo —
         * a no-op unless the bound moved without it (the boot's completion
         * of an interrupted cut, rebased again by the boot fold). */
        chainRebaseAtBound_(state);
    }
    kraftLogTxnWakePublish();
    return true;
}

bool kraftLogAppendDurable(kraftState *state, kraftRpcUniqueIndex index,
                           kraftTerm term, kraftStorageCmd cmd,
                           const void *data, uint64_t len,
                           kraftSubmitRefusal *out_why) {
    const kraftLogDoorRow row = {
        .index = index, .term = term, .cmd = cmd, .data = data, .len = len};
    return kraftLogDoor_(state, KRAFT_LOG_DOOR_INSERT, &row, out_why);
}

bool kraftLogRemoveDurable(kraftState *state, const kraftLogRemoveRange range,
                           const kraftRpcUniqueIndex n,
                           kraftSubmitRefusal *out_why) {
    const kraftLogDoorRow row = {.index = n};
    return kraftLogDoor_(state,
                         range == KRAFT_LOG_REMOVE_THROUGH
                             ? KRAFT_LOG_DOOR_REMOVE_THROUGH
                             : KRAFT_LOG_DOOR_REMOVE_FROM,
                         &row, out_why);
}

/* ====================================================================
 * The install (Raft §7): the receiver's half
 * ==================================================================== */

/* INV-APPLIED-FRONTIER-IS-APPLIED.  `lastApplied` and
 * `materializedIndex` are raised by the apply loop
 * (kraftApplyNextCommittedIndex) as it applies each index, by the
 * embedder's durable seed (kraftStateApplySeedFromDurable), whose
 * contract is an ASSERTION backed by proof of an applied row, and by ONE
 * install completion (kraftStateInstallComplete), whose raise follows the
 * embedder's statement that its store holds the committed prefix through
 * the covered index AND the CUT bound's durable write.  Every reader that
 * treats the applied frontier as proof that an index's effect is present
 * — commit-awaits, readIndex, the boot's applied seed and every capture
 * that licenses a covered index — depends on it.
 *
 * THE RECEIVER'S STATE MACHINE, one place, three steps:
 *
 *   1. kraftRpcProcess's INSTALL_SNAPSHOT arm (rpcInstallReceive_): the
 *      frame's term adopted or refused (§5.1, as AppendEntries), the
 *      sender stamped as this term's leader, the assembled payload
 *      proven present, the authority (`install_apply`) present, and the
 *      covered pair the frame names judged against this log —
 *        - a SEAT installs at `covered >= bound` and only there: below
 *          it the install would lower the seat's vote floor, so the
 *          frame is refused with the floor named;
 *        - any other state is judged by the POSITION PREDICATE
 *          (kraftLogPositionLocked) at the frame's covered position (pair
 *          and chain digest): a log that HOLDS it answers INSTALL_OK at
 *          once and installs nothing — its log already IS the committed
 *          prefix through `covered`; a log that has CUT past it answers
 *          INSTALL_OK naming its own bound's position (pair and digest),
 *          which the leader judges on its own chain; a log that holds the
 *          pair over ANOTHER prefix (the digests differ: two leaders of
 *          one term) takes the committed-conflict disposition, HOLD,
 *          before the hook.  An applied index alone is no such statement
 *          — a member a durability lie left holding a different entry
 *          there has applied it too — so that member reaches the hook,
 *          which refuses its non-empty store and asks the re-host.
 *   2. the INSTALLING LEVEL (the manager's APPLYING state) rises and the
 *      embedder's hook writes the payload.  While it stands the follower
 *      answers NOT-APPENDED to every AppendEntries above its bound
 *      (rpcFollower.c), so no entry applies above a store not yet at
 *      `covered`.
 *   3. kraftStateInstallComplete: the stated result matched against the
 *      frame; the CUT bound made durable FIRST; the body discarded
 *      through the door (kraftLogRemoveDurable) BEFORE anything else
 *      moves — refused, the install is refused with nothing reverted or
 *      raised (Raft §7: a log that did not hold the covered pair holds
 *      nothing the leader's committed prefix needs — every committed
 *      entry of it is at or below `covered` and is in the store now, and
 *      every entry above is uncommitted and conflicting); the body's
 *      configuration transitions reverted; the configuration at the
 *      bound folded whole over an unwound round; commit, applied,
 *      materialized and the store-visible frontier raised to `covered`;
 *      the tail restated; notify_applied / notify_materialized fired
 *      ONCE at `covered`; the level lowered; INSTALL_OK sent to the
 *      frame's leader, resolved by id.  Every refused arm lowers the
 *      level through one call that ANSWERS the leader once, echoing the
 *      covered pair (rpcInstallLower_): floor 0 when the embedder
 *      re-hosts this member, else the covered index — and only while
 *      this member's term is still the install frame's, so the answer
 *      carries the term of the install it answers.  A frame meeting an
 *      install in flight (step 2's level standing) draws no frame: it has
 *      no verified payload of its own, and the leader names its loss by
 *      this member's answer to a later frame (rpcLeader.c).
 *
 * WHY AN INSTALL FROM THE CURRENT-TERM LEADER MAY REPLACE A SEAT BOUND
 * THAT CONFLICTS AT ITS OWN INDEX.  Two different entries at one index
 * cannot both be committed; the leader of term T holds every committed
 * entry (Leader Completeness), and its store at `covered` is the fold of
 * the committed prefix.  A seat bound at or below `covered` whose term
 * differs from the leader's entry there was therefore never committed,
 * and after the install the voter's currency is `(covered, term)`,
 * which IS its log — so the vote-currency check grants exactly the
 * candidates the election restriction admits.  The frame's term gate is
 * the guard against an illegitimate sender. */

/* THE ONE REFUSAL ANSWER to an install, to the node `leaderId` names,
 * resolved inside the readers gate at the send (a PENDING install
 * completes long after its frame is gone): its own command,
 * INSTALL_SNAPSHOT_REPLY_REFUSED, ECHOING THE COVERED PAIR in
 * (previousIndex, previousTerm) whatever that pair's term — the founding
 * entry's is 0, and an install at floor 1 covers it — so the leader reads
 * the answer by its command, never by a field (rpcLeader.c).  `floor`
 * rides `leaderCommit`: the covered index for a refusal of this
 * receiver's own, 0 when this member RE-HOSTS — its store is being
 * dropped, an install now would meet the store being dropped, and its
 * seat announces its own floor when it publishes
 * (kraftStateSeatAnnounceFloor).  A leader this state no longer knows
 * gets nothing: its successor finds this follower through its own probe.
 * True when the answer was handed to the transport.
 *
 * THE ANSWER IS SENT ONLY IN ITS FRAME'S STINT: while this follower's
 * current term is `frameTerm`, the term of the install frame it answers,
 * the gate the seat's announcement applies (kraftStateSeatAnnounceFloor).
 * The answer carries the follower's current term (kraftRpcPopulate), so
 * an install of a gone stint answered after the follower adopted a newer
 * term would reach the newer stint's leader as a current answer and could
 * retire that stint's ARMED install; gated, it is not sent, one
 * `[KRAFT-INSTALL]` line names it, and the gone stint's leader learns the
 * install's loss on its own link or from its stint's seed.
 *
 * `leaderId` is never judged against 0: it is read off the node object
 * that sent the install (the raise requires a resolved source), never off
 * the wire, so 0 is an ordinary id here (an
 * id space may start at 0) and the exact lookup below is the only
 * judgement of whether the leader is known. */
static bool rpcInstallReplyRefused_(kraftState *state,
                                    const kraftNodeId leaderId,
                                    const kraftTerm frameTerm,
                                    const kraftRpcUniqueIndex covered,
                                    const kraftTerm coveredTerm,
                                    const kraftRpcUniqueIndex floor) {
    const kraftTerm currentTerm = kraftNodeTermRelaxed(state->self);
    if (currentTerm != frameTerm) {
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": the refusal of the install of (%" PRIu64 ",%" PRIu64
                     ") from node %" PRIu64 " is not sent — the install's "
                     "frame was of term %" PRIu64 " and this node is at "
                     "term %" PRIu64 "\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)covered,
                     (uint64_t)coveredTerm, (uint64_t)leaderId,
                     (uint64_t)frameTerm, (uint64_t)currentTerm);
        return false;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *leader = kraftStateResolvePeer(state, leaderId);
    if (!leader || leader == state->self) {
        return false;
    }
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    /* AFTER Populate, which stamped this node's clock: the answer to an
     * install answers no AppendEntries send.  Populate's term is
     * `frameTerm`, by the gate above. */
    reply.timestamp = 0;
    reply.cmd = (kraftRpcCmd)KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED;
    reply.previousIndex = covered;
    reply.previousTerm = coveredTerm;
    reply.leaderCommit = floor;
    return kraftRpcSendSingle(state, &reply, leader);
}

/* THE LEVEL LOWERED, on every exit of an install that rose: the manager
 * back to IDLE with its sink discarded, the pending record cleared,
 * and a refusal counted when the install did not complete.
 *
 * A REFUSED INSTALL ANSWERS ITS LEADER HERE, AT MOST ONCE, AND ONLY IN
 * ITS FRAME'S STINT: every install that rose lowers exactly once (the
 * level is raised once per install, and each refused arm returns through
 * this call), the answer is sent only while this node's term is still the
 * install frame's (rpcInstallReplyRefused_), and it names the
 * install's own covered pair from the pending record, which the lowering
 * leaves in place for the answer and for the re-host that may follow.
 * `answerFloor` is the answer's floor (rpcInstallReplyRefused_).  True
 * when a refusal's answer was handed to the transport. */
static bool rpcInstallLower_(kraftState *state, const bool refused,
                             const kraftRpcUniqueIndex answerFloor) {
    /* Before the level reads IDLE: nobody reads the install's bytes past
     * this point (the hook's reader ends here), and a Begin that claims the
     * manager next meets no standing sink. */
    kraftSnapshotInstallSinkDiscard(&state->snapshots);
    state->snapshots.installVerified = false;
    atomic_store_explicit(&state->snapshots.state, KRAFT_SNAPSHOT_IDLE,
                          memory_order_release);
    state->snapshot.install.pending = false;
    if (!refused) {
        return false;
    }
    atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                              memory_order_relaxed);
    return rpcInstallReplyRefused_(
        state, state->snapshot.install.leaderId,
        state->snapshot.install.frameTerm, state->snapshot.install.covered,
        state->snapshot.install.coveredTerm, answerFloor);
}

/* INSTALL_OK to the node `leaderId` names, resolved inside the readers
 * gate at the send (the frame that carried the install may be long gone
 * when a pending install completes).  A leader this state no longer
 * knows gets nothing: its successor finds this follower at `covered`
 * through its own probe.  The OK names a POSITION (covered, coveredTerm,
 * coveredDigest), so the leader credits it only on its own chain
 * (rpcLeader.c, processInstallOk_). */
static void rpcInstallReplyOk_(kraftState *state, const kraftNodeId leaderId,
                               const kraftRpcUniqueIndex covered,
                               const kraftTerm coveredTerm,
                               const uint64_t coveredDigest) {
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *leader = kraftStateResolvePeer(state, leaderId);
    if (!leader || leader == state->self) {
        kraftLogLine(
            "[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
            ": INSTALL_OK(%" PRIu64 ") has no addressee — node %" PRIu64
            " is unknown here; the next leader's probe finds "
            "this log at the covered index\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            (uint64_t)covered, (uint64_t)leaderId);
        return;
    }
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    /* AFTER Populate, which stamped this node's clock: the answer to an
     * install answers no AppendEntries send. */
    reply.timestamp = 0;
    reply.cmd = KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK;
    reply.previousIndex = covered;
    reply.previousTerm = coveredTerm;
    reply.previousDigest = coveredDigest;
    reply.visibleIndex = kraftStateVisibleIndexAcquire(state);
    kraftRpcSendSingle(state, &reply, leader);
}

bool kraftStateSeatAnnounceFloor(kraftState *state, const kraftNodeId leaderId,
                                 const kraftTerm term) {
    /* No judgement of `leaderId` against 0: it names the node that sent
     * the refused install (an ordinary id, possibly 0), and a record that
     * never raised an install carries frame term 0, refused here. */
    if (!state || !state->self || term == 0 ||
        kraftNodeTermRelaxed(state->self) != term) {
        return false;
    }
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    const kraftSnapshotBoundShape shape = state->snapshot.boundShape;
    pthread_mutex_unlock(&state->logReadLock);
    if (shape != KRAFT_BOUND_SHAPE_SEAT || bound == 0) {
        return false;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftNode *leader = kraftStateResolvePeer(state, leaderId);
    if (!leader || leader == state->self) {
        return false;
    }
    /* The SEAT gate's own refusal (rpcFollower.c), sent unasked: the
     * frame a heartbeat would draw, naming the bound as the floor — a
     * log-match refusal, never an install's answer, which has its own
     * command (rpcInstallReplyRefused_).  It answers no send either,
     * so its stamp is 0, overwritten AFTER Populate stamped this node's
     * clock: a clock reading exceeds every send stamp, and would read to
     * the leader as the answer to a frame sent after its install
     * (leaderInstallLostOnLink_, rpcLeader.c). */
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    reply.timestamp = 0;
    reply.cmd = KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH;
    reply.leaderCommit = bound;
    return kraftRpcSendSingle(state, &reply, leader);
}

uint64_t kraftStateInstallPendingGeneration(const kraftState *state) {
    if (!state || !state->snapshot.install.pending) {
        return 0;
    }
    return state->snapshot.install.generation;
}

static _Atomic uint64_t g_kraft_install_done_stale = 0;

uint64_t kraftInstallDoneStaleTotal(void) {
    return atomic_load_explicit(&g_kraft_install_done_stale,
                                memory_order_relaxed);
}

bool kraftStateInstallDone(kraftState *state, const uint64_t generation,
                           const bool installed, kraftSnapshotBound *result) {
    if (!state || !state->self) {
        kraftSnapshotBoundRelease(result);
        return false;
    }
    const bool pending = state->snapshot.install.pending;
    const uint64_t standing = state->snapshot.install.generation;
    if (generation == 0 || !pending || generation != standing) {
        atomic_fetch_add_explicit(&g_kraft_install_done_stale, 1,
                                  memory_order_relaxed);
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": INSTALL_DONE REFUSED arm=%s — the completion names "
                     "install generation %" PRIu64 ", this state's is %" PRIu64
                     " (%s); nothing raised, the result released "
                     "(kraftInstallDoneStaleTotal)\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId,
                     !pending ? "none_pending" : "stale_generation", generation,
                     standing, pending ? "pending" : "lowered");
        kraftSnapshotBoundRelease(result);
        return false;
    }
    return kraftStateInstallComplete(state, installed, result);
}

bool kraftStateInstallComplete(kraftState *state, const bool installed,
                               kraftSnapshotBound *result) {
    if (!state || !state->self || !state->snapshot.install.pending) {
        kraftSnapshotBoundRelease(result);
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftStateInstallComplete");
    const kraftNodeId leaderId = state->snapshot.install.leaderId;
    const kraftRpcUniqueIndex covered = state->snapshot.install.covered;
    const kraftTerm coveredTerm = state->snapshot.install.coveredTerm;
    const uint64_t coveredDigest = state->snapshot.install.coveredDigest;

    if (!installed) {
        /* A refused result whose shape is SEAT is the embedder's statement
         * that it RE-HOSTS this member (contract at install_apply): the
         * answer names floor 0, and the seat names its own. */
        const bool rehost = result && result->shape == KRAFT_BOUND_SHAPE_SEAT;
        /* From this answer on, the seat's announcement is the one floor
         * this member owes the refused install's leader
         * (kraftState.rehostAnsweredTerm): the disposition goes silent to
         * frames of that install's term until an install lands here.  A
         * later term's leader still draws the floor — this state may be put
         * back live, and that leader must learn the install it owes. */
        if (rehost) {
            state->rehostAnsweredTerm = state->snapshot.install.frameTerm;
        }
        kraftSnapshotBoundRelease(result);
        const bool answered =
            rpcInstallLower_(state, true, rehost ? 0 : covered);
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": the install of (%" PRIu64 ",%" PRIu64
                     ") was REFUSED by its hook — nothing raised; %s %s\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)covered,
                     (uint64_t)coveredTerm,
                     answered ? "answered"
                              : "not answered (its leader is unknown here, "
                                "its term has passed, or its send was "
                                "refused):",
                     rehost ? "floor 0, the member re-hosts"
                            : "with the covered index as its floor");
        return false;
    }

    /* THE STATEMENT MUST BE THE FRAME'S.  The hook states what it wrote;
     * a covered pair other than the one the leader named, or a
     * configuration that names nothing at a nameable epoch, is a store
     * this library cannot account for. */
    if (!result || result->index != covered || result->term != coveredTerm ||
        !result->config || result->configLen == 0 ||
        result->configLen > UINT32_MAX || result->epoch.index == 0 ||
        result->epoch.index > result->index) {
        kraftLogLine(
            "[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
            ": the install hook stated (%" PRIu64 ",%" PRIu64
            ") epoch=(%" PRIu64 ",%" PRIu64 ") for a frame naming (%" PRIu64
            ",%" PRIu64 ") — REFUSED, nothing raised\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
            result ? (uint64_t)result->index : 0,
            result ? (uint64_t)result->term : 0,
            result ? (uint64_t)result->epoch.term : 0,
            result ? (uint64_t)result->epoch.index : 0, (uint64_t)covered,
            (uint64_t)coveredTerm);
        kraftSnapshotBoundRelease(result);
        rpcInstallLower_(state, true, covered);
        return false;
    }

    /* THE BOUND NEVER REGRESSES (it may have moved while the store work
     * ran only by a truncation, which never passes lastApplied — so this
     * is the guard, not a path). */
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex standing = state->snapshot.lastIncludedIndex;
    pthread_mutex_unlock(&state->logReadLock);
    if (covered < standing) {
        kraftSnapshotBoundRelease(result);
        rpcInstallLower_(state, true, covered);
        return false;
    }

    /* [D] THE CUT BOUND DURABLE BEFORE ANY RAISE AND BEFORE THE BODY
     * GOES.  Refused → nothing raised, nothing deleted: the store holds
     * the payload at its floor, which a later install or the body's own
     * entries supersede idempotently.  ITS DIGEST IS THE FRAME'S (PD-5):
     * the covered position's chain digest every chunk of the install
     * restated, recorded at the level's rise — never the hook's
     * statement, which names the store, not the producer's chain. */
    result->shape = KRAFT_BOUND_SHAPE_CUT;
    result->digest = coveredDigest;
    /* THE ACKNOWLEDGED FLOOR RIDES THE BOUND
     * (kraftStateBoundStampAcknowledged): a REBUILD latched on this state,
     * whose body goes below, leaves the floor its acknowledgements reached
     * on the record and, once the bound is seated, on the state. */
    kraftStateBoundStampAcknowledged(state, result);
    if (!kraftStatePersistSnapshotBound(state, result)) {
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": the CUT bound (%" PRIu64 ",%" PRIu64
                     ") could not be made durable — the install is "
                     "refused, nothing raised\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)covered,
                     (uint64_t)coveredTerm);
        kraftSnapshotBoundRelease(result);
        rpcInstallLower_(state, true, covered);
        return false;
    }

    /* THE BODY GOES WHOLE (step 1 established it does not hold the
     * covered pair), THROUGH THE DOOR and BEFORE anything else moves: the
     * removal is its own transaction, so it never rides one another
     * holder stands on this log, and a refused or failed removal removed
     * nothing.  The install is then REFUSED with nothing reverted, raised
     * or published in memory — the group as it was, the leader's next
     * install re-driving it.  The one durable trace is the CUT bound
     * above, beside the intact body: the same shape as a crash between
     * that write and this removal.  A boot in that window COMPLETES it
     * (boundSeatCut_'s install arm: the body removed, the bound seated);
     * live, the next install finds this member's store holding the
     * payload, is refused NOT_EMPTY and asks the forget machine, whose
     * SEAT record replaces the stale CUT record before the store goes. */
    kraftSubmitRefusal bodyWhy = KRAFT_SUBMIT_REFUSAL_NONE;
    if (!kraftLogRemoveDurable(state, KRAFT_LOG_REMOVE_FROM, 1, &bodyWhy)) {
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": the install of (%" PRIu64 ",%" PRIu64
                     ") is REFUSED — its body removal was refused by the "
                     "log (%s), nothing removed, reverted or raised; the "
                     "durable CUT bound stands beside the intact body until "
                     "the next install's forget replaces it or a boot "
                     "completes it\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)covered,
                     (uint64_t)coveredTerm, kraftSubmitRefusalName(bodyWhy));
        kraftSnapshotBoundRelease(result);
        rpcInstallLower_(state, true, covered);
        return false;
    }
    /* With the rows gone, every configuration transition the body's
     * uncommitted entries applied is reverted exactly as a truncation
     * reverts them.  The revert reads only the in-memory undo journal, so
     * it reads after the removal what it read before it. */
    kraftRpcConfigUndoRollbackFrom(state, 1);

    /* THE BOUND IN MEMORY, then the configuration at it: from the instant
     * the configuration names members, the vote-currency floor already
     * stands.  The record keeps its own copy; the fold reads it. */
    pthread_mutex_lock(&state->logReadLock);
    state->snapshot.lastIncludedIndex = covered;
    state->snapshot.lastIncludedTerm = coveredTerm;
    state->snapshot.lastIncludedDigest = coveredDigest;
    state->snapshot.boundShape = KRAFT_BOUND_SHAPE_CUT;
    kraftStateSnapshotBoundPublish(state);
    state->snapshot.boundEpoch = result->epoch;
    state->snapshot.boundEpochDigest = result->epochDigest;
    zfree(state->snapshot.boundConfig);
    state->snapshot.boundConfig = result->config;
    state->snapshot.boundConfigLen = result->configLen;
    result->config = NULL;
    result->configLen = 0;
    /* THE CHAIN RESET AT THE INSTALLED BOUND, in the hold that places it:
     * the body went whole above, so the vector is empty, seeded at the
     * producer's digest at `covered`, and every later entry folds from it
     * (PD-2: equal to the producer's chain at every index above). */
    chainResetLocked_(state, covered, coveredDigest);
    pthread_mutex_unlock(&state->logReadLock);
    const kraftViewConfigEpoch epoch = state->snapshot.boundEpoch;
    if (!configWholeFold_(
            state, epoch.index, epoch.term, state->snapshot.boundEpochDigest,
            /*overridesOpenRound=*/true, state->snapshot.boundConfig,
            (uint32_t)state->snapshot.boundConfigLen)) {
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": the installed configuration at epoch (%" PRIu64
                     ",%" PRIu64 ") did not fold (logged at its arm) — "
                     "the bound and the store stand; the boot restore "
                     "refuses this configuration by name\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)epoch.term,
                     (uint64_t)epoch.index);
    }

    /* THE FRONTIERS, raise-only. */
    if (covered > kraftStateCommitIndexRelaxed(state)) {
        kraftStateCommitIndexStore(state, covered);
    }
    if (covered > kraftStateLastAppliedRelaxed(state)) {
        kraftStateLastAppliedStore(state, covered);
    }
    if (covered >
        atomic_load_explicit(&state->materializedIndex, memory_order_relaxed)) {
        atomic_store_explicit(&state->materializedIndex, covered,
                              memory_order_release);
    }
    kraftStateNoteVisible(state, covered);
    /* A FAILED read keeps the prior tail (the refresh restates nothing
     * from a read never made); the bound placed above is the log's last
     * entry either way, and the next refresh restates it. */
    (void)kraftStateRefreshLogTail(state);

    /* THE DIVERGENCE ENDS HERE.  The log now states the leader's pair at
     * `covered` (the CUT bound above) and the store holds the group's
     * committed rows through it, so a committed-conflict latch standing
     * on this state names a prefix that is gone.  An install that lands
     * IN PLACE (an empty store, no re-host) keeps this state, and a
     * later, distinct conflict on it must count again; the read classes
     * stop refusing from here, and this member's next frame no longer
     * announces a HOLD.  Released after the frontiers, so a reader that
     * sees the latch down sees them.  A re-host this state answered
     * before is answered by this landing too.  THE RECORD ENDS with it
     * (divergence 0, persistState.saveCommittedConflict), after the latch
     * store: a crash between the two, or an end the embedder refused or a
     * power cut lost, leaves a record the next activation ends by its
     * judge — the CUT bound placed above lies at or above d. */
    state->committedConflictFloor = 0;
    state->committedConflictRecordDivergence = 0;
    state->committedConflictRecordStoredTerm = 0;
    state->committedConflictRecordClass =
        KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST;
    state->rehostAnsweredTerm = 0;
    atomic_store_explicit(&state->committedConflictLatch,
                          (uint8_t)KRAFT_COMMITTED_CONFLICT_NONE,
                          memory_order_release);
    if (state->internals.persistState.saveCommittedConflict) {
        (void)state->internals.persistState.saveCommittedConflict(
            state, 0, 0, 0, KRAFT_COMMITTED_CONFLICT_CLASS_TAIL_LOST);
    }

    /* ONE EDGE AT `covered` for every sink keyed on the apply stream,
     * carrying the covered entry's term (kraftStateApplyingTerm): the
     * image stands for every entry through `covered`, and the entry at
     * `covered` is of `coveredTerm`. */
    state->appliedEntryTerm = coveredTerm;
    if (state->internals.data.notify_applied) {
        state->internals.data.notify_applied(state, covered);
    }
    if (state->internals.data.notify_materialized) {
        state->internals.data.notify_materialized(state, covered);
    }

    rpcInstallLower_(state, false, 0);
    atomic_fetch_add_explicit(&g_kraft_install_applied, 1,
                              memory_order_relaxed);
    kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                 ": installed through (%" PRIu64 ",%" PRIu64 ") epoch=(%" PRIu64
                 ",%" PRIu64 ") — the log starts at %" PRIu64 "\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId, (uint64_t)covered,
                 (uint64_t)coveredTerm, (uint64_t)epoch.term,
                 (uint64_t)epoch.index, (uint64_t)covered + 1);
    kraftStateAcknowledgedFloorRaise(state, result->ackIndex, result->ackTerm);
    kraftStateHoldsEndWhereReached(state);
    kraftSnapshotBoundRelease(result);
    rpcInstallReplyOk_(state, leaderId, covered, coveredTerm, coveredDigest);
    return true;
}

/* STEP 1 of the receiver's state machine (the section head above). */
static bool rpcInstallReceive_(kraftState *state, kraftRpc *rpc,
                               kraftRpcStatus *status) {
    kraftSnapshotManager *const mgr = &state->snapshots;

    /* §5.1 FIRST, as on every early-returning arm. */
    if (!kraftAdoptHigherTermOnForward(state, rpc)) {
        return false;
    }
    /* One install at a time: a frame meeting an install in flight (the
     * APPLYING level standing) finds no assembled payload of its own and
     * falls to the no-verified-payload drop below, answered by nothing.
     * The leader learns of it by the install in flight answering first,
     * or, for an install it holds ARMED, by this peer's answer to a later
     * frame (rpcLeader.c, leaderInstallLostOnLink_). */
    const kraftSnapshotState level =
        atomic_load_explicit(&mgr->state, memory_order_acquire);
    if (rpc->term == 0 || rpc->term < kraftNodeTermRelaxed(state->self)) {
        /* A STALE LEADER'S INSTALL: refused with our term, the reply
         * that lets the sender learn it was deposed (the same reply a
         * stale AppendEntries draws).  Its payload is abandoned. */
        kraftSnapshotInstallAbort(mgr);
        atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                                  memory_order_relaxed);
        kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD);
    }

    /* A current-term frame from the term's one leader: a candidate of
     * this term stands down to it, as it would for AppendEntries. */
    if (IS_CANDIDATE(state->self) || IS_PRE_CANDIDATE(state->self)) {
        kraftStepDownToFollower(state);
    }
    if (!IS_FOLLOWER(state->self) || !rpc->src || rpc->src == state->self) {
        kraftNoteInstallSnapshotUnhandled();
        kraftLogLine("[KRAFT-INTEGRITY] InstallSnapshot DROPPED at role %s "
                     "(term=%" PRIu64 "): only a follower takes an install "
                     "from its term's leader\n",
                     kraftRoles[kraftNodeRoleRelaxed(state->self)],
                     (uint64_t)rpc->term);
        kraftSnapshotInstallAbort(mgr);
        return false;
    }
    (void)kraftStateLeaderInstall(state, rpc->src);
    state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_AGAIN);
    /* The leader's contact at the frame's INTAKE, raised only, as an
     * AppendEntries of the term stamps it (kraftRpc.intakeUs). */
    rpcLeaderContactRaise_(state, rpcIntakeStampMs_(state, rpc));

    if (level != KRAFT_SNAPSHOT_INSTALLING || !mgr->installVerified) {
        /* NO ASSEMBLED, VERIFIED PAYLOAD behind the frame. */
        kraftNoteInstallSnapshotUnhandled();
        kraftLogLine("[KRAFT-INTEGRITY] InstallSnapshot DROPPED: no "
                     "verified payload is assembled for it (term=%" PRIu64
                     ", covered=%" PRIu64 ") — the leader re-ships\n",
                     (uint64_t)rpc->term, (uint64_t)rpc->previousIndex);
        return false;
    }
    if (!state->internals.snapshot.install_apply) {
        kraftNoteSnapshotInstallUnauthorised();
        kraftLogLine("[KRAFT-INTEGRITY] InstallSnapshot REFUSED at (%" PRIu64
                     ",%" PRIu64 "): this state declares no install "
                     "authority — nothing raised\n",
                     (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm);
        kraftSnapshotInstallAbort(mgr);
        return false;
    }

    const kraftRpcUniqueIndex covered = rpc->previousIndex;
    const kraftTerm coveredTerm = rpc->previousTerm;
    /* THE COVERED POSITION'S DIGEST, from the frame: one value every chunk
     * of this install restated (the embedder's assembly aborts an install
     * whose chunks disagree), the producer's chain value at `covered`. */
    const uint64_t coveredDigest = rpc->previousDigest;
    if (covered == 0) {
        kraftSnapshotInstallAbort(mgr);
        atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                                  memory_order_relaxed);
        return false;
    }

    /* A LOST DERIVATION TAKES NO INSTALL, AND ANSWERS NONE
     * (kraftStateLogDerivationLost: the chain's `logChain.lost` or the
     * configuration's `configRefoldOwedFrom`): the position predicate
     * below would answer by the pair alone, an install over a log the
     * vector stopped following would seat a bound no fold vouched for, and
     * an install is a follower commit driver, which may not pass a
     * configuration latch.  No reply, counted where the AppendEntries
     * refusal is; each latch is released by its own derivation. */
    if (kraftStateLogDerivationLost(state)) {
        kraftSnapshotInstallAbort(mgr);
        kraftNoteFollowerAppendRefusedSilent();
        return false;
    }

    /* THE POSITION PREDICATE: an equal pair AND an equal chain
     * digest at `covered`, read beside this log's own position there and
     * its CUT bound's, in one hold. */
    pthread_mutex_lock(&state->logReadLock);
    const kraftRpcUniqueIndex bound = state->snapshot.lastIncludedIndex;
    const kraftTerm boundTerm = state->snapshot.lastIncludedTerm;
    const uint64_t boundDigest = state->snapshot.lastIncludedDigest;
    const kraftSnapshotBoundShape shape = state->snapshot.boundShape;
    const kraftLogPositionVerdict position =
        kraftLogPositionLocked(state, covered, coveredTerm, coveredDigest);
    kraftTerm heldTerm = 0;
    uint64_t heldDigest = 0;
    /* Read only for the diagnostics below; a failed read is the UNREAD
     * verdict above, declined before any of them. */
    (void)kraftLogReadPositionAtLocked(state, covered, &heldTerm, &heldDigest);
    pthread_mutex_unlock(&state->logReadLock);

    if (position == KRAFT_LOG_POSITION_UNREAD) {
        /* This log's own position at `covered` could not be read: the
         * install is neither held nor contradicted, so it is declined with
         * no state change and no reply; the leader's next request asks
         * again. */
        kraftSnapshotInstallAbort(mgr);
        return false;
    }

    if (shape == KRAFT_BOUND_SHAPE_SEAT) {
        if (covered < bound) {
            /* BELOW A SEAT'S BOUND: the install would lower the vote
             * floor.  Refused with the floor named, so the leader ships
             * at or above it. */
            kraftSnapshotInstallAbort(mgr);
            atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                                      memory_order_relaxed);
            kraftErrorReplyFloor(KRAFT_RPC_STATUS_REJECTED_IDX_TERM_MISMATCH,
                                 bound);
        }
    } else if (position == KRAFT_LOG_POSITION_DIGEST_DIFFERS) {
        /* A HELD PAIR OVER ANOTHER PREFIX HOLDS, AND IS NOT REPAIRED.
         * This log holds (covered, coveredTerm) with a chain
         * digest the producer's contradicts, so the two logs differ at or
         * below `covered` with equal terms there — two leaders of one term
         * (premise (b) broke), and no copy is provably the group's.  The
         * one committed-conflict disposition HOLDS it (T == s), BEFORE the
         * hook: falling through would meet the hook's non-empty store,
         * whose refusal re-hosts this member onto the installer's lineage
         * — an automatic repair the disposition does not make.  Nothing is
         * installed or answered OK. */
        kraftSnapshotInstallAbort(mgr);
        atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                                  memory_order_relaxed);
        return kraftFollowerPositionConflict(state, rpc, status, covered,
                                             coveredTerm, heldDigest,
                                             coveredDigest);
    } else if (position == KRAFT_LOG_POSITION_COVERED &&
               kraftStateCommittedConflictLatchAcquire(state) !=
                   KRAFT_COMMITTED_CONFLICT_REBUILD) {
        /* A MEMBER LATCHED TO REBUILD ANSWERS NO INSTALL FROM ITS OWN LOG
         * (this arm and HELD's): its log is the contradicted one, so an
         * OK here would credit the leader below the ghost and loop; the
         * install falls through to the hook, whose non-empty store asks
         * the re-host to the leader's statement (the disposition,
         * rpcFollower.c).
         * BELOW THIS LOG'S CUT BOUND: the install names an index this log
         * has already cut, and no digest is held there to compare.  The
         * answer is THE BOUND'S OWN POSITION — the pair and the digest the
         * bound states — never a vacuous OK at `covered`: the leader
         * credits it only on its own chain at the bound (rpcLeader.c), and
         * a leader whose chain differs there re-anchors this peer at the
         * bound, where its next frame's previous position meets the CUT
         * arm's digest compare (rpcFollower.c). */
        kraftSnapshotInstallAbort(mgr);
        rpcInstallReplyOk_(state, rpc->src->nodeId, bound, boundTerm,
                           boundDigest);
        kraftOK();
    } else if ((position == KRAFT_LOG_POSITION_HELD ||
                position == KRAFT_LOG_POSITION_PAIR_ONLY) &&
               kraftStateCommittedConflictLatchAcquire(state) !=
                   KRAFT_COMMITTED_CONFLICT_REBUILD) {
        /* THIS LOG ALREADY IS THE COMMITTED PREFIX THROUGH `covered`: it
         * holds the position — an equal pair AND an equal chain digest,
         * which is an identical prefix through it (the digest folds every
         * predecessor).  NOT "an applied index": a member whose committed
         * prefix a durability lie contradicted has APPLIED a different
         * entry at `covered`, and answering OK there would credit the
         * leader a match over a ghost and clear its install floor.  Such a
         * member holds another pair and falls through to the hook, whose
         * non-empty store asks the re-host.  Nothing is installed here; the
         * leader is told where this follower stands, as a position. */
        kraftSnapshotInstallAbort(mgr);
        rpcInstallReplyOk_(state, rpc->src->nodeId, covered, heldTerm,
                           heldDigest);
        kraftOK();
    }

    /* STEP 2: the level rises, the hook writes. */
    kraftSnapshotState expect = KRAFT_SNAPSHOT_INSTALLING;
    if (!atomic_compare_exchange_strong_explicit(
            &mgr->state, &expect, KRAFT_SNAPSHOT_APPLYING, memory_order_acq_rel,
            memory_order_acquire)) {
        return false;
    }
    mgr->installVerified = false;
    state->snapshot.install.generation++;
    state->snapshot.install.pending = true;
    state->snapshot.install.leaderId = rpc->src->nodeId;
    state->snapshot.install.frameTerm = rpc->term;
    state->snapshot.install.covered = covered;
    state->snapshot.install.coveredTerm = coveredTerm;
    state->snapshot.install.coveredDigest = coveredDigest;

    kraftSnapshotBound result = {0};
    /* THE HOOK READS THE VERIFIED PAYLOAD THROUGH THE ASSEMBLY'S SINK, valid
     * until this install is lowered.  A verified assembly always holds its
     * sink (Finish discards it only on a failed digest); one that does not
     * is refused with nothing changed. */
    kraftSnapshotReader reader = {0};
    if (!kraftSnapshotInstallReader(mgr, &reader)) {
        return kraftStateInstallComplete(state, false, &result);
    }
    const kraftInstallApplyOutcome outcome =
        state->internals.snapshot.install_apply(state, &reader, &result);
    switch (outcome) {
    case KRAFT_INSTALL_APPLY_DONE:
        *status = KRAFT_RPC_STATUS_OK;
        return kraftStateInstallComplete(state, true, &result);
    case KRAFT_INSTALL_APPLY_PENDING:
        /* The store work runs off this thread; the embedder completes on
         * the state's owner (kraftStateInstallDone, naming the
         * generation kraftStateInstallPendingGeneration answered inside
         * the hook).  The level stands until then. */
        kraftSnapshotBoundRelease(&result);
        kraftOK();
    case KRAFT_INSTALL_APPLY_REFUSED:
    default:
        return kraftStateInstallComplete(state, false, &result);
    }
}

/* ONE CHUNK OF AN INSTALL, RECEIVED — contract in rpc.h.
 *
 * THE ORDER, and why each step stands where it does:
 *   1. THE TERM GATE, before the assembly is touched.  A chunk of a term
 *      below this node's is a deposed leader's: it is answered with this
 *      term (the reply a stale AppendEntries draws) and it reaches no
 *      Begin, so it can neither abandon the assembly the current leader
 *      is shipping nor claim the manager for a payload nobody will finish.
 *      A higher term is adopted first (§5.1), as on every arm.
 *   2. Begin, the covered digest's note, the write: the manager's own
 *      rules (snapshot.h) — bytes under one id never change, a chunk at or
 *      below the extent is taken unwritten, a gap is refused.
 *   3. THE EXTENT REPLY, on every outcome past the gate, stating what
 *      every frame states (kraftRpc.installId / installExtent): the sender
 *      learns how far its install reaches here, or that another install
 *      (or none) stands.
 *   4. THE LAST CHUNK AT THE FULL EXTENT proves the digest and hands the
 *      ONE INSTALL_SNAPSHOT frame to kraftRpcProcess, which owns the
 *      install from there.  The reply of step 3 is sent BEFORE the digest
 *      is judged: the sender then holds its whole payload acknowledged
 *      whatever the digest says, and a failed digest (the sink discarded,
 *      nothing answered) is seen by it as an install whose answer never
 *      comes — the loss its armed slot already handles. */
bool kraftRpcInstallChunkReceive(kraftState *state, kraftRpc *rpc,
                                 const kraftSnapshotMeta *meta,
                                 const kraftSnapshotChunk *chunk,
                                 const kraftSnapshotSink *sink,
                                 kraftRpcStatus *status) {
    kraftRpcStatus unread = KRAFT_RPC_STATUS_OK;
    if (!status) {
        status = &unread;
    }
    if (!state || !state->self || !rpc || !meta || !chunk) {
        if (sink && sink->discard) {
            sink->discard(sink->ctx);
        }
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcInstallChunkReceive");
    kraftSnapshotManager *const mgr = &state->snapshots;

    if (rpc->term == 0 || rpc->term < kraftNodeTermRelaxed(state->self)) {
        if (sink && sink->discard) {
            sink->discard(sink->ctx);
        }
        atomic_fetch_add_explicit(&g_kraft_install_refused, 1,
                                  memory_order_relaxed);
        kraftErrorReply(KRAFT_RPC_STATUS_REJECTED_RPC_TERM_TOO_OLD);
    }
    if (!kraftAdoptHigherTermOnForward(state, rpc) || !rpc->src ||
        rpc->src == state->self || IS_LEADER(state->self)) {
        /* No term's leader ships to itself or to another leader of its
         * term: nothing is assembled and nothing answered. */
        if (sink && sink->discard) {
            sink->discard(sink->ctx);
        }
        return false;
    }

    /* The sink is the manager's from here, kept or discarded by Begin. */
    uint64_t extent = 0;
    const bool taken =
        kraftSnapshotInstallBegin(mgr, meta, sink) &&
        kraftSnapshotInstallDigestNote(mgr, rpc->previousDigest) &&
        kraftSnapshotInstallWriteChunk(mgr, chunk, &extent);

    {
        KRAFT_NODE_READERS_HOLD(state);
        kraftNode *const sender = kraftStateResolvePeer(state, rpc->nodeId);
        if (sender && sender != state->self) {
            kraftRpc reply = {0};
            kraftRpcPopulate(state, &reply);
            /* AFTER Populate: the answer to a chunk answers no
             * AppendEntries send. */
            reply.timestamp = 0;
            reply.cmd = (kraftRpcCmd)KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT;
            (void)kraftRpcSendSingle(state, &reply, sender);
        }
    }

    *status = KRAFT_RPC_STATUS_OK;
    if (!taken || !chunk->isLast ||
        extent != chunk->offset + (uint64_t)chunk->length) {
        return taken;
    }
    if (!kraftSnapshotInstallFinish(mgr)) {
        kraftLogLine("[KRAFT-INSTALL] group=%" PRIu64 " node=%" PRIu64
                     ": install %" PRIu64 " FAILED its digest over %" PRIu64
                     " bytes — its sink is discarded and nothing is answered; "
                     "the sender's armed slot retires on its next answered "
                     "frame and ships again\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)meta->snapshotId,
                     extent);
        return false;
    }
    return kraftRpcProcess(state, rpc, status);
}
