#include "rpcCandidate.h"
#include "leadershipTransfer.h" /* stale-transfer clear on BECOME(LEADER) */
#include "readIndex.h"          /* stint-boundary read-round retirement */
#include "rpc.h"       /* kraftLogAppendRow for the §5.4.2 no-op entry */
#include "rpcLeader.h" /* the peer record seed at promotion */
#include <inttypes.h>
#include <stdatomic.h> /* F(term) vacuous init stores */
#include <stdio.h>     /* for printf debugging */

/* See rpc.c for the macro design — KRAFT_VOTE_TRACE compile-time
 * switchable per-file logging for election/vote-credit machinery. */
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
 * THE ELECTION TALLY — one owner, one fold
 * (INV-KRAFT-VOTE-TALLY-SINGLE-OWNER, contract in kraft.h above
 * `kraftVote`).
 *
 * Everything between here and kraftRpcPromoteToLeader below runs on
 * this state's ELECTION OWNER and nowhere else.  A vote reply's only
 * contribution is `kraftElectionBallotPost`, at the bottom of this
 * block: one release store into the sending peer's own slot, then the
 * fold — run by the same owner, because the transport loop routes every
 * frame of the group to it and enters no group's state.
 * ==================================================================== */

/* The round's TERM — the value a ballot's own term must equal for the
 * fold to credit it.  For the REAL vote that is `electionTerm`, which
 * every round advances, so the comparison separates rounds by itself.
 * For PRE-VOTE the rounds share a term by design (§9.6 forbids the
 * probe from moving anyone's term), and separation comes from the
 * owner's RESET edge instead; the per-ballot term is not compared
 * there, exactly as it was not compared before this change. */
static bool electionRoundIsLive_(kraftState *state, bool preVote,
                                 kraftTerm *out_term) {
    const kraftTerm selfTerm = kraftNodeTermRelaxed(state->self);
    if (preVote) {
        /* Reproduces the pre-fix staleness test verbatim: a pre-vote
         * round is spent the moment this node's term moves off the term
         * the round was opened at. */
        if (selfTerm != KRAFT_VOTE(state).preVoteTerm) {
            return false;
        }
        if (out_term) {
            *out_term = KRAFT_VOTE(state).preVoteTerm;
        }
        return true;
    }
    if (KRAFT_VOTE(state).electionTerm == 0) {
        return false;
    }
    if (out_term) {
        *out_term = KRAFT_VOTE(state).electionTerm;
    }
    return true;
}

/* ONE ROUND'S READING: the numbers a single evaluation produced, so
 * every consumer — the decision, the campaign line, the promotion line
 * — quotes ONE arithmetic instead of re-deriving its own.  Build 101's
 * kraft smoke printed `votes=1 >= needed=2` and promoted, because the
 * line's denominator came from the live sets while the decision's came
 * from the published view; a reading that travels with the verdict
 * makes that contradiction unspellable. */
typedef struct electionRoundReading {
    uint32_t votes;      /* the deciding arm's numerator */
    uint32_t needed;     /* the deciding arm's threshold */
    uint32_t electorate; /* the deciding arm's electorate size */
    bool live;           /* was a round open at all */
} electionRoundReading;

/* THE FOLD's walk: (oldCount, newCount) over the LIVE configurations,
 * AND the electorate each of those numerators was drawn from.
 *
 * BUCKETING IS BY MEMBERSHIP, per phase
 * (INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY, at electionTallyApproved_
 * below):
 *   JOINT      — a granting member of C_old counts toward OLD and a
 *                granting member of C_new counts toward NEW, so a voter
 *                named by BOTH sets counts in BOTH.  Raft's joint rule
 *                (Ongaro §4.3) asks two separate questions — does C_old
 *                grant a majority, does C_new grant one — and a member
 *                of both is part of the answer to each.
 *   C_new-only — C_new alone decides, so a voter named by both sets is
 *                credited to NEW and never to OLD, the bucket the phase
 *                has LEFT (crediting it there once exiled every
 *                self-ballot and left the deciding numerator one short
 *                of its own author); an OLD-only voter is credited to
 *                OLD, which decides nothing in this phase.
 *   BASELINE   — OLD alone; nothing is credited to NEW.
 *
 * THE JOINT-START BIT A BALLOT CARRIES IS A READING, NEVER A COUNTING
 * CONDITION.  Raft counts any C_new member's grant, and the grant
 * itself already required this candidate's log to be at least as up to
 * date as the granter's (rpcLogReadIsEqualOrGreaterThanSelf); demanding the
 * bit as well was stricter than Raft — a liveness cost with no safety
 * return.
 *
 * The electorate is re-derived at every pass from the live sets
 * instead of being decided once at admission, so a membership change
 * mid-election moves the tally with it.
 *
 * THE ELECTORATE SIZES COME OUT OF THIS SAME WALK, and that is a
 * SAFETY property rather than a convenience: a threshold computed over
 * one electorate and met by a tally folded from another is not a
 * slightly-wrong threshold, it is no threshold at all.  Counting both
 * here makes `numerator <= denominator` hold BY CONSTRUCTION for every
 * container state a reader can meet — an empty set, a set the
 * published view has not caught up with, a set another mutator is
 * mid-section over — because both numbers describe the same visited
 * nodes.  A node named by BOTH sets contributes to BOTH electorates
 * (which is what `vecPtrCount` on each set always said), and its
 * ballot is credited to a bucket only when it is a member of that
 * bucket's set, so each numerator is a count over a subset of its own
 * denominator. */
static void electionTallyWalk_(kraftState *state,
                               const kraftMembershipView *view, bool preVote,
                               kraftTerm roundTerm, uint32_t *out_old,
                               uint32_t *out_new, uint32_t *out_electorate_old,
                               uint32_t *out_electorate_new) {
    uint32_t oldCount = 0;
    uint32_t newCount = 0;
    uint32_t electorateOld = 0;
    uint32_t electorateNew = 0;
    *out_old = 0;
    *out_new = 0;
    if (out_electorate_old) {
        *out_electorate_old = 0;
    }
    if (out_electorate_new) {
        *out_electorate_new = 0;
    }

    vecPtr *const oldNodes = NODES_OLD_NODES(state);
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    if (!oldNodes && !newNodes) {
        /* A STANDALONE state allocates no membership sets at all, so
         * there is no electorate to walk — a true reading of a state
         * that runs no election, never a zeroed one. */
        return;
    }

    /* THE PHASE COMES FROM THE CALLER'S ONE SNAPSHOT, never from two
     * fresh loads here.  This walk and the approval rule below are two
     * halves of ONE decision, and the code this replaced read the phase
     * TWICE — so a fold landing between them could bucket ballots under
     * the joint rule and approve them under the baseline one, or the
     * reverse.  The view carries the phase INSIDE it exactly so both
     * halves see one configuration (kraft.h, kraftMembershipView).
     *
     * The BALLOT walk still reads the live vecs: a ballot is an atomic
     * word on the voter's own `kraftNode`, which a value-carrying view
     * cannot hold, and this walk is the tolerable class
     * kraftNodeDetach's docblock discharges — it may read a missing or
     * repeated element and it filters on identity either way. */
    const bool joint =
        view ? (view->jointStartIndex != 0 || view->jointEndIndex != 0)
             : kraftOperatingUnderJointConsensusAny(state);
    const bool jointNew = view ? (view->jointEndIndex != 0)
                               : kraftOperatingUnderJointConsensusNew(state);

    /* ONE PASS PER NODE, over OLD then the NEW-only remainder, so a
     * peer named by both sets is visited once and judged by one rule. */
    for (int which = 0; which < 2; which++) {
        vecPtr *const set = which == 0 ? oldNodes : newNodes;
        if (!set) {
            continue;
        }
        void *raw = NULL;
        VEC_PTR_FOREACH(set, idx, raw) {
            if (!raw) {
                continue;
            }
            kraftNode *const node = (kraftNode *)raw;
            const bool rawInOld = oldNodes && vecPtrContains(oldNodes, node);
            if (which == 1 && rawInOld) {
                continue; /* already visited on the OLD pass */
            }
            const bool rawInNew = newNodes && vecPtrContains(newNodes, node);
            /* THE ELECTORATE IS THE VOTERS OF EACH RUN: a learner is a
             * member the fan-out reaches and the quorum never counts,
             * in the numerator or the denominator, by its role in THAT
             * run (a member being promoted counts in C_new alone). */
            const bool voterInOld =
                rawInOld && kraftNodeIsVoterIn(node, KRAFT_RUN_OLD);
            const bool voterInNew =
                rawInNew && kraftNodeIsVoterIn(node, KRAFT_RUN_NEW);

            /* THE DENOMINATOR'S CONTRIBUTION, taken BEFORE any ballot
             * test: a member that has not answered is still a member,
             * and a threshold that shrank with silence would fall to
             * one the moment a round went unanswered. */
            if (voterInOld) {
                electorateOld++;
            }
            if (voterInNew) {
                electorateNew++;
            }
            if (!voterInOld && !voterInNew) {
                continue; /* a learner: no ballot of its own counts */
            }

            const uint64_t ballot = kraftNodeBallotAcquire(node, preVote);
            if (!KRAFT_BALLOT_PRESENT(ballot)) {
                continue;
            }
            if (!preVote && KRAFT_BALLOT_TERM(ballot) != roundTerm) {
                /* The stale-reply filter, read where the DECISION is
                 * taken rather than where the frame arrived. */
                kraftNoteVoteBallotStaleDropped();
                continue;
            }

            /* MEMBERSHIP DECIDES THE BUCKETS; the phase decides only
             * which of them a voter named by both sets reaches.
             *
             * NEW is credited in either joint phase to any member of
             * C_new, whatever the ballot's joint-START bit says — the
             * bit is a reading (see the walk's docblock), and in the
             * C_new-only phase it is trivially set for every framed
             * ballot anyway, because the END's append zeroed the START
             * index the frame is compared against.  Outside a joint
             * phase NEW decides nothing and is credited nothing.
             *
             * OLD is credited to any member of C_old EXCEPT, in the
             * C_new-only phase, one C_new also names: there the phase
             * has moved that voter into the NEW bucket while the
             * containers have not swapped yet, and crediting it to OLD
             * as well would put a voter in the bucket the phase has
             * LEFT (INV-ELECTION-SELF-BALLOT-COUNTS-IN-THE-DECIDING-SET,
             * below).  In the JOINT phase both questions are live, so a
             * member of both sets is credited to both — which is
             * INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY's counting half. */
            const bool creditNew = joint && voterInNew;
            const bool creditOld = voterInOld && !(jointNew && voterInNew);
            if (creditNew) {
                newCount++;
            }
            if (creditOld) {
                oldCount++;
            }
            if (creditNew || creditOld) {
                /* One ballot folded, however many buckets it reached. */
                kraftNoteVoteBallotFolded();
            }
        }
    }

    *out_old = oldCount;
    *out_new = newCount;
    if (out_electorate_old) {
        *out_electorate_old = electorateOld;
    }
    if (out_electorate_new) {
        *out_electorate_new = electorateNew;
    }
}

/* THE APPROVAL RULE, evaluated over BOTH configurations in ONE pass.
 *
 *   C_new-only phase  — C_new alone elects (Ongaro §4.1: the latest
 *                       configuration in the log, committed or not);
 *   JOINT             — a majority of C_old AND a majority of C_new;
 *   baseline          — a majority of C_old.
 *
 * ── INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY ────────────────────────
 *
 * While a JOINT_CONSENSUS_START is in this candidate's log and its END
 * is not, a candidate is approved only with majorities of BOTH C_old
 * and C_new (Ongaro §4.3; Raft §6), counted by membership as the walk
 * above does it — a member of both sets in both, the ballot's
 * joint-START bit in neither.  That is the rule the other two quorum
 * consumers already apply over the same view (commit, through
 * `kraftQuorumViewSets`; readIndex confirmation), so elections no
 * longer stand alone as the one reader weaker than Raft.
 *
 * WHY C_old ALONE WAS UNSAFE.  It is safe only when every round
 * changes one member.  With C_old = {A,B,C,X,Y} and C_new = {A,B,C}, a
 * JOINT-phase candidate could win on {C,X,Y} (a majority of C_old)
 * while a C_new-only-phase node won on {A,B} (a majority of C_new):
 * two disjoint electorates, two leaders in one term, entries minted at
 * one (index, term) by both, and a committed entry lost to Log
 * Matching.  A replace in one round ({A,B,C} -> {A,D,E}) splits the
 * same way.  Requiring C_new's majority in the JOINT phase makes the
 * JOINT electorate meet every C_new majority, and C_old's majority
 * makes it meet every baseline majority, so each pair of phases that
 * can coexist in one term shares a voter, and that voter binds one
 * vote per term.
 *
 * A STRENGTHENING, BY CONSTRUCTION: the JOINT arm now approves a
 * subset of what it approved before (old && new implies old), and the
 * other two arms did not move, so no electorate is accepted here that
 * was not accepted before.  The liveness it gives up is Raft's own: a
 * JOINT window whose C_new majority is unreachable does not elect.
 *
 * WHICH SIDE OF THE START A CANDIDATE STANDS ON IS ITS OWN LOG: the
 * JOINT arm is reached only when this state's view carries a START
 * index, which a START takes at APPEND; a candidate that lacks the
 * START is in BASELINE and is judged by C_old, and one that holds the
 * END is in the C_new-only phase.
 *
 * THE PRE-VOTE ROUND USES THIS SAME RULE, in every phase, so a probe
 * is never looser than the election it starts, and never stricter —
 * a probe stricter than its election is a liveness cost with no safety
 * return, and one looser only moves the refusal one round later. */
static bool electionTallyApproved_(kraftState *state,
                                   const kraftMembershipView *view,
                                   uint32_t oldCount, uint32_t newCount,
                                   uint32_t electorateOld,
                                   uint32_t electorateNew,
                                   electionRoundReading *reading) {
    /* THE DENOMINATORS COME FROM THE WALK THAT PRODUCED THE
     * NUMERATORS, and the PHASE from the caller's one snapshot.
     *
     * Those are two different questions and they have two different
     * right answers.  WHICH electorate decides is a configuration fact
     * and must be read once, coherently, from the published view — that
     * much stands.  HOW LARGE that electorate is
     * is a fact about the very nodes this fold just visited, and taking
     * it from anywhere else admits `numerator > denominator`: with the
     * view one configuration behind the live sets (a mutator mid-
     * section, a view build that could not allocate, an embedder that
     * seeded members outside the section), MAJORITY(1) is 1 and this
     * node's OWN self-ballot then carries the round.  That is Election
     * Safety broken on a minority, and the arithmetic that breaks it is
     * a subtraction between two containers, not a race — so it is
     * closed structurally: both numbers describe the same visited
     * nodes, so `oldCount <= electorateOld` and
     * `newCount <= electorateNew` hold by construction, and an empty
     * electorate approves nothing (MAJORITY(0) is 1 and the numerator
     * over an empty set is 0). */
    const uint32_t neededOld = MAJORITY(electorateOld);
    const uint32_t neededNew = MAJORITY(electorateNew);
    const bool oldMajority = oldCount >= neededOld;
    const bool newMajority = newCount >= neededNew;

    const bool jointNew = view ? (view->jointEndIndex != 0)
                               : kraftOperatingUnderJointConsensusNew(state);
    const bool joint =
        view ? (view->jointStartIndex != 0 || view->jointEndIndex != 0)
             : kraftOperatingUnderJointConsensusAny(state);

    /* THE DECIDING ARM NAMES ITSELF, so a diagnostic can quote the pair
     * the decision was actually taken on rather than a second, freshly
     * derived pair that may disagree with it.  In the JOINT phase two
     * arms decide, and the one quoted is the BINDING one — C_new's
     * when C_old's is met and C_new's is not, C_old's otherwise — so a
     * refusal is never printed beside a pair that reads as met. */
    const bool quoteNew = jointNew || (joint && oldMajority && !newMajority);
    if (reading) {
        reading->votes = quoteNew ? newCount : oldCount;
        reading->needed = quoteNew ? neededNew : neededOld;
        reading->electorate = quoteNew ? electorateNew : electorateOld;
    }

    if (jointNew) {
        return newMajority;
    }
    if (joint) {
        return oldMajority && newMajority;
    }
    return oldMajority;
}

/* THE FORCED ELECTORATE'S ROUND (kraft.h, kraftVote.forcedIntent; rpc.h,
 * kraftStateForceConfiguration).  While an electorate is armed, a round —
 * the campaign, the probe and the conversion alike — is approved by a
 * majority of THAT electorate alone, in any joint phase: a FORCE changes
 * who votes and nothing else.
 *
 * The walk is the fold's (OLD, then the NEW-only remainder, so a node
 * named by both sets is visited once), and a present ballot is credited
 * only when its node's identity is a voter of the electorate, with the
 * real round's term filter.  The DENOMINATOR is the electorate's own
 * size, whatever the walk visits: a voter this state holds no object for
 * is counted and never credited, which is stricter and never looser.
 *
 * Safe for one eviction because every majority of C_old meets every
 * majority of C_old less one member (rpc.h); a composed electorate rests
 * on the operator's assertion. */
static bool electionForcedRoundApproved_(kraftState *state, bool preVote,
                                         kraftTerm roundTerm,
                                         electionRoundReading *reading) {
    uint32_t votes = 0;
    vecPtr *const oldNodes = NODES_OLD_NODES(state);
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    for (int which = 0; which < 2; which++) {
        vecPtr *const set = which == 0 ? oldNodes : newNodes;
        if (!set) {
            continue;
        }
        void *raw = NULL;
        VEC_PTR_FOREACH(set, idx, raw) {
            if (!raw) {
                continue;
            }
            kraftNode *const node = (kraftNode *)raw;
            if (which == 1 && oldNodes && vecPtrContains(oldNodes, node)) {
                continue; /* already visited on the OLD pass */
            }
            if (!kraftForcedIntentNamesVoter(state, node->nodeId)) {
                continue;
            }
            const uint64_t ballot = kraftNodeBallotAcquire(node, preVote);
            if (!KRAFT_BALLOT_PRESENT(ballot)) {
                continue;
            }
            if (!preVote && KRAFT_BALLOT_TERM(ballot) != roundTerm) {
                kraftNoteVoteBallotStaleDropped();
                continue;
            }
            votes++;
            kraftNoteVoteBallotFolded();
        }
    }
    const uint32_t electorate = KRAFT_VOTE(state).forcedIntent.voterCount;
    const uint32_t needed = MAJORITY(electorate);
    if (reading) {
        reading->votes = votes;
        reading->needed = needed;
        reading->electorate = electorate;
    }
    return electorate > 0 && votes >= needed;
}

/* Evaluate the round this state is running.  Owner-only.
 *
 * ONE SNAPSHOT, TAKEN HERE, USED BY BOTH ARMS.  The reader gate is
 * entered around it because that is what `kraftMembershipSnapshot`'s
 * contract requires and what makes the view's release conjunction (its
 * C2) total rather than one-reader-wide. */
static bool electionRoundEvaluate_(kraftState *state, bool preVote,
                                   electionRoundReading *reading) {
    if (reading) {
        *reading = (electionRoundReading){0};
    }
    kraftTerm roundTerm = 0;
    if (!electionRoundIsLive_(state, preVote, &roundTerm)) {
        /* NO ROUND IS OPEN, so no arm decides and there is nothing to
         * fold.  The reading names the baseline electorate — the same
         * pair the promotion line has always shown on this path (0
         * votes against the OLD set's majority) — WITHOUT walking:
         * a walk under a term no ballot can match would credit
         * nothing and charge every present ballot to
         * `ballots_stale_dropped_total`, turning a diagnostic read
         * into a producer of the reading it reports on. */
        if (reading) {
            KRAFT_MEMBERSHIP_HOLD(rHold, state);
            const uint32_t electorate = rHold.view ? rHold.view->oldCount : 0;
            reading->votes = 0;
            reading->needed = MAJORITY(electorate);
            reading->electorate = electorate;
            reading->live = false;
        }
        return false;
    }
    kraftStateNodeReadersEnter(state);
    if (KRAFT_VOTE(state).forcedIntent.armed) {
        const bool forced =
            electionForcedRoundApproved_(state, preVote, roundTerm, reading);
        if (reading) {
            reading->live = true;
        }
        kraftStateNodeReadersExit(state);
        return forced;
    }
    const kraftMembershipView *const view = kraftMembershipSnapshot(state);
    uint32_t oldCount = 0;
    uint32_t newCount = 0;
    uint32_t electorateOld = 0;
    uint32_t electorateNew = 0;
    electionTallyWalk_(state, view, preVote, roundTerm, &oldCount, &newCount,
                       &electorateOld, &electorateNew);
    const bool approved = electionTallyApproved_(
        state, view, oldCount, newCount, electorateOld, electorateNew, reading);
    if (reading) {
        reading->live = true;
    }
    kraftStateNodeReadersExit(state);
    return approved;
}

static bool electionRoundApproved_(kraftState *state, bool preVote) {
    return electionRoundEvaluate_(state, preVote, NULL);
}

uint32_t kraftElectionTallyCountOld(kraftState *state) {
    if (!state || !state->self) {
        return 0;
    }
    kraftTerm roundTerm = 0;
    if (!electionRoundIsLive_(state, /*preVote=*/false, &roundTerm)) {
        return 0;
    }
    kraftStateNodeReadersEnter(state);
    const kraftMembershipView *const view = kraftMembershipSnapshot(state);
    uint32_t oldCount = 0;
    uint32_t newCount = 0;
    electionTallyWalk_(state, view, /*preVote=*/false, roundTerm, &oldCount,
                       &newCount, NULL, NULL);
    kraftStateNodeReadersExit(state);
    return oldCount;
}

uint32_t kraftElectionTallyCountNew(kraftState *state) {
    if (!state || !state->self) {
        return 0;
    }
    kraftTerm roundTerm = 0;
    if (!electionRoundIsLive_(state, /*preVote=*/false, &roundTerm)) {
        return 0;
    }
    kraftStateNodeReadersEnter(state);
    const kraftMembershipView *const view = kraftMembershipSnapshot(state);
    uint32_t oldCount = 0;
    uint32_t newCount = 0;
    electionTallyWalk_(state, view, /*preVote=*/false, roundTerm, &oldCount,
                       &newCount, NULL, NULL);
    kraftStateNodeReadersExit(state);
    return newCount;
}

/* THE ROUND'S RESET EDGE — what `vecClear` used to be, minus the second
 * mutator.  Zero every voter's slot for this round kind, on the owner,
 * BEFORE the broadcast that solicits the round's ballots.  A node named
 * by both sets is visited twice; a redundant zero store is free. */
static void electionRoundReset_(kraftState *state, bool preVote) {
    for (int which = 0; which < 2; which++) {
        vecPtr *const set =
            which == 0 ? NODES_OLD_NODES(state) : NODES_NEW_NODES(state);
        if (!set) {
            continue;
        }
        void *raw = NULL;
        VEC_PTR_FOREACH(set, idx, raw) {
            if (raw) {
                kraftNodeBallotStore((kraftNode *)raw, preVote, 0);
            }
        }
    }
}

/* THE ENCODING, with its FAIL-STOP.  Returns 0 — "no ballot" — for a
 * term the word cannot carry, rather than a truncated one: a truncated
 * term is a ballot credited in a round it does not belong to, which is
 * the Election Safety violation this whole mechanism exists to close. */
static uint64_t electionBallotEncode_(kraftTerm term, bool jointStart) {
    if ((uint64_t)term > KRAFT_BALLOT_TERM_MAX) {
        kraftNoteVoteTallyOverflowFailstop();
        kraftLogLine("[KRAFT-INTEGRITY] ballot REFUSED: term %" PRIu64
                     " exceeds the ballot word's range (max %" PRIu64
                     ") — the ballot is DROPPED rather than truncated, "
                     "because a truncated term is a vote counted in a "
                     "round it never answered; "
                     "cluster.kraft.vote.tally_overflow_failstop_total\n",
                     (uint64_t)term, (uint64_t)KRAFT_BALLOT_TERM_MAX);
        return 0;
    }
    uint64_t ballot = (uint64_t)term + UINT64_C(1);
    if (jointStart) {
        ballot |= KRAFT_BALLOT_JOINT_START_BIT;
    }
    return ballot;
}

/* ── INV-ELECTION-SELF-BALLOT-COUNTS-IN-THE-DECIDING-SET ─────────────
 *
 * The numerator and the denominator of an election tally are folded
 * over the SAME set, for every voter INCLUDING self.  In the
 * C_new-only phase the deciding set is C_new (`electionTallyApproved_`
 * returns `newMajority` there, and `electorateNew` is counted from the
 * same walk), so a candidate that is a member of C_new must have its
 * own ballot credited there.
 *
 * A self-ballot exiled to the non-deciding bucket does not make the
 * threshold slightly harder: it raises it to MAJORITY(n) grants from
 * members OTHER THAN SELF, which is one more than Raft's rule and is
 * unsatisfiable on a three-voter group with any single member down —
 * the ordinary condition a configuration change is run under, and
 * exactly the state a round whose END removed the leader leaves
 * behind.
 *
 * THE INVARIANT NOW HOLDS BY MEMBERSHIP.  The fold credits a ballot to
 * a bucket because its voter is a member of that bucket's set, and
 * reads the ballot's joint-START bit for nothing
 * (INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY, at electionTallyApproved_
 * above), so self is credited to C_new whenever C_new names it, with
 * or without the bit below.
 *
 * THE BIT STAYS A READING: the self-ballot is stamped with the
 * predicate a peer's frame is stamped with, evaluated on the one frame
 * no transport carries, which is this node's own log.  It is set only
 * when self is a MEMBER of C_new and a joint phase is open, so it
 * never claims a membership the voter does not have.
 * `kraftRpcHasJointConsensusStart` compares a granter's declared log
 * length against this state's joint START index; for self that is our
 * own current index against the same field, and a candidate's log is
 * by construction at or beyond every index it is comparing against. */
static bool electionSelfBallotJointStart_(kraftState *state) {
    if (!kraftOperatingUnderJointConsensusAny(state)) {
        return false;
    }

    /* MEMBERSHIP FIRST: self is a member of C_new only while NODES_NEW
     * names it, and the bit must never read as more than that.  A
     * round that REMOVES this node therefore stamps nothing — and the
     * fold, which counts by membership, credits such a node to C_old
     * alone, never toward the configuration it is leaving. */
    vecPtr *const newNodes = NODES_NEW_NODES(state);
    if (!newNodes || !vecPtrContains(newNodes, state->self)) {
        return false;
    }

    return kraftNodeCurrentIndexRelaxed(state->self) >=
           state->jointConsensusStartIndex;
}

static void electionSelfBallot_(kraftState *state, bool preVote) {
    if (!state->self) {
        return;
    }
    const uint64_t ballot =
        electionBallotEncode_(kraftNodeTermRelaxed(state->self),
                              electionSelfBallotJointStart_(state));
    if (!ballot) {
        return; /* fail-stopped and counted; the round simply cannot win */
    }
    kraftNodeBallotStore(state->self, preVote, ballot);
}

/* THE `kraft.election.entry_park` LEVEL, armed and unexpired?  Same
 * 0-default short-circuit as the joint park: an unarmed node pays one
 * relaxed load per campaign and never reads the clock. */
static bool electionEntryParkActive_(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testElectionEntryParkUntilMs, memory_order_relaxed);
    return until != 0 && kraftStateNowMs(state) < until;
}

void kraftElectionEntryParkSet(kraftState *state, const bool armed,
                               const uint64_t budgetMs,
                               void (*fired)(kraftState *state)) {
    if (!state) {
        return;
    }
    /* Callback first, deadline second — the reader checks the deadline
     * and then loads the callback, so a reader that sees the arm sees
     * whichever semantics the arm intends (park with a callback,
     * DECLINE without one).  Both relaxed: the deadline IS the level,
     * and a stale read of it costs one campaign, never a torn value.
     * MANDATORY expiry, same discipline as the joint-END park. */
    const bool live = armed && budgetMs != 0;
    atomic_store_explicit(&state->config.testElectionEntryParkFired,
                          live ? fired : NULL, memory_order_relaxed);
    atomic_store_explicit(&state->config.testElectionEntryParkUntilMs,
                          live ? kraftStateNowMs(state) + budgetMs : 0,
                          memory_order_relaxed);
}

/* THE HOOK'S GAP — between the round's stamp-and-reset and the
 * self-stamp that closes this owner's own contribution.  Held, a ballot
 * still in flight from the previous round lands in a slot while the
 * round stands open, and the fold credits it once, on release, in
 * whichever round its own term names.  With no callback installed the
 * level DECLINES instead of parking, so a single-threaded embedder can
 * arm it without blocking itself. */
static void electionEntryParkIfArmed_(kraftState *state) {
    if (!electionEntryParkActive_(state)) {
        return;
    }
    void (*const parkFired)(struct kraftState *) = atomic_load_explicit(
        &state->config.testElectionEntryParkFired, memory_order_relaxed);
    if (!parkFired) {
        return;
    }
    parkFired(state);
}

/* "(Reinitialized after election)" */
/* PROMOTION SEEDS EVERY PEER'S RECORD as a NEW STINT (rpcLeader.h,
 * kraftLeaderPeerRecordSeed): "a newly elected leader initializes all
 * nextIndex values to the index just after the last one in its log" —
 * and nothing else this node believed about its peers' logs from a
 * previous stint survives: not the match or the visible record, not the
 * drive's flag or its frontier memory, not a batch the old stint put on
 * the wire, not its holds, not an install it asked.  Walked through the
 * replication sets EACH PEER ONCE under the node-readers hold, self
 * skipped — this runs from the tick's campaign entry outside any frame
 * bracket and writes through node pointers.  The frontier is read once
 * by the caller. */
static void leaderPromotionSeedVisit_(kraftState *state, kraftNode *node,
                                      bool inOld, bool inNew, void *ctx) {
    (void)state;
    (void)inOld;
    (void)inNew;
    if (!node || node->isOurself) {
        return;
    }
    const kraftRpcUniqueIndex *const frontier = ctx;
    kraftLeaderPeerRecordSeed(state, node, *frontier);
}

bool kraftRpcPromoteToLeader(kraftState *state) {
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): the promotion's SEAT. */
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcPromoteToLeader");
    /* THE LEVEL OUTRANKS A CANDIDACY ALREADY IN FLIGHT.  Both
     * self-candidacy doors decline while participation is PAUSED, but a
     * campaign that began before the level armed still collects its
     * grants on the transport thread; promoting on the last of them
     * would seat a leader the pause exists to remove, and nothing after
     * the one-shot abdication drain would depose it.  Refuse here, at
     * the one site every majority reaches, and stand down. */
    if (kraftStateParticipation(state) == KRAFT_PARTICIPATION_PAUSED) {
        kraftNoteParticipationPausedPromotionRefused();
        kraftLogLine("[KRAFT] ELECTION won but REFUSED: group=%" PRIu64
                     " node=%" PRIu64 " term=%" PRIu64
                     " has ANNOUNCED participation PAUSED; standing down\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId,
                     (uint64_t)kraftNodeTermRelaxed(state->self));
        kraftStepDownToFollower(state);
        return false;
    }
    /* A LOST CHAIN NEVER LEADS (INV-A-LOST-CHAIN-NEVER-LEADS): a lost
     * derivation outranks a candidacy already in flight, as the level
     * above does; the campaign gates refuse it at entry, and a latch that
     * rose after the campaign began is refused here, at the one site
     * every majority reaches, before anything is seated or written. */
    if (kraftStateLogDerivationLost(state)) {
        kraftLogLine("[KRAFT-INTEGRITY] ELECTION won but REFUSED: "
                     "group=%" PRIu64 " node=%" PRIu64 " term=%" PRIu64
                     " has a LOST log derivation; standing down\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId,
                     (uint64_t)kraftNodeTermRelaxed(state->self));
        kraftStepDownToFollower(state);
        return false;
    }
    /* A FRESH STINT INHERITS NO ROUNDS.  Any read round still pending
     * from an earlier stint armed under a view this state has left; it
     * can never confirm (confirmation counts echoes of the arm term),
     * and leaving it in the pool strands the allocation for as long as
     * this state lives.  Retired BEFORE the role flips, so the pool the
     * first Begin of this stint pushes into is already clean.  The
     * retirement collects its rounds, then emits its forward negatives
     * after the walk. */
    kraftReadIndexRetireAllRounds(state);

    /* "Once a candidate wins an election, it becomes leader. It then sends
     * heartbeat messages to all of the other servers to establish its authority
     * and prevent new elections." */
    /* THE SAME ONE EVALUATION the approval used, so the won line can
     * never report a threshold the decision did not apply.  Taken here,
     * before any lock (the walk enters the node readers gate), and
     * printed only once the seat below is actually taken. */
    electionRoundReading reading = {0};
    (void)electionRoundEvaluate_(state, /*preVote=*/false, &reading);

    /* THE PROMOTION BARRIER IS ONE ACT of the state's owner: the role
     * flip, the fresh-stint backstop, the tail read and the §5.4.2
     * decision (append, or provably not needed, of the current-term
     * no-op) run in its program order, and every mint is an act of the
     * same owner, so no client entry can become the term's first entry:
     * a mint before this act sees a non-leader and refuses NOT_LEADER;
     * a mint after it lands behind the no-op. */

    /* ── THE SEAT IS ONE ACT WITH THE RE-TEST ─────────────────────────
     *
     * The fold's verdict (role CANDIDATE, round approved) was read
     * before the seat, and a term adoption (rpc.c's adoption and grant
     * sections, rpcCandidate's AppendEntries fold) can move the
     * candidacy.  Two defects lived in the gap between the verdict and
     * the role flip:
     *
     *   SAFETY.  An adoption landing there made this node a FOLLOWER at
     *   t+1, and the flip below then made that follower LEADER and
     *   stamped `leaderTerm` with t+1 — a term it never won, at which a
     *   rival may legitimately win.  The approval survives the adoption
     *   because the round's ballots are compared with `electionTerm`,
     *   never with the live term.
     *
     *   LIVENESS.  The timer words this promotion owns (election and
     *   backoff STOP, heartbeat START) used to be written at its END,
     *   after the no-op, the embedder's leader-change callback and the
     *   authority send.  An adoption landing anywhere in that stretch
     *   stepped the new leader down through the funnel, whose election
     *   START the tail's STOPs then overwrote: a follower with no
     *   election driver and no backoff, holding the group's most current
     *   log, which nothing but an inbound current-term AppendEntries —
     *   from the election only it could win — could ever re-arm.
     *
     * The candidacy is re-tested here (the PROBE CONVERSION's premise
     * test, at the promotion's seat) and every role and timer word the
     * promotion owns is written in the same act.  Every adoption is an
     * act of this state's owner — the thread running this promotion — so
     * it is either BEFORE this act (the re-test sees the moved term or
     * role and the promotion declines, leaving the funnel's arms
     * standing) or AFTER it, where it meets a LEADER, steps it down, and
     * the funnel's START is the last word on the election slot, because
     * no promotion code below writes an election or backoff slot again. */
    {
        const kraftRole seatRole = kraftNodeRoleAcquire(state->self);
        const kraftTerm seatTerm = kraftNodeTermRelaxed(state->self);
        const kraftRunId seatVotedFor = KRAFT_VOTED_FOR(state);
        const bool roleLive = seatRole == KRAFT_CANDIDATE;
        const bool termLive = KRAFT_VOTE(state).electionTerm == seatTerm;
        const bool voteLive = seatVotedFor == state->self->runId;
        if (!roleLive || !termLive || !voteLive) {
            kraftNoteElectionPromotionSuperseded();
            kraftLogLine("[KRAFT] ELECTION won but SUPERSEDED: group=%" PRIu64
                         " node=%" PRIu64 " term=%" PRIu64
                         " election_term=%" PRIu64 " role=%s voted_for=%" PRIu64
                         " arm=%s — the candidacy moved between the "
                         "fold's verdict and the seat; no seat taken, the "
                         "transition that moved it owns the timers\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)state->self->nodeId, (uint64_t)seatTerm,
                         (uint64_t)KRAFT_VOTE(state).electionTerm,
                         kraftRoles[seatRole], (uint64_t)seatVotedFor,
                         !roleLive   ? "role-moved"
                         : !termLive ? "term-moved"
                                     : "vote-moved");
            return false;
        }
    }

    /* Stop leader contact timer.  We're the leader, nobody will
     * heartbeat *to* us.  Stop election timer.  We're the leader, we
     * don't need an election.  Both BEFORE the flip, inside the
     * section: see the section's contract above. */
    state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_STOP);
    state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_STOP);

    BECOME(LEADER, state->self);

    /* Bind this leadership stint to the term we just won.  Every
     * leader-side append stamps leaderTerm (not the live consensus.term),
     * and the mint refuses when the live term has moved past it
     * (rpcLeader.c, the ONE-WRITER-PER-TERM fence): an append is an act
     * of the state's owner, so no append runs beside a step-down on
     * another thread (an off-owner entry is counted on
     * kraftOffOwnerEntryTotal, kraft.h `ownerId`), and the stamp is what
     * keeps an append made in the act that deposes this leader at the
     * term it won.  Read inside the section, so it is the term the
     * re-test above proved is the won one. */
    state->self->consensus.leaderTerm = kraftNodeTermRelaxed(state->self);

    /* THE ELECTION'S DURATION (kraft.h, lastElectionDurationUs): derived
     * here, at the promotion, from the campaign's own first instant, and
     * held until the embedder takes it — never sampled.  A seat taken
     * with no campaign stamp derives 0 and reports nothing. */
    {
        const uint64_t began_us = state->self->consensus.campaignStartedUs;
        const uint64_t won_us = kraftStateNowUs(state);
        state->self->consensus.lastElectionDurationUs =
            (began_us != 0 && won_us > began_us) ? won_us - began_us : 0;
        state->self->consensus.campaignStartedUs = 0;
    }

    /* The leader pointer moves with the role, inside the section that
     * every adoption's `leader = NULL` also takes — a deposed node can
     * no longer be handed back a self-pointer by a promotion still
     * running behind it. */
    state->leader = state->self;

    /* Establish heartbeat timeout timer for *sending* heartbeats.  After
     * the flip (a fire on a candidate would consume the one-shot slot
     * and send nothing), and inside the section: a step-down that lands
     * after it STOPs this slot through the funnel, and one that cannot
     * land before it. */
    D("Starting heartbeat timer...");
    state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_START);

    kraftNoteElectionWon();
    /* GROUP FIRST, from the embedder's per-group routing key
     * (state->userData; 0 for a singleton state) — the datum every
     * group-aware line in the system already uses.  Without it a
     * per-group election cannot be attributed to a shard by reading:
     * one process runs one raft per group, so the node id names the
     * seat but never which group's seat it won.  Printed AFTER the
     * seat is taken, so a superseded promotion never reads as won. */
    kraftLogLine(
        "[KRAFT] ELECTION won: group=%" PRIu64 " node=%" PRIu64 " term=%" PRIu64
        " votes=%" PRIu32 "/%" PRIu32 " cluster=%" PRIu32 "\n",
        (uint64_t)(uintptr_t)state->userData, (uint64_t)state->self->nodeId,
        (uint64_t)state->self->consensus.leaderTerm, reading.votes,
        reading.needed, reading.electorate);

    /* Fresh leadership stint: any transfer marker still present belongs
     * to a PREVIOUS stint (step-down paths cancel, but this is the
     * backstop for any transition that slipped through) — carrying it
     * forward would block writes via kraftTransferIsBlocking and make
     * the first Begin of this stint report a false in-flight.  The
     * direct spelling: this is the promotion's own act. */
    kraftTransferLeadershipCancelLocked(state);

    /* A FORCED ELECTORATE'S WINNER WRITES ITS CONFIGURATION FIRST (rpc.h,
     * kraftStateForceConfiguration): the CONFIG_FORCED entry at
     * (tail + 1, this won term), folded at once, before the per-peer
     * seeding below (which then reads the forced configuration's sets,
     * so a departed voter is seeded nothing) and before the §5.4.2 gate
     * (which then sees the log end at the won term and appends no
     * no-op: the forced entry is the term's first entry).  A refused
     * append stands this node down: nothing written, the won term burnt,
     * and no notify, seeding or authority beat for a stint that wrote
     * nothing.  The step-down is the funnel's, the same one an adoption
     * landing after the seat takes, so its arms are the last word on the
     * election slots. */
    if (kraftForcedIntentAppendAtPromotion(state) ==
        KRAFT_FORCED_PROMOTION_FAILED) {
        state->leader = NULL;
        kraftStepDownToFollower(state);
        return false;
    }

    /* "The leader maintains a nextIndex for each follower, which is the index
     * of the next log entry the leader will send to that follower. When a
     * leader first comes to power, it initializes all nextIndex values to the
     * index just after the last one in its log."
     *
     * The log's last entry, read once: its body's tail, or its snapshot
     * bound WITH THE BOUND'S TERM when the body does not pass it (Raft
     * §7), so a leader whose body is empty above a cut starts every peer
     * above the cut and restores the tail as (bound, bound term), never
     * (bound, 0).  The read takes logReadLock itself. */
    kraftRpcUniqueIndex lastIndex = 0;
    kraftTerm lastTerm = 0;
    if (kraftStateReadLastLogEntry(state, &lastIndex, &lastTerm) != KVIDX_OK) {
        /* The log's last entry did not read: no peer can be seeded and no
         * tail restated from a read never made, so the promotion is
         * declined — the forced arm's stand-down above, and the next
         * expiry campaigns again. */
        kraftLogLine("[KRAFT] promotion DECLINED: group=%" PRIu64
                     " node=%" PRIu64 " the log's last entry could not be "
                     "read; standing down\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId);
        state->leader = NULL;
        kraftStepDownToFollower(state);
        return false;
    }
    kraftStateSetLogTail(state, lastIndex, lastTerm);

    /* F(term) vacuous init: an EMPTY winner log proves nothing is
     * committed cluster-wide (the election vote rule — the winner's
     * log contains every committed entry), so readIndex = commitIndex
     * (= 0) is vacuously current and formation-window reads keep
     * their liveness.  termCommitIndex stays 0 (M ≥ 0 trivially).
     * A NONEMPTY log stamps nothing: the stale termCommitTerm IS the
     * unlatched state, and the §5.4.2 no-op below closes it within
     * one commit round trip. */
    if (lastIndex == 0) {
        atomic_store_explicit(&state->termCommitIndex, 0, memory_order_relaxed);
        atomic_store_explicit(&state->termCommitTerm,
                              kraftNodeTermRelaxed(state->self),
                              memory_order_release);
    }

    /* Seed per-peer leaderData across the REPLICATION sets, not the
     * quorum sets: a fresh leader sends to everyone it will address, and
     * inside a joint round (or an appended-but-uncommitted END) that
     * still includes the members the round removes.  A peer left
     * unseeded here keeps the previous leader's nextIndex and costs a
     * MISMATCH round trip before its first entry lands. */
    {
        kraftRpcUniqueIndex frontier = lastIndex;
        KRAFT_NODE_READERS_HOLD(state);
        kraftReplicationForEachNode(state, leaderPromotionSeedVisit_,
                                    &frontier);
        /* Every await cleared with the records: the state-level minimum
         * says so now rather than at the next apply edge. */
        state->installAwaitIndexMin = 0;
    }

    /* Raft thesis §5.4.2 "Committing entries from previous terms":
     * a newly-elected leader CANNOT commit entries from prior terms
     * by counting replicas alone — the commit-check in
     * processAppendEntriesOk requires the entry's term == currentTerm.
     * Without an entry at the new leader's CURRENT term, commitIndex
     * cannot advance past pre-term entries, and silent data-loss on
     * follower restart results (the restarted follower's catchup
     * depends on a committed log to apply).
     *
     * Standard implementations append a no-op entry at the leader's
     * current term immediately after election.  Once the no-op
     * replicates to a majority and commits, the §5.4.2 "this also
     * commits all preceding entries" rule kicks in and ALL pre-term
     * entries on the leader's log become committed.
     *
     * Gating: append the no-op whenever the log does NOT already end
     * with a current-term entry (lastTerm < currentTerm).  This serves
     * TWO purposes:
     *   (1) §5.4.2: commit pre-term entries via the current-term no-op
     *       (the "this also commits all preceding entries" rule).
     *   (2) Commit-readiness on a FRESH cluster: on a first election
     *       (empty log, commitIndex==0, currentIndex==0) there are no
     *       pre-term entries, but without a current-term entry the
     *       leader can never advance commitIndex except via a client
     *       write — leaving a "nominal leader, commitIndex==0" window
     *       where the cluster has a leader but cannot yet prove it can
     *       commit.  Any operation that needs a committed entry right
     *       after election (read-after-election, membership/reshard
     *       commits, a client's first write racing teardown) hits that
     *       window.  Appending the no-op (ONE entry) makes commitIndex
     *       advance deterministically with no client traffic, so
     *       commit_index>0 becomes a real readiness signal.
     *
     * Skip ONLY a re-election at the SAME term (lastTerm == currentTerm):
     * same-term entries commit normally; the no-op is redundant.
     *
     * No transfer can stand here: this promotion cancelled any transfer
     * marker above, before the forced append, so the mint's transfer
     * freeze never meets one on this no-op.
     *
     * lastTerm is the log's last entry's term, read above: 0 for an
     * empty log, so the fresh-cluster case (lastTerm 0 < currentTerm) is
     * included; the snapshot bound's term when the body is empty above a
     * cut.  A bound at the current term is a committed entry at the
     * current term — what the no-op exists to create — so skipping it is
     * correct; a bound below the current term still appends the no-op. */
    if (lastTerm < kraftNodeTermRelaxed(state->self)) {
        /* Appending to the leader's local log is not enough: a bare
         * local append only reaches followers if a later AppendEntries
         * carries entries to them.  Periodic heartbeats are EMPTY
         * (kraftRpcPopulate leaves rpc->len == 0), and the empty-
         * heartbeat path advances a follower only on a nextIndex
         * MISMATCH — which never fires for the no-op because every
         * follower's nextIndex already equals the no-op's index (the
         * heartbeat's previousIndex+1).  The no-op would then sit
         * un-replicated on the leader's log forever, commitIndex would
         * never advance past the pre-term entries, and any commit-
         * readiness gate (or leadership transfer waiting on the target
         * to reach currentIndex) would hang indefinitely.
         *
         * Replicate the no-op the SAME way every committed command is
         * replicated: build an entry-carrying AppendEntries and
         * broadcast it (kraftRpcPopulateEntryAppend assigns the next
         * contiguous index + appends to the local log; kraftRpcLeaderSendRpc
         * broadcasts WITH entries so followers append and ack, and the
         * standard quorum-commit math advances commitIndex).  This is the
         * identical pattern used for the joint-consensus finalize no-op. */
        /* Through the control-append funnel: one attempt, minted at
         * durable max.  A refusal (a foreign bracket on the log, a mint
         * collision) leaves nothing minted and is LOUD below; the
         * leader's heartbeat act re-drives the no-op on every beat until
         * an entry of this term commits (kraftRpcLeaderOwnTermNoopDrive),
         * because losing it costs the whole stint's commit progress
         * (§5.4.2), the F(term) latch, and the heartbeat agreement
         * anchor.  The D() below stays for the ordinary trace. */
        const bool sent = kraftRpcLeaderAppendControlEntry(
            state, KRAFT_STORAGE_CMD_NOOP_ON_ELECTION, NULL, 0);
        if (!sent) {
            /* Every refusal names a class; a compile-disabled trace
             * was the only witness before. */
            kraftPromoteNoopNoteRefused(kraftSubmitRefusalLastOnThread());
            kraftLogLine("[KRAFT-INTEGRITY] leader-election no-op REFUSED "
                         "(class %d, pre-term lastIndex=%" PRIu64
                         " lastTerm=%" PRIu64 ") — this leader cannot commit "
                         "any prior-term entry until a current-term entry "
                         "commits (Raft 5.4.2)\n",
                         (int)kraftSubmitRefusalLastOnThread(), lastIndex,
                         lastTerm);
        } else {
            kraftPromoteNoopNoteAppended();
            D("Replicated §5.4.2 no-op entry at index=%" PRIu64 " term=%" PRIu64
              " (pre-term lastIndex=%" PRIu64 " lastTerm=%" PRIu64
              " commitIndex=%" PRIu64 ")",
              kraftNodeCurrentIndexRelaxed(state->self),
              kraftNodeTermRelaxed(state->self), lastIndex, lastTerm,
              kraftStateCommitIndexRelaxed(state));
        }
    } else {
        /* The tail already carries a current-term entry.  Under the
         * barrier critical section this is reachable from two acts only,
         * and in both the entry genuinely serves: a same-term
         * re-election, and a forced electorate's winner, whose
         * CONFIG_FORCED entry was appended at this term above — counted
         * so the case is a reading, never an inference from a log with
         * no control row. */
        kraftPromoteNoopNoteSkippedTailCurrentTerm();
    }

    /* Event-driven leader-change notify for embedders — AFTER the
     * barrier exists, inline on this thread BEFORE heartbeats etc.  It
     * runs INSIDE the promotion act, so the group's published record
     * (kraftGroupSnapshotPublish, taken between the owner's acts) does
     * not yet state this win: an embedder that publishes the leadership
     * to other nodes from the record does so from its owner pass, after
     * the record is published, not from here.  NULL slot is fast-path
     * skip.
     *
     * A chain this promotion's own appends lost stood the stint down at
     * their close (INV-A-LOST-CHAIN-NEVER-LEADS): no notify and no
     * authority beat, as the forced arm above. */
    if (!IS_LEADER(state->self)) {
        return false;
    }
    if (state->internals.election.on_leader_change) {
        state->internals.election.on_leader_change(
            state, state->self->nodeId, kraftNodeTermRelaxed(state->self));
    }

    /* SEND IMMEDIATE HEARTBEAT, ESTABLISH AUTHORITY.
     *
     * A promotion is an act of the state's owner (the election pass, the
     * vote-reply fold), so the authority frame is sent here, in the
     * promotion's own program order.  The heartbeat SLOT was armed
     * inside the seat's section above.
     *
     * The cadence-stamp gate inside kraftRpcSendHeartbeat identifies a
     * term's first broadcast and skips check-quorum on it. */
    kraftRpcSendHeartbeat(state);

    /* NO TIMER WRITE HERE.  The election, backoff and heartbeat slots
     * were written inside the seat's section above, and that is the
     * whole of the LIVENESS half of the verdict-to-flip repair (see the
     * seat's comment): a step-down landing
     * anywhere after the section is the newest fact about this node's
     * role, and its arms must be the last word on its slots. */
    return true;
}

/* THE INVITATION'S RETURN LEG — tell the transferring leader we will
 * not campaign, instead of leaving it to infer that from silence.
 *
 * WHY THE WALK AND NOT A STORED POINTER.  The intent records the
 * inviter's IDENTITY, for the same reason the transfer handle records
 * its target's: a membership change can retire the node under a parked
 * intent, and a stored `kraftNode *` would dangle.  So the id is
 * resolved here, at the moment of sending, against the membership that
 * exists NOW.
 *
 * WHY THE SECTION.  The membership object has exactly one section
 * (INV-KRAFT-MEMBERSHIP-SINGLE-CRITICAL-SECTION); this walk is the
 * owner's own act (the TimeoutNow arm of kraftRpcProcess), so it opens
 * a read section — joining one already open on this thread — rather
 * than reading the vecs outside it.  The send happens AFTER the section
 * closes: the section covers finding the node, never the transport
 * call.
 *
 * A MISS IS SILENT AND CORRECT.  An inviter that has left the
 * membership cannot be answered and no longer cares — it is not the
 * leader of this transfer any more.  The decline's own logging above
 * still names the refusal, so nothing is lost but the frame. */
void kraftSendTimeoutNowDeclined(kraftState *state, uint64_t inviterId,
                                 uint64_t inviterTerm,
                                 kraftTimeoutNowDeclineReason why) {
    if (!state || inviterId == 0) {
        return;
    }
    kraftNode *inviter = NULL;
    kraftMembershipReadBegin(state);
    vecPtr *const sets[] = {NODES_OLD_NODES(state), NODES_NEW_NODES(state)};
    for (size_t s = 0; s < sizeof(sets) / sizeof(*sets) && !inviter; s++) {
        if (!sets[s]) {
            continue;
        }
        const uint32_t n = (uint32_t)vecPtrCount(sets[s]);
        for (uint32_t i = 0; i < n; i++) {
            void *raw = NULL;
            if (vecPtrGet(sets[s], i, &raw) != VEC_OK || !raw) {
                continue;
            }
            kraftNode *const cand = (kraftNode *)raw;
            if ((uint64_t)cand->nodeId == inviterId) {
                inviter = cand;
                break;
            }
        }
    }
    kraftMembershipReadEnd(state);
    if (!inviter) {
        return;
    }
    kraftRpc declined = {0};
    kraftRpcPopulate(state, &declined);
    declined.cmd = KRAFT_RPC_TIMEOUT_NOW_DECLINED;
    /* THE INVITATION'S term, not ours.  The leader honours this frame
     * only for the target of its own in-flight transfer AT THAT
     * invitation's term, so echoing the term we were invited at is what
     * makes the frame addressable to one episode and inert to every
     * other. */
    declined.previousTerm = (kraftTerm)inviterTerm;
    declined.leaderCommit = (kraftRpcUniqueIndex)why;
    kraftRpcSendSingle(state, &declined, inviter);
}

/* THE OWNER'S PASS — the ONE place a tally decision is taken.
 *
 * Runs at the TOP of the embedder's per-state pass and BEFORE its
 * election / backoff timer slots (the seat's argument is on the
 * declaration in kraft.h), and from every ballot's record
 * (kraftElectionBallotPost), both on the state's owner. */
bool kraftElectionOwnerPass(kraftState *state) {
    if (!state || !state->self) {
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftElectionOwnerPass");

    /* THE FOLD.  One relaxed role load on a settled node, and nothing
     * else: a state that is neither probing nor campaigning has no
     * round for the tally to decide. */
    const kraftRole role = kraftNodeRoleRelaxed(state->self);
    if (role == KRAFT_PRE_CANDIDATE) {
        kraftNoteVoteTallyFold();
        if (electionRoundApproved_(state, /*preVote=*/true)) {
            D("[PRE-VOTE] PRE-VOTE SUCCEEDED (fold). Starting real "
              "election.");
            /* THE VERDICT ABOVE WAS TAKEN OUTSIDE THE VOTE BINDING, so
             * the conversion re-tests the round under it.  The fold, the
             * conversion, every grant and every term adoption are acts
             * of this state's one owner, so nothing lands between this
             * line and the binding; the re-test keeps the conversion's
             * own reading the authority (a grant on another thread
             * between the two is how a node once voted for a rival at
             * term T and campaigned at T+1 in the same millisecond). */
            (void)kraftRpcRequestVoteFromProbe(state);
        }
        return true;
    }
    if (role == KRAFT_CANDIDATE) {
        kraftNoteVoteTallyFold();
        if (electionRoundApproved_(state, /*preVote=*/false)) {
            (void)kraftRpcPromoteToLeader(state);
        }
        return true;
    }

    return false;
}

/* A PEER'S BALLOT, recorded and folded in ONE act of the state's owner
 * (the vote-reply frame runs on the owner): stamp the peer's own slot,
 * then run the fold, so a closing majority promotes in the reply's own
 * program order. */
void kraftElectionBallotPost(kraftState *state, kraftNode *node, bool preVote,
                             kraftTerm granterTerm, bool jointStart) {
    if (!state || !node) {
        return;
    }
    const uint64_t ballot = electionBallotEncode_(granterTerm, jointStart);
    if (!ballot) {
        return; /* fail-stopped and counted at the encoder */
    }
    kraftNodeBallotStore(node, preVote, ballot);
    kraftNoteVoteBallotPosted();
    (void)kraftElectionOwnerPass(state);
}

bool kraftRpcProcessCandidate(kraftState *state, kraftRpc *rpc,
                              kraftRpcStatus *status) {
    /* THIS FUNCTION RUNS ON THE STATE'S OWNER (the transport loop routes
     * every frame of the group there), and under
     * INV-KRAFT-VOTE-TALLY-SINGLE-OWNER its vote arms DECIDE NOTHING.
     * They stamp the sending peer's own ballot slot and return.  What
     * used to live here — the membership walks that bucketed a reply,
     * the `vecPushUnique` pairs, the approval tests, the re-entry into
     * kraftRpcRequestVote and the promotion (with its inline durable
     * term/vote write) — is now the owner's fold, `kraftElectionOwnerPass`.
     *
     * The JOINT-START fact is the one thing the fold cannot re-derive:
     * `kraftRpcHasJointConsensusStart` is a statement about the
     * GRANTER'S FRAME (its declared log length against our joint start
     * index), not about membership, so it is evaluated here, at stamp
     * time, and travels in the ballot word — as a READING: the fold
     * counts a grant by the granter's membership and decides nothing on
     * this bit (INV-KRAFT-JOINT-ELECTION-DOUBLE-MAJORITY). */

    /* THE NON-MEMBER REFUSAL REPLIES ARE TESTED AHEAD OF THE SWITCH.
     * They continue kraftRpcCmd's wire numbering from OUTSIDE the
     * enumeration, deliberately (kraft.h's non-member refusal contract:
     * a peer built before they existed must read them as
     * out-of-protocol), so they cannot be case labels over an
     * enumerated value without claiming to be members of it — and the
     * switch below must stay exhaustive over the enumeration proper.
     *
     * A voter answered our campaign with "you are not one of my
     * voters".
     *
     * COUNTED, NEVER ACTED ON HERE.  A configuration change comes from
     * a log entry; this reply carries a configuration we cannot see, so
     * kraft moves nothing — not the vecs, not selfVoterEligible, not a
     * timer.  The reply's `excludingEpoch` is the refuser's COMMITTED
     * configuration entry that does not name us, stated as its one log
     * position with the refuser's recorded digest there; the EMBEDDER
     * decides on it (kraftStateExcludedByRefusal: newer than our own
     * epoch, or older and absent from our log, or older under the
     * refuser's committed term, riding `leaderCommit`, above our own
     * epoch's term, or equal with our own digest and a configuration
     * there that excludes us, or nothing) and retires the group locally
     * through the retire latch.  A refuser lagging a round that
     * re-admitted us reports an epoch below ours that our log holds and
     * no newer committed term, or an equal one whose digest is not ours,
     * and decides nothing.
     *
     * The campaign is left to fail on its own tally: no grant was
     * recorded, so the round simply never reaches a majority. */
    if ((uint64_t)rpc->cmd == KRAFT_RPC_PREVOTE_REPLY_NOT_A_MEMBER ||
        (uint64_t)rpc->cmd == KRAFT_RPC_VOTE_REPLY_NOT_A_MEMBER) {
        D("VOTE REFUSED — NOT A MEMBER: peer runId=%" PRIu64 " nodeId=%" PRIu64
          " reports its committed configuration does not name us "
          "(term=%" PRIu64 ")",
          (uint64_t)rpc->runId, (uint64_t)rpc->nodeId, (uint64_t)rpc->term);
        kraftNoteNonMemberRefusalObserved();
        return false;
    }

    switch (rpc->cmd) {
    /* "While waiting for votes, a candidate may receive another
     *  AppendEntries RPC from another server claiming to be leader." */
    case KRAFT_RPC_APPEND_ENTRIES:
        /* "If the leader’s term (included in its RPC) is at least as large
         *  as the candidate’s current term, then the candidate recognizes
         *  the leader as legitimate and returns to follower state." */
        if (rpc->term >= kraftNodeTermRelaxed(state->self)) {
            /* Become Follower.  TERM FIRST, ROLE LAST — the ordering
             * every transition owes (see BECOME's contract).  This site
             * used to stand the pair the other way up, and a reader
             * landing between the two saw FOLLOWER still carrying the
             * term this node held while it was campaigning: a role its
             * term contradicts.  Ordered this way the intermediate
             * reading is CANDIDATE at the new leader's term, which is a
             * state a candidate legitimately occupies. */
            D("Detected current leader during election, becoming follower.");
            /* THE TERM STORE AND ITS DURABLE WRITE ARE A BINDING
             * (kraft.h, the vote binding): `allowVote` reads the (term,
             * votedFor) pair as one fact, and this store, the grant and
             * the campaign are all acts of the state's owner, so none
             * interleaves another. */
            /* We become the term of the detected new leader. */
            kraftNodeTermStore(state->self, rpc->term);

            (void)kraftStateLeaderInstall(state, rpc->src);

            BECOME(FOLLOWER, state->self);

            /* Restart our election timeout timer. */
            state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_START);
            state->internals.timer.electionBackoffTimer(state,
                                                        KRAFT_TIMER_STOP);
            /* Raft Figure 2: persist the adopted term BEFORE processing
             * (and acking) the leader's entries under it.  Placed after
             * the timer re-arms so a store failure leaves the follower
             * timers armed; dropping the RPC is safe — the leader
             * retries its AppendEntries. */
            if (!kraftStatePersistTermVote(state)) {
                return false;
            }
            return kraftRpcProcessFollower(state, rpc, status);
        } else {
            /* "If the term in the RPC is smaller than the candidate’s
             *  current term, then the candidate rejects the RPC and
             *  continues in candidate state." */
            /* Ignore Append Entries, continue as Candidate. */
            return false;
        }
    case KRAFT_RPC_VOTE_REPLY_GRANTED:
        KRAFT_VOTE_TRACE("VOTE-REPLY-GRANTED self=%" PRIu64 " from=%" PRIu64
                         " rpc_term=%" PRIu64 " role=%d",
                         (uint64_t)state->self->runId, (uint64_t)rpc->runId,
                         (uint64_t)rpc->term,
                         (int)kraftNodeRoleRelaxed(state->self));
        /* THE STALENESS TEST IS NOT TAKEN HERE ANY MORE.  It compared
         * `rpc->term` against `electionTerm`, which is an OWNER-ONLY
         * word this thread must not read: the ballot carries the
         * granter's declared term and the FOLD makes the comparison,
         * where the decision it gates is also taken. */
        if (!IS_CANDIDATE(state->self)) {
            KRAFT_VOTE_TRACE("VOTE-NOT-CAND role=%d",
                             (int)kraftNodeRoleRelaxed(state->self));
            return false;
        }
        kraftNoteElectionVoteReceived();

        if (rpc->src) {
            kraftElectionBallotPost(state, rpc->src, /*preVote=*/false,
                                    rpc->term,
                                    kraftRpcHasJointConsensusStart(state, rpc));
        } else {
            KRAFT_VOTE_TRACE("VOTE-UNKNOWN-SRC self=%" PRIu64 " from=%" PRIu64
                             " src=%p",
                             (uint64_t)state->self->runId, (uint64_t)rpc->runId,
                             (void *)rpc->src);
            return false;
        }
        return true;
    case KRAFT_RPC_VOTE_REPLY_DENIED:
        KRAFT_VOTE_TRACE("VOTE-DENIED self=%" PRIu64 " from=%" PRIu64
                         " rpc_term=%" PRIu64,
                         (uint64_t)state->self->runId, (uint64_t)rpc->runId,
                         (uint64_t)rpc->term);
        /* A denial on log currency carries the refuser's last entry
         * (kraftRpcReplyError); while a forced electorate is armed, one
         * from its voters that beats this node's own log is REPORTED —
         * this node is behind the electorate it forced.  It decides
         * nothing. */
        kraftForcedIntentNoteDenied(state, rpc);
        return false;

    case KRAFT_RPC_PREVOTE_REPLY_GRANTED:
        /* CRITICAL: Reject pre-vote replies if we're no longer in
         * PRE_CANDIDATE state. Bug fix: Late pre-vote replies can
         * trigger double elections if not filtered.
         *
         * The TERM half of that filter is not taken here any more: it
         * compared this node's term against `preVoteTerm`, an
         * OWNER-ONLY word.  The round-level test is the fold's, which
         * is where the decision it gates is also taken; a ballot in a
         * slot the owner reset means "answered THIS round". */
        if (!IS_PRE_CANDIDATE(state->self)) {
            D("Ignoring late pre-vote reply: no longer PRE_CANDIDATE "
              "(state=%s)",
              kraftRoles[kraftNodeRoleRelaxed(state->self)]);
            return false;
        }

        if (rpc->src) {
            kraftElectionBallotPost(state, rpc->src, /*preVote=*/true,
                                    rpc->term,
                                    kraftRpcHasJointConsensusStart(state, rpc));
        } else {
            /* ASSERT-CONVERSION (Class B — was assert(NULL && "pre-vote
             * reply from unknown node")).  A pre-vote reply this node
             * cannot resolve to a peer object is a normal
             * distributed-environment event, not corruption: right after
             * a membership change or restart an election can legitimately
             * receive a reply from a peer that was just removed, or one
             * this node has not yet re-admitted.  Dropping it is already
             * the correct disposition — the reply counts toward no
             * quorum, because there is no slot to land it in and the
             * fold walks the live sets. */
            D("Ignoring pre-vote reply from unknown node runId=%" PRIu64
              " (not resolvable to a peer — post-membership-change/restart "
              "stale sender)",
              (uint64_t)rpc->runId);
            return false;
        }
        return true;

    case KRAFT_RPC_PREVOTE_REPLY_DENIED:
        D("PRE-VOTE DENIED from runId=%" PRIu64, (uint64_t)rpc->runId);
        /* Pre-vote was denied. If we don't get enough pre-votes, we'll
         * stay as PRE_CANDIDATE and eventually timeout and retry, or
         * revert to FOLLOWER if we detect a leader. */
        return false;

    default:
        D("Invalid RPC CMD [%s] (%d) received while being candidate!",
          kraftRpcCmdName((uint64_t)rpc->cmd), rpc->cmd);
        return false;
    }

#if 0
    /* § 5.2, § 5.4 */
    /* FIXME: paper says: if votedfor is null or (candidateid, and candidate log
     * up to date)
     * figure out "candidateid" meaning here */
            if (!KRAFT_VOTE(state).votedFor ||
                (kraftNodeCurrentIndexRelaxed(candidate) >=
                 kraftNodeCurrentIndexRelaxed(state->self)))
                return true;

            return false;
#endif
}

/* Populate 'rpc' with vote for 'node' */
bool kraftRpcGenerateVoteRequest(kraftState *state, kraftRpc *rpc) {
    if (!state || !rpc) {
        return false;
    }

    kraftRpcPopulate(state, rpc);
    rpc->cmd = KRAFT_RPC_REQUEST_VOTE;

    /* CRITICAL: Query ACTUAL log state, not the restated log tail.
     * Bug fix: Using the restated tail can cause the candidate to send
     * stale log information, leading to Leader Completeness violations when
     * voters grant votes based on incorrect log comparisons.
     *
     * Per Election Restriction (§5.4.1): Use last log entry for vote
     * comparison. We must query the actual log to get fresh data.
     *
     * max(bound, tail): a member whose body is empty above its snapshot
     * bound advertises the bound, the same reading the voter's side takes
     * (kraftStateReadLastLogEntry is both) — read from the body alone it would
     * campaign as (0, 0) and be falsely "behind". */
    kraftRpcUniqueIndex lastIndex = 0;
    kraftTerm lastTerm = 0;
    if (kraftStateReadLastLogEntry(state, &lastIndex, &lastTerm) != KVIDX_OK) {
        /* The last entry did not read: nothing is advertised from a read
         * never made; the caller sends no request this expiry. */
        return false;
    }

    rpc->previousIndex = lastIndex;
    rpc->previousTerm = lastTerm;

    D("REQUEST_VOTE: Sending vote request with lastLog[index=%" PRIu64
      ", term=%" PRIu64 "] (actualLog vs cached[index=%" PRIu64
      ", term=%" PRIu64 "], currentTerm=%" PRIu64 ")",
      rpc->previousIndex, rpc->previousTerm,
      kraftNodeCurrentIndexRelaxed(state->self),
      kraftNodeCurrentTermRelaxed(state->self),
      kraftNodeTermRelaxed(state->self));

    return true;
}

/* TODO FIXME
 * SPEC: "In order to avoid availability gaps, Raft introduces an additional
 * phase before the configuration change, where new servers JointConsensus
 * the cluster as non-voting members (the leader replicates log entries To
 * them, but they are not considered for majorities)." */

/* ====================================================================
 * SPEC: RequestVote RPC
 * RequestVote RPCs are initiated by candidates during elections (Section 5.2)
 * ==================================================================== */
/* THE ONE CAMPAIGN BODY.  `convertingProbe` names the caller: true when
 * a pre-vote round a majority granted is being converted
 * (kraftRpcRequestVoteFromProbe), false for the direct entries
 * (kraftRpcRequestVote).  The only difference between the two is the
 * premise re-test under the binding, below. */
static bool electionCampaign_(kraftState *state, const bool convertingProbe) {
    /* "To begin an election, a follower increments its current term and
     * transitions to candidate state. It then votes for itself and issues
     * RequestVote RPCs in parallel to each of the other servers in the cluster.
     * A candidate continues in this state until one of three things happens:
     * (a) it wins the election, (b) another server establishes itself as
     * leader, or (c) a period of time goes by with no winner." */

    /* LEADER cannot hold an election */
    if (IS_LEADER(state->self)) {
        return false;
    }

    /* Learner-by-default gate (self voter-eligibility — see kraft.h).
     * A self-ineligible state is a LEARNER with respect to itself: it
     * receives + acks AppendEntries and grants votes to legitimate
     * candidates, but it NEVER starts its own candidacy.  This is the
     * authoritative structural gate that makes a fresh MEET-joiner's
     * empty-log per-group substrate unable to self-elect a phantom
     * leader.  Does not touch the follower receive path, so the node
     * remains a live catching-up replica.
     *
     * RE-ARM BEFORE REFUSING, counted — the same rule as the probe's
     * twin in kraftRpcRequestPreVote, because eligibility is judged at
     * the ENTRY the timer's fire runs and nowhere else (an embedder
     * honours every arm).  With pre-vote disabled this IS the fire's
     * entry, and an embedder's slot is a one-shot the fire consumed, so
     * a bare refusal parked the state on one ineligible reading.  From
     * the conversion, TimeoutNow and the forced entry the re-arm only
     * rewrites a deadline. */
    if (!state->selfVoterEligible) {
        D("Suppressing RequestVote: self is a non-voting learner "
          "(not yet admitted to this group's committed membership) — "
          "re-arming the backoff so the next expiry re-asks");
        kraftNoteElectionRefusedIneligible();
        if (state->internals.timer.electionBackoffTimer) {
            state->internals.timer.electionBackoffTimer(state,
                                                        KRAFT_TIMER_START);
        }
        return false;
    }

    /* A LOST DERIVATION CAMPAIGNS NOT (kraftStateLogDerivationLost): its
     * quorum would be counted from, and the names its ballots draw judged
     * against, a fold its log may not hold.  THE EXPIRY IS A DRIVER, beside
     * the learner gate and for the same reason it re-arms: with a
     * configuration latch (f > 0) it re-runs the rollback, the refold and
     * the forward re-fold from f — before any Begin, with no writer scope
     * — and falls through to the campaign when that released the last
     * latch standing; otherwise it re-arms the backoff (the slot is a
     * one-shot the fire consumed) and refuses, so every later expiry
     * re-attempts.  A chain-only latch runs no refold: it is refused and
     * re-armed until the boot fold.  No timer is added. */
    if (kraftStateLogDerivationLost(state) &&
        (!kraftStateConfigRefoldDrive(state) ||
         kraftStateLogDerivationLost(state))) {
        D("Suppressing %s: this state's log derivation is lost — "
          "re-arming the backoff so the next expiry re-attempts",
          "RequestVote");
        if (state->internals.timer.electionBackoffTimer) {
            state->internals.timer.electionBackoffTimer(state,
                                                        KRAFT_TIMER_START);
        }
        return false;
    }

    /* THE LEARNER RULE's candidacy check (INV-KRAFT-LEARNER-RULE,
     * kraft.h).  The flag is re-derived at every section exit, so a
     * TRUE flag here with self in no run can only
     * mean the flag or one of its inputs was written outside the
     * section — counted on kraftLearnerBreachTotal and refused WITHOUT a
     * re-arm (unlike the eligibility refusal above, which is an ordinary
     * level that moves): a breach is a MUST-STAY-ZERO defect named by
     * its own line and rail, not a reading to retry.  A TimeoutNow
     * reaches this same check. */
    if (kraftLearnerRuleRefusesCandidacy(state, /*preVote=*/false)) {
        D("Suppressing RequestVote: the learner rule refuses a state "
          "whose configuration names self in neither run");
        return false;
    }

    /* NO RESTART WINDOW: a restarted state that missed committed entries
     * cannot win, because every voter refuses a candidate whose log is
     * behind its own (§5.4.1, allowVote) and a committed entry is on a
     * majority; and while a live leader exists, pre-vote's leader
     * stickiness (§9.6) refuses its probe. */

    /* We're requesting a vote because we *haven't* heard from our leader
     * in the leader timeout period, so reset our leader knowledge pointer. */
    state->leader = NULL;

    /* Role at entry, read ONCE and used for both decisions below: the
     * transition test and the campaign line that distinguishes a first
     * election from a candidate retry.  One read rather than three,
     * because the term store now sits between them and a re-read after
     * it would be answering a different question.
     *
     * A PROBE CONVERSION REPLACES THIS READING with the one it takes
     * under the vote binding, below — the read here is outside the
     * binding, and pairing it with the term read inside is how a
     * conversion once printed `from=pre-candidate` for a node a frame
     * had already made a follower. */
    kraftRole entryRole = kraftNodeRoleRelaxed(state->self);

    /* "If a follower receives no communication over a period of time called the
     * election timeout, then it assumes there is no viable leader and begins an
     * election to choose a new leader." */

    /* ── THE VOTE BINDING, ONE ACT ───────────────────────────────────
     *
     * The campaign's self-vote binds (term, votedFor) and makes the
     * pair durable, and a grant or a term adoption does the same to the
     * same pair.  All three are acts of the state's owner, so the
     * test-then-set below is one act: no grant can clobber a self-vote
     * cast at the same term.
     *
     * ── THE PROBE'S PREMISE, RE-TESTED AT THE BINDING ───────────────
     *
     * A conversion is the owner acting on a verdict the fold took
     * earlier.  Between that verdict and here a frame may have adopted
     * a higher term (moving the term and stepping this node down),
     * folded it to follower on a current-term AppendEntries, or granted
     * a rival's RequestVote at this node's own term (moving only the
     * binding) (rpc.c's adoption and grant sections, rpcCandidate's AE
     * fold, kraftAdoptHigherTermIfAny).  Re-tested here, in the act that
     * binds, the three words cannot move between the test and the term
     * store below:
     *
     *   role      PRE_CANDIDATE — the node is still the one probing;
     *   term      == preVoteTerm — the round is still this term's round
     *             (electionRoundIsLive_'s own test, now taken where it
     *             binds);
     *   votedFor  == preVoteVotedFor — no vote was bound since the round
     *             opened.  A grant at this node's own term moves neither
     *             term nor role, and the node that just endorsed a
     *             candidate owes it an election timeout, not a campaign
     *             at term+1 that strands it (Figure 2);
     *   grant     a vote bound to ANOTHER candidate is at least one
     *             minimum election timeout old — the same debt for a
     *             grant that landed BEFORE the round opened, which the
     *             third member cannot see (kraftVoteGrantOwesTimeout).
     *
     * A moved premise DECLINES with nothing burnt.  A node still probing
     * gets its backoff re-armed — the fresh draw is the restart Figure 2
     * asks for after a grant, and on the probe's own immediate-approval
     * path it is the only driver left, because that path returns before
     * its own re-arm.  A node the transport made a follower already
     * holds the driver that transition armed (the funnel's START, the
     * grant's AGAIN, the AE fold's START). */
    if (convertingProbe) {
        const kraftRole bindRole = kraftNodeRoleAcquire(state->self);
        const kraftTerm bindTerm = kraftNodeTermRelaxed(state->self);
        const kraftRunId bindVotedFor = KRAFT_VOTED_FOR(state);
        const bool roleLive = bindRole == KRAFT_PRE_CANDIDATE;
        const bool termLive = KRAFT_VOTE(state).preVoteTerm == bindTerm;
        const bool bindingLive =
            KRAFT_VOTE(state).preVoteVotedFor == bindVotedFor;
        /* THE GRANT THE PREMISE CANNOT SEE.  A vote bound to a rival
         * BEFORE this round opened is IN the premise, so the triple
         * passes it; Figure 2 still owes that rival one election timeout
         * from the grant, and the embedder slot fire that opened this
         * round is not ordered against the grant's timer restart (the
         * transport grants, the tick fires).  As observed: a follower
         * granted C at term 2, its due slot fired a millisecond later,
         * C — still a candidate — granted the probe, and this
         * conversion campaigned at term 3 against the leader it had just
         * elected.  Judged here, in the act that binds, where the
         * grant's stamp and `votedFor` are one pair. */
        uint64_t grantAgeMs = UINT64_MAX;
        const bool grantPaid = !kraftVoteGrantOwesTimeout(state, &grantAgeMs);
        if (!roleLive || !termLive || !bindingLive || !grantPaid) {
            kraftNoteElectionConversionDeclined();
            kraftLogLine("[KRAFT] ELECTION conversion DECLINED: group=%" PRIu64
                         " node=%" PRIu64 " term=%" PRIu64
                         " probe_term=%" PRIu64 " role=%s voted_for=%" PRIu64
                         " probe_voted_for=%" PRIu64 " grant_age_ms=%" PRIu64
                         " arm=%s — the pre-vote round's premise does not "
                         "hold under the binding; no term burnt\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)state->self->nodeId, (uint64_t)bindTerm,
                         (uint64_t)KRAFT_VOTE(state).preVoteTerm,
                         kraftRoles[bindRole], (uint64_t)bindVotedFor,
                         (uint64_t)KRAFT_VOTE(state).preVoteVotedFor,
                         grantAgeMs,
                         !roleLive      ? "role-moved"
                         : !termLive    ? "term-moved"
                         : !bindingLive ? "vote-bound-to-a-rival"
                                        : "grant-owes-its-candidate-a-timeout");
            if (roleLive) {
                state->internals.timer.electionBackoffTimer(state,
                                                            KRAFT_TIMER_START);
            }
            return false;
        }
        entryRole = bindRole;
    }

    /* "To begin an election, a follower increments its current term and
     * transitions to candidate state."
     *
     * TERM FIRST, ROLE LAST, in that order for every transition (see
     * BECOME's contract): the increment is published before the role
     * that discriminates it, so no reader can pair CANDIDATE with the
     * term this node campaigned out of.  Owner-relaxed read, release
     * store — the election entry is the only writer of this level. */
    kraftNodeTermStore(state->self, kraftNodeTermRelaxed(state->self) + 1);

    /* FOLLOWER or PRE_CANDIDATE can transition to CANDIDATE.
     * Bug fix: Previously only checked FOLLOWER, causing PRE_CANDIDATE to stay
     * in PRE_CANDIDATE state during real elections (skipping CANDIDATE
     * entirely). This caused state machine violations where PRE_CANDIDATE →
     * LEADER directly. */
    if (entryRole == KRAFT_FOLLOWER || entryRole == KRAFT_PRE_CANDIDATE) {
        if (entryRole == KRAFT_FOLLOWER) {
            /* THE CAMPAIGN'S FIRST INSTANT (kraft.h, campaignStartedUs): a
             * follower entering a real round directly; a pre-candidate
             * proceeding to one keeps the stamp its pre-vote took. */
            state->self->consensus.campaignStartedUs = kraftStateNowUs(state);
        }
        BECOME(CANDIDATE, state->self);
    }
    /* THE ELECTION DECISION IS A READING.  A bundle audit could not say
     * why one seat won a boot election another seat had won in forty
     * prior runs, because nothing recorded a campaign; the counters
     * (kraftElection*Total) and this one line are that record.  GROUP
     * FIRST, from the embedder's per-group routing key (0 for a
     * singleton state): without it a campaign cannot be attributed to
     * the shard whose seat it contests. */
    kraftNoteElectionCampaign();
    kraftLogLine("[KRAFT] ELECTION campaign: group=%" PRIu64 " node=%" PRIu64
                 " term=%" PRIu64 " from=%s\n",
                 (uint64_t)(uintptr_t)state->userData,
                 (uint64_t)state->self->nodeId,
                 (uint64_t)kraftNodeTermRelaxed(state->self),
                 entryRole == KRAFT_PRE_CANDIDATE ? "pre-candidate"
                 : entryRole == KRAFT_CANDIDATE   ? "candidate-retry"
                                                  : "follower");

    /* Record the term when this election was initiated.
     * Bug fix: Stale vote replies from previous elections must be rejected.
     * Track the election term and only count votes that match. */
    KRAFT_VOTE(state).electionTerm = kraftNodeTermRelaxed(state->self);

    /* "It then votes for itself and issues RequestVote RPCs in parallel
     * to each of the other servers in the cluster." */
    /* CRITICAL: Reset votedFor when entering new term, then vote for self */
    KRAFT_VOTED_FOR(state) = 0;

    /* Vote for ourself. */
    KRAFT_VOTED_FOR(state) = state->self->runId;

    /* Persist-then-campaign (Raft Figure 2): the incremented term and
     * the self-vote must be on stable storage BEFORE any RequestVote
     * leaves this node — and before a sole-voter instant self-promote
     * below.  An unpersisted candidacy is the double-vote hole in
     * candidate form: a reboot forgets the self-vote and this node can
     * grant the same term to a rival it already voted for itself in.
     * On persist failure, abandon the candidacy entirely: revert the
     * term and vote, drop back to follower, and leave the election
     * backoff armed so a later retry runs once the store recovers. */
    if (!kraftStatePersistTermVote(state)) {
        kraftNodeTermStore(state->self, kraftNodeTermRelaxed(state->self) - 1);
        KRAFT_VOTED_FOR(state) = 0;
        KRAFT_VOTE(state).electionTerm = 0;
        BECOME(FOLLOWER, state->self);
        state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_START);
        return false;
    }

    /* Term-advance hook on the SELF-INCREMENT edge, after the durable
     * persist — the one term advance that is not a remote adoption.
     * Without it, this was the only path a node's term could move with
     * its embedder's term-bound commit-await handles left armed: this
     * node appends at X, campaigns to X+1 and LOSES to another X+1
     * candidate, whose AppendEntries arrive at rpc->term == local term
     * — no adoption edge ever fires — and the winner's chain truncates
     * index i, whose later apply satisfies the armed handle's bare
     * index range with a DIFFERENT entry.  Campaigning at X+1 is
     * exactly the moment entries this node appended at <= X become
     * at-risk of that truncation, so the embedder resolves those
     * handles HERE (same contract as the adoption sites: durable
     * first, no re-entry into the submit/append surface). */
    if (state->internals.election.on_term_adopted) {
        state->internals.election.on_term_adopted(
            state, kraftNodeTermRelaxed(state->self));
    }

    /* ── THE ROUND OPENS ─────────────────────────────────────────────
     *
     * THE RESET EDGE is what defines this round: zero every voter's
     * vote slot, then stamp ours, then broadcast.  Ordering is the
     * whole of its soundness — the reset PRECEDES the request that
     * solicits the round's ballots, so a ballot present in a slot
     * afterwards answered THIS round.  The reset is also why no round
     * counter is needed, and could not be had: a reply echoes nothing
     * the candidate chose. */
    electionRoundReset_(state, /*preVote=*/false);

    /* THE TEST HOOK'S GAP — between the round's reset and the
     * self-stamp that closes this owner's contribution.  Held, a ballot
     * still in flight from the previous round lands while the round
     * stands open, and the fold credits it once on release.  With no
     * callback installed this DECLINES rather than parking. */
    electionEntryParkIfArmed_(state);

    /* THE SELF-BALLOT, stamped with the same joint-START predicate the
     * fold applies to a peer, so it lands in the bucket the phase
     * decides on (INV-ELECTION-SELF-BALLOT-COUNTS-IN-THE-DECIDING-SET
     * at electionSelfBallot_).  A store cannot fail, so the pre-fix
     * "failed to record self-vote" arm — and the undriven-terminal
     * hazard it guarded — no longer has a producer. */
    electionSelfBallot_(state, /*preVote=*/false);

    /* Check if we already have enough votes (important for single-node
     * clusters).  Evaluated through the FOLD, so a sole voter and a
     * seven-node group take the same code path and the same rule.
     *
     * ONE EVALUATION, AND THE LINE QUOTES IT.  The verdict and the
     * numbers printed beside it are one act: a line whose denominator
     * is re-derived from a second source is how build 101's smoke came
     * to say `votes=1 >= needed=2` while promoting. */
    electionRoundReading reading = {0};
    const bool approved =
        electionRoundEvaluate_(state, /*preVote=*/false, &reading);

    printf("[ELECTION] Node runId=%" PRIu64 ": votes=%" PRIu32 ", need=%" PRIu32
           ", cluster=%" PRIu32 "\n",
           (uint64_t)state->self->runId, reading.votes, reading.needed,
           reading.electorate);

    if (approved) {
        printf("[ELECTION] PROMOTING TO LEADER: votes=%" PRIu32
               " >= needed=%" PRIu32 "\n",
               reading.votes, reading.needed);
        return kraftRpcPromoteToLeader(state);
    }

    kraftRpc vote = {0};
    if (kraftRpcGenerateVoteRequest(state, &vote)) {
        D("REQUESTING VOTE!");
        kraftRpcSendBroadcast(state, &vote);
    } else {
        /* The advertisement did not read: this expiry sends nothing, and
         * the backoff re-armed below re-drives the campaign. */
        D("REQUEST_VOTE skipped: the last log entry could not be read");
    }

    /* stop heartbeats, we aren't a leader */
    state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_STOP);

    /* stop waiting for heartbeats, we know we want an election. */
    state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_STOP);

    /* If this election round produces no winner, retry with a fresh
     * randomized backoff (Raft §5.2).  The re-arm is UNCONDITIONAL:
     * adapters implement the backoff timer as a ONE-SHOT slot that is
     * consumed (disarmed) before this handler runs, so a candidate
     * whose retry skipped the re-arm would never get another election
     * attempt.  A candidate retry (entryRole == CANDIDATE) is exactly
     * the case where the previous arm has already been consumed —
     * skipping it left every state a hard budget of two elections
     * from boot, and a whole cluster could park forever as stuck
     * candidates when peer transport was silent during that window
     * (no inbound RPC arrives to rescue them, and stuck candidates
     * send nothing).  Re-arming on the non-candidate entry paths is
     * idempotent: the arm just rewrites the slot's deadline. */
    state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_START);
    KRAFT_VOTE_TRACE("ELECTION-BACKOFF self=%" PRIu64 " term=%" PRIu64
                     " entryRole=%d backoff_rearmed=1",
                     (uint64_t)state->self->runId,
                     (uint64_t)kraftNodeTermRelaxed(state->self),
                     (int)entryRole);

    /* "A candidate continues in this state until one of three things happens:
     *   - (a) it wins the election,
     *   - (b) another server establishes itself as leader, or
     *   - (c) a period of time goes by with no winner." */

    return true;
}

bool kraftRpcRequestVote(kraftState *state) {
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcRequestVote");
    return electionCampaign_(state, /*convertingProbe=*/false);
}

bool kraftRpcRequestVoteFromProbe(kraftState *state) {
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcRequestVoteFromProbe");
    return electionCampaign_(state, /*convertingProbe=*/true);
}

/* ====================================================================
 * SPEC: Pre-Vote Protocol (Raft thesis §9.6)
 * Pre-vote RPCs prevent election disruption from partitioned nodes
 * ==================================================================== */

/* Populate 'rpc' with pre-vote request */
static bool kraftRpcGeneratePreVoteRequest(kraftState *state, kraftRpc *rpc) {
    if (!state || !rpc) {
        return false;
    }

    kraftRpcPopulate(state, rpc);
    rpc->cmd = KRAFT_RPC_REQUEST_PREVOTE;

    /* CRITICAL: Query ACTUAL log state, not the restated log tail.
     * Same bug fix as kraftRpcGenerateVoteRequest - use fresh log data,
     * and the same max(bound, tail) advertisement. */
    kraftRpcUniqueIndex lastIndex = 0;
    kraftTerm lastTerm = 0;
    if (kraftStateReadLastLogEntry(state, &lastIndex, &lastTerm) != KVIDX_OK) {
        return false; /* the probe sends nothing this expiry */
    }

    rpc->previousIndex = lastIndex;
    rpc->previousTerm = lastTerm;

    return true;
}

/* Pre-Vote Protocol Implementation
 *
 * KEY DIFFERENCES from regular RequestVote:
 * 1. Does NOT increment term
 * 2. Transitions to PRE_CANDIDATE (not CANDIDATE)
 * 3. Uses separate pre-vote tracking vectors
 * 4. If majority pre-votes granted, then start real election
 * 5. If pre-vote denied, stay PRE_CANDIDATE at the same term and probe
 *    again at the next expiry
 *
 * EVERY ELECTION ENTRY COMES HERE, A TIMED-OUT CANDIDACY INCLUDED.  A
 * CANDIDATE whose round expired stands down to PRE_CANDIDATE at the
 * term it holds and probes; only a probe a majority granted burns a
 * term.  The candidate retry used to campaign directly, so a voter
 * whose log could never win re-stood every election timeout and moved
 * every peer's term with it — measured: 448 campaigns in 208 s on one
 * two-voter group whose up-to-date member had adopted each of them and
 * refused each on the log.  A probe moves no term and binds no vote,
 * so standing down to it cannot elect a wrong leader; and the node
 * keeps the self-vote it bound at its current term, so it still
 * refuses a rival at that term exactly as a candidate does.
 *
 * BENEFITS:
 * - Prevents disruption when partitioned nodes reconnect
 * - Reduces unnecessary elections by ~90%
 * - Leader remains stable during temporary partitions
 */
bool kraftRpcRequestPreVote(kraftState *state) {
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcRequestPreVote");
    /* Pre-vote protocol must be enabled */
    if (!state->config.enablePreVote) {
        /* Fall back to regular election */
        return kraftRpcRequestVote(state);
    }

    /* LEADER cannot hold a pre-vote */
    if (IS_LEADER(state->self)) {
        return false;
    }

    /* Learner-by-default gate (self voter-eligibility — see kraft.h).
     * Symmetric with kraftRpcRequestVote: a non-voting learner never
     * enters even the PRE_CANDIDATE probe, so it can neither disrupt a
     * live leader nor self-elect an empty-log phantom group.
     *
     * RE-ARM BEFORE REFUSING, and count it.  This is the timer's entry,
     * and an embedder's slot is a ONE-SHOT consumed before the entry
     * runs, so a bare refusal here parked the state for the life of the
     * process on one ineligible reading — with no line and no counter,
     * the same undriven terminal the role arm below was repaired
     * against.  Eligibility is a level that moves (the learner rule's
     * re-derivation, the END's raise, an undo's restore), so the
     * refusal leaves a successor and the next expiry asks again.
     *
     * THIS IS THE ONE PLACE ELIGIBILITY IS JUDGED for a timer-driven
     * candidacy (with its RequestVote twin for pre-vote-disabled
     * states): an embedder honours every arm, so a pure learner's slot
     * runs too and is refused here once per election timeout.  That
     * cost is taken deliberately — the property "a learner never
     * campaigns" is THIS refusal, and a second predicate at the arm
     * was a second place to be wrong (it turned this very re-arm into
     * a disarm). */
    if (!state->selfVoterEligible) {
        D("Suppressing RequestPreVote: self is a non-voting learner — "
          "re-arming the backoff so the next expiry re-asks");
        kraftNoteElectionRefusedIneligible();
        /* NULL-guarded as the step-down funnel's arms are: this arm used
         * to touch no timer, so a state with unwired slots (a
         * STANDALONE state, a bare test state) reached it safely and
         * must keep doing so. */
        if (state->internals.timer.electionBackoffTimer) {
            state->internals.timer.electionBackoffTimer(state,
                                                        KRAFT_TIMER_START);
        }
        return false;
    }

    /* A LOST DERIVATION CAMPAIGNS NOT (kraftStateLogDerivationLost): its
     * quorum would be counted from, and the names its ballots draw judged
     * against, a fold its log may not hold.  THE EXPIRY IS A DRIVER, beside
     * the learner gate and for the same reason it re-arms: with a
     * configuration latch (f > 0) it re-runs the rollback, the refold and
     * the forward re-fold from f — before any Begin, with no writer scope
     * — and falls through to the campaign when that released the last
     * latch standing; otherwise it re-arms the backoff (the slot is a
     * one-shot the fire consumed) and refuses, so every later expiry
     * re-attempts.  A chain-only latch runs no refold: it is refused and
     * re-armed until the boot fold.  No timer is added. */
    if (kraftStateLogDerivationLost(state) &&
        (!kraftStateConfigRefoldDrive(state) ||
         kraftStateLogDerivationLost(state))) {
        D("Suppressing %s: this state's log derivation is lost — "
          "re-arming the backoff so the next expiry re-attempts",
          "RequestPreVote");
        if (state->internals.timer.electionBackoffTimer) {
            state->internals.timer.electionBackoffTimer(state,
                                                        KRAFT_TIMER_START);
        }
        return false;
    }

    /* THE LEARNER RULE's candidacy check, the pre-vote twin of the one
     * in kraftRpcRequestVote: a state in no run never enters the
     * PRE_CANDIDATE probe either. */
    if (kraftLearnerRuleRefusesCandidacy(state, /*preVote=*/true)) {
        D("Suppressing RequestPreVote: the learner rule refuses a state "
          "whose configuration names self in neither run");
        return false;
    }

    /* We're requesting a pre-vote because we *haven't* heard from our leader
     * in the leader timeout period. But we don't reset leader pointer yet -
     * we only do that if the pre-vote succeeds. */

    /* THE ROLE, READ ONCE: the arms below are one decision over one
     * reading, never a chain of loads a concurrent step-down can fall
     * through. */
    const kraftRole entryRole = kraftNodeRoleAcquire(state->self);
    switch (entryRole) {
    case KRAFT_FOLLOWER:
        /* THE CAMPAIGN'S FIRST INSTANT (kraft.h, campaignStartedUs): the
         * pre-vote is where this node leaves FOLLOWER to seek the seat. */
        state->self->consensus.campaignStartedUs = kraftStateNowUs(state);
        BECOME(PRE_CANDIDATE, state->self);
        break;
    case KRAFT_PRE_CANDIDATE:
        /* Already in pre-vote phase, continue */
        D("Already in PRE_CANDIDATE state, retrying pre-vote");
        break;
    case KRAFT_CANDIDATE:
        /* A CANDIDACY THAT TIMED OUT STANDS DOWN TO THE PROBE AT THE
         * TERM IT HOLDS (see this function's docblock).  The real round
         * it leaves needs no unwinding: its late grants are dropped by
         * the CANDIDATE-only arm that posts them, and the next real
         * round resets every slot before it solicits.  One line per
         * failed candidacy — every later probe starts from
         * PRE_CANDIDATE. */
        BECOME(PRE_CANDIDATE, state->self);
        kraftNoteElectionCandidacyReprobed();
        kraftLogLine("[KRAFT] ELECTION reprobe: group=%" PRIu64 " node=%" PRIu64
                     " term=%" PRIu64
                     " — the candidacy at this term timed out; standing "
                     "as a pre-candidate at the same term until a "
                     "majority grants the probe\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId,
                     (uint64_t)kraftNodeTermRelaxed(state->self));
        break;
    case KRAFT_LEADER:
    default:
        /* A LEADER returned above; reaching here means the role moved
         * between the two reads.  RE-ARM BEFORE REFUSING: the
         * embedder's slot is a ONE-SHOT consumed before this entry
         * runs, and a refusal that leaves no armed successor is an
         * undriven terminal the election path has no backstop for. */
        D("Cannot start pre-vote from state: %s — re-arming the backoff "
          "so the refusal does not consume this state's last election "
          "driver",
          kraftRoles[entryRole]);
        state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_START);
        return false;
    }

    /* CRITICAL DIFFERENCE: Do NOT increment term for pre-vote!
     * This is the key property that prevents disruption. */

    /* Record the term when this pre-vote was initiated.
     * Bug fix: Late pre-vote replies must be rejected if they arrive after
     * we've already transitioned to a real election (term has changed).
     *
     * AND THE VOTE BINDING IT WAS OPENED UNDER: the two together are the
     * round's premise, which the conversion re-tests in the act that
     * binds (kraftRpcRequestVoteFromProbe). */
    KRAFT_VOTE(state).preVoteTerm = kraftNodeTermRelaxed(state->self);
    KRAFT_VOTE(state).preVoteVotedFor = KRAFT_VOTED_FOR(state);

    /* THE RESET EDGE for this probe round — the same act, the same
     * ordering argument and the same seat as the real election's (see
     * kraftRpcRequestVote): reset, then park if the level stands, then
     * stamp our own, then broadcast. */
    electionRoundReset_(state, /*preVote=*/true);
    electionEntryParkIfArmed_(state);
    electionSelfBallot_(state, /*preVote=*/true);

    /* Check if we already have enough pre-votes (important for single-node
     * clusters), through the FOLD — same evaluator, same rule as the
     * real election this probe converts into, and the SAME single
     * evaluation the diagnostics below quote. */
    electionRoundReading reading = {0};
    const bool approved =
        electionRoundEvaluate_(state, /*preVote=*/true, &reading);

    D("[PRE-VOTE] Node runId=%" PRIu64 ": pre-votes=%" PRIu32 ", need=%" PRIu32
      ", cluster=%" PRIu32,
      (uint64_t)state->self->runId, reading.votes, reading.needed,
      reading.electorate);

    if (approved) {
        D("[PRE-VOTE] PRE-VOTE SUCCEEDED: pre-votes=%" PRIu32
          " >= needed=%" PRIu32 ". Starting real election.",
          reading.votes, reading.needed);
        /* Pre-vote succeeded, now start real election — through the
         * conversion, which re-tests this round under the binding the
         * same way the fold's does. */
        return kraftRpcRequestVoteFromProbe(state);
    }

    kraftRpc preVote = {0};
    if (kraftRpcGeneratePreVoteRequest(state, &preVote)) {
        D("REQUESTING PRE-VOTE (term will NOT be incremented)!");
        kraftRpcSendProbe(state, &preVote);
    } else {
        /* The advertisement did not read: this expiry probes nothing, and
         * the backoff re-armed below re-drives it. */
        D("REQUEST_PREVOTE skipped: the last log entry could not be read");
    }

    /* stop heartbeats, we aren't a leader */
    state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_STOP);

    /* stop waiting for heartbeats, we know we want a pre-vote. */
    state->internals.timer.leaderContactTimer(state, KRAFT_TIMER_STOP);

    /* If the pre-vote round produces no winner, retry with a fresh
     * randomized backoff.  Unconditional for the same reason as the
     * real-election path above: adapter backoff slots are one-shot,
     * so a PRE_CANDIDATE/CANDIDATE retry entering here has already
     * consumed its previous arm and would otherwise never re-fire. */
    state->internals.timer.electionBackoffTimer(state, KRAFT_TIMER_START);

    return true;
}
