#ifndef KRAFT_READ_INDEX_H
#define KRAFT_READ_INDEX_H

#include "kraft.h"

/* ReadIndex Protocol (Raft thesis §6.4)
 *
 * Enables linearizable reads without writing to the log, providing
 * dramatically higher read throughput (~100x improvement).
 *
 * Protocol:
 * 1. Leader receives read request
 * 2. Leader records current commitIndex as readIndex
 * 3. Leader sends AppendEntries heartbeat to confirm leadership
 * 4. Once majority confirms, read at readIndex is safe (linearizable)
 * 5. Execute read and return result
 *
 * Safety: Ensures we're still leader and no committed entries are missing.
 */

/* Status codes for ReadIndex operations */
typedef enum {
    KRAFT_READINDEX_OK = 0,
    KRAFT_READINDEX_NOT_LEADER = 1,
    KRAFT_READINDEX_TIMEOUT = 2,
    KRAFT_READINDEX_INVALID_REQUEST = 3,
    /* Raft §6.4: this leader has not yet COMMITTED an entry in its
     * current term, so its commitIndex may lie below entries committed
     * under the previous leader — handing it out as a readIndex would
     * certify a stale frontier.  Bounded: the §5.4.2 no-op commits
     * within ~1 round trip (Begin re-nudges it if the promote-time
     * append failed), after which Begin succeeds.  Callers treat this
     * as PENDING-class, never a terminal. */
    KRAFT_READINDEX_NO_TERM_COMMIT = 4,
    /* A NON-BLOCKING Begin (kraftReadIndexBeginRound with
     * nonblocking=true) found `logReadLock` held by an off-owner log
     * reader and declined to queue behind it.  Nothing was armed and nothing
     * was consumed, so the caller simply attempts again later.  Callers treat
     * this as PENDING-class exactly like NO_TERM_COMMIT; the distinction exists
     * for attribution, not for policy. */
    KRAFT_READINDEX_WOULD_BLOCK = 5,
} kraftReadIndexStatus;

/* State of a pending read request */
typedef enum {
    KRAFT_READINDEX_PENDING = 0,       /* Waiting for heartbeat confirmation */
    KRAFT_READINDEX_CONFIRMED = 1,     /* Majority confirmed, safe to execute */
    KRAFT_READINDEX_TIMEOUT_STATE = 2, /* Timed out waiting for confirmation */
} kraftReadIndexState;

/* THE CONFIRMATION WINDOW, in ONE place.  A round that has not
 * confirmed within it is swept by kraftReadIndexProcess; the forwarded
 * service window nests strictly below it; and a caller that must place
 * an act INSIDE a live round's window reads it from here rather than
 * restating the number.  Default 1000 ms; the effective value is the
 * embedder-tunable state->readIndex.timeoutMs when set, so a
 * freshly-formed or slow cluster can widen the window instead of
 * retry-storming. */
#define KRAFT_READINDEX_TIMEOUT_MS 1000
#define KRAFT_READINDEX_TIMEOUT(state)                                         \
    ((state)->readIndex.timeoutMs ? (state)->readIndex.timeoutMs               \
                                  : (uint64_t)KRAFT_READINDEX_TIMEOUT_MS)

/* Initialize ReadIndex tracking for a kraftState */
void kraftReadIndexInit(kraftState *state);

/* Cleanup ReadIndex tracking */
void kraftReadIndexFree(kraftState *state);

/* ONE ROUND'S HANDLE.
 *
 * A round is identified by `roundId`, NEVER by `readIndex`: two rounds
 * armed while commitIndex is unmoved carry the same index and different
 * arm instants, and every §6.4 obligation is quantified over the arm
 * instant.  `readIndex` stays the index the consumer must wait for and
 * `armTerm` the leadership view the round armed under — both are data
 * the consumer reads, neither is a key.
 *
 * roundId == 0 means "no round": nothing was armed, nothing is held,
 * and a release naming it is an unambiguous no-op.  A live round is
 * never minted with id 0, so the two can never be confused — which the
 * retired index-as-handle contract could not say, because a genuine
 * round at commitIndex 0 and the "no round" value were the same
 * number. */
typedef struct kraftReadIndexRound {
    uint64_t roundId;              /* 0 <=> no round */
    kraftRpcUniqueIndex readIndex; /* the index to wait for */
    kraftTerm armTerm;             /* the view this round armed under */
} kraftReadIndexRound;

/* Begin a new read round (leader only).
 *
 * On KRAFT_READINDEX_OK, *out carries the round's identity, its index
 * and its arm term; the caller then waits for
 * kraftReadIndexIsReadyRound() on that id and releases the slot with
 * kraftReadIndexCompleteRound() on that same id.  On any other status
 * *out is ZEROED — nothing was armed, and nothing must be released.
 *
 * The status is returned in its own channel rather than smuggled into
 * the value domain as a negative index: an index is a legitimate
 * unsigned quantity, and overloading its sign forced every caller to
 * pattern-match error codes against numbers that could also be data.
 *
 * `nonblocking` selects the try-lock policy for `logReadLock`, the
 * §6.4 gate's log-tail probe, which a committed-entry reader off the
 * owner may hold: contended -> return KRAFT_READINDEX_WOULD_BLOCK.
 * Nothing has been allocated or registered; the caller retries.
 *
 * NOTHING IS SENT BY A BEGIN.  The round is published unstamped; the
 * state's owner confirms every round armed since its last confirming
 * broadcast with ONE stamp and ONE broadcast (kraftReadIndexConfirmArmed),
 * and every heartbeat stamps the rounds armed before it.  The owner
 * calls kraftReadIndexConfirmArmed at the close of each batch of its
 * acts, an embedder with no batch after each Begin, and the library after
 * each AppendEntries OK.  A sole voter's rounds confirm inside that call
 * or inside the beat that stamped them.
 *
 * For embedders whose caller runs on a thread that also owns timed
 * backstops (e.g. a worker that owns scheduled timers, a proxy
 * deadline sweep or a maintenance-cron beat), this is the only
 * legal `nonblocking` setting.
 */
kraftReadIndexStatus kraftReadIndexBeginRound(kraftState *state,
                                              bool nonblocking,
                                              kraftReadIndexRound *out);

/* Process pending ReadIndex requests (called during heartbeat processing)
 *
 * This should be called after receiving AppendEntries responses to check
 * if we've achieved quorum confirmation for any pending reads.
 */
void kraftReadIndexProcess(kraftState *state);

/* Stamp every round that armed without a baseline, at the CURRENT send
 * stamp, and answer how many it stamped.  OWNER-THREAD ONLY, and
 * immediately before a broadcast (the confirming one, or a heartbeat):
 * the two together are the one act that makes a round's arm stamp an
 * identity rather than a race (the proof is written at the definition).
 * The unstamped rounds are the pool's tail, so a pass costs the rounds
 * it stamps; one with nothing unstamped answers 0. */
uint32_t kraftReadIndexArmPendingStamps(kraftState *state);

/* THE CONFIRMING BROADCAST, on the state's owner: when a round is
 * unstamped and no earlier confirming broadcast is unanswered (the newest
 * stamped round is confirmed, or none is pooled), stamp every unstamped
 * round at one value, broadcast one entry-less AppendEntries and run the
 * confirmation pass (which confirms a sole voter's rounds at once).
 * True when it broadcast.  No check-quorum, no slot, no cadence witness:
 * those are the heartbeat's.  Rounds armed while a broadcast is
 * unanswered wait for its answer, whose AppendEntries OK makes the next
 * confirming broadcast in its own act, or for the next heartbeat, which
 * stamps them.  Called by the owner at the close of each batch of its
 * acts, by an embedder with no batch after each Begin, and by the library
 * after each AppendEntries OK. */
bool kraftReadIndexConfirmArmed(kraftState *state);

/* Is THIS round safe to execute?
 *
 * Answers for the UNIQUE request whose roundId equals `roundId`, and
 * for no other.  A round with no slot — the timeout sweep or the
 * role-transition retirement got there first — is NOT ready and is
 * counted (kraftReadIndexRoundLookupMissTotal); roundId 0 is likewise
 * never ready.  The caller's own bounded deadline is what turns a
 * persistent not-ready into a determinate refusal. */
bool kraftReadIndexIsReadyRound(kraftState *state, uint64_t roundId);

/* Release THIS round's tracking slot after executing (or abandoning)
 * the read.  Exact-id match, so a release can only ever destroy the
 * slot of the round that asked for it.  roundId 0 is a no-op; an id
 * with no slot is a no-op and is counted as a lookup miss. */
void kraftReadIndexCompleteRound(kraftState *state, uint64_t roundId);

/* LEADERSHIP-STINT RETIREMENT.  Removes EVERY pending round — not only
 * the ones whose armTerm differs from the current term — and answers
 * every FORWARD gated on a retired round with an immediate in-time
 * negative.
 *
 * INV-READINDEX-CERTIFICATE-BOUNDED-BY-STINT.  A readIndex certificate
 * is confirmable only within the leadership stint that armed it: no
 * round survives a departure funnel, so a certificate minted under a
 * stint that has ended can admit no read.  This function is the one
 * discharge of that invariant; the consumer-side witness is
 * `certificate_term_mismatch_total` moving when a superseded
 * certificate is refused, with `serve_admitted_stale_term_total`,
 * `certificate_request_mismatch_total` and
 * `session_floor_violation_total` staying zero.  The level hook
 * `kraft.check_quorum.hold` (rpcLeader.c) is the inducer that keeps a
 * deposed leader from noticing its own departure, which is how a pin
 * holds this schedule rather than racing two timers for it.
 *
 * Called at every boundary of a leadership stint: each departure funnel
 * (the canonical step-down, and the membership self-removal that leaves
 * leadership inline at the SAME term) and promotion.
 *
 * WHY ALL, not only the foreign-term ones.  A round is confirmable only
 * by a LEADER, and only against echoes of its own arm term.  The moment
 * this state stops leading, every round it holds is unconfirmable —
 * whether or not the term moved.  The term predicate this replaces was
 * a proxy for "the view changed" that missed the two departures which
 * do not advance the term (leadership transfer, and self-removal from
 * the membership): those rounds sat pending until the state's NEXT
 * promotion, unusable the whole time because exact-id matching means
 * nothing else can be answered from them.
 *
 * SAFETY.  Retirement never serves a value; it only removes the slot
 * that could have admitted one.  The consumer observes it as not-ready
 * plus a non-leader poll — the determinate retryable class it already
 * renders — so no new terminal is introduced and no read can be
 * admitted by this call.  Retiring MORE rounds than before can
 * therefore only convert a wait into a bounded refusal.
 *
 * Each retired round is counted by WHICH boundary it crossed, read off
 * the round itself rather than off the call site: armTerm != the
 * state's current term is the term-change arm, armTerm == it is the
 * same-term departure arm (see the kraftNoteReadIndexRoundRetired*
 * contracts in kraft.h). */
void kraftReadIndexRetireAllRounds(kraftState *state);

/* ===================================================================
 * CONFIRMATION HOLD (test instrument; driven by an embedder's
 * test level hook)
 * ===================================================================
 *
 * While the hold is armed, kraftReadIndexProcess still walks the
 * pending pool and still reads every peer's echoed send stamp — the
 * quorum evidence keeps accumulating exactly as it does unheld — but
 * it does NOT raise `confirmed` on any round that armed at or after
 * the hold's arm instant.  A round already confirmed keeps its
 * certificate: a hold withholds a verdict, it never withdraws one.
 *
 * This is a LEVEL, not a sleep.  Nothing parks, no kraft thread is
 * blocked, and the confirming heartbeat keeps flowing; the only effect
 * is which rounds a pass is willing to mark ready.  On release the very
 * next pass confirms each held round from ITS OWN post-arm echoes,
 * which is what makes the hold usable as a schedule: a round armed
 * under the hold is provably confirmed by evidence that postdates its
 * own arm.
 *
 * THE EXPIRY IS MANDATORY, for the same reason the accept+parse park's
 * is: an armed hold makes every new linearizable read on this state
 * refuse at its consumer's deadline, so a fixture that died mid-test
 * would otherwise hand the next one a node whose reads never confirm.
 *
 * THE WINDOW BEGINS AT THE CALLER'S INSTANT.  `fromMs` is the instant
 * the hold came into force, in the state's clock (kraftStateNowMs, the clock a
 * round's arm instant is stamped in), and the window is [fromMs, fromMs +
 * budgetMs): "NEW rounds only" is measured from `fromMs`, never from
 * this call, so a caller that decides the hold at one instant and
 * applies it later holds every round armed in between.  `budgetMs` is
 * the window's length in milliseconds; the caller clamps it to its own
 * operator-visible ceiling.  A window whose end has already passed is
 * cleared by the next confirmation pass.  `armed=false` releases
 * immediately (`fromMs` is ignored), and the expiry is the backstop,
 * never the plan.
 *
 * Both fields are the state's owner's, with the pending pool they
 * govern, so an arm and a confirmation pass are two acts in one
 * program order and can never interleave halfway.
 *
 * WHERE A HELD ROUND IS OBSERVED, AND IT IS EVERY ARM.  The hold is a
 * property of the ROUND, so it is observed wherever that round's
 * outcome is asked for — and a round is asked about by whichever
 * consumer armed it, never by one place:
 *
 *   LOCAL — the consumer polls its own round's readiness on the leader
 *     that armed it.  The embedder's await layer tests
 *     kraftReadIndexRoundConfirmHeld on a not-ready poll and fires the
 *     level's marker there.
 *   FORWARDED THROUGH KRAFT — a peer owning a replica it does not lead
 *     sent KRAFT_RPC_READ_INDEX; the round was begun by
 *     kraftReadIndexForwardReceive and its outcome is asked for by
 *     kraftReadIndexForwardDrain's scan, which evaluates the same
 *     predicate and advances `readIndex.fwdHeldObserved`.  This node
 *     holds no consumer handle for such a round and the requester's
 *     handle returns at its remote arm, so that scan is the only place
 *     the hold can be seen biting on this route.
 *   FORWARDED THROUGH THE EMBEDDER — an embedder that carries the
 *     request on a channel of its own (e.g. its own backplane) calls
 *     kraftReadIndexBeginRound here and polls the round itself.  kraft
 *     never sees that consumer, so the observation is owed at the
 *     embedder's own poll, against this same predicate.
 *
 * The embedder owns the MARKER on every arm — kraft cannot reach the
 * marker registry — and on the kraft-forwarded arm it fires once per
 * advance of that counter, so the level's hit count is the same
 * quantity whichever route a held round took.  WHICH ROUTE A READ TAKES
 * IS A FUNCTION OF PLACEMENT, so an arm left unobserved is a level that
 * is armable and invisible at ordinary topologies, not a corner. */
void kraftReadIndexConfirmHoldSet(kraftState *state, bool armed,
                                  uint64_t fromMs, uint64_t budgetMs);

/* Is THIS round's confirmation currently being withheld by the hold?
 * False for roundId 0, for a round with no slot, and whenever the hold
 * is unarmed or already expired.  Read-only: unlike the confirmation
 * pass it never clears an expired hold, so a diagnostic reader cannot
 * change what the next pass will do. */
bool kraftReadIndexRoundConfirmHeld(kraftState *state, uint64_t roundId);

/* ===================================================================
 * Forwarded ReadIndex (KRAFT_RPC_READ_INDEX / _RESP), Raft thesis §6.4
 *
 * A node holding only a follower replica of a group forwards a readIndex
 * REQUEST to the group leader; the leader runs its readIndex protocol and,
 * once confirmed, replies the committed readIndex.  The requester then waits
 * for its own local apply to reach that index and reads its local replica —
 * committed-consistent, with no operand bytes on the wire.
 * =================================================================== */

/* LEADER side: handle an incoming KRAFT_RPC_READ_INDEX.  If we are the group
 * leader, begin a readIndex and track the requester for a deferred reply; if
 * not, reply immediately with success=false so the requester re-resolves the
 * leader.  Reads the requester's correlation id from rpc->entry. */
void kraftReadIndexForwardReceive(kraftState *state, kraftRpc *rpc);

/* LEADER side: reply to any forwarded readIndex whose index has now confirmed
 * (and drop timed-out ones).  Call after kraftReadIndexProcess on the AE-OK
 * path so confirmations flush promptly. */
void kraftReadIndexForwardDrain(kraftState *state);

/* REQUESTER side: handle an incoming KRAFT_RPC_READ_INDEX_RESP — decode
 * {requestId, readIndex, success, responderTerm, responderRoundId} and
 * hand off to the embedder hook
 * (internals.readIndexForward.on_read_index_resp) to resolve the await. */
void kraftReadIndexForwardRespReceive(kraftState *state, kraftRpc *rpc);

/* REQUESTER side: send a KRAFT_RPC_READ_INDEX to this group's current leader
 * carrying `requestId`.  Returns true if a request was sent (a leader is
 * known and is not ourself), false otherwise (caller falls back / retries). */
bool kraftReadIndexForwardRequest(kraftState *state, uint64_t requestId);

#endif /* KRAFT_READ_INDEX_H */
