#ifndef RPC_LEADER_H
#define RPC_LEADER_H

#include "rpc.h"

/* Append 'data' to 'rpc' as new entry */
bool kraftRpcPopulateEntryAppend(kraftState *state, kraftRpc *rpc,
                                 kraftStorageCmd cmd, const void *data,
                                 size_t len);

/* Mint + append + broadcast ONE pre-minted control entry (the §5.4.2
 * election no-op, the readIndex liveness no-op, joint-consensus
 * START/END) in ONE attempt: a refusal (a foreign bracket, a mint
 * collision, a storage refusal, the transfer freeze) returns false with
 * nothing minted and its class noted, and no thread waits.  An act of
 * the state's owner (a checked entry); the refused entry is re-driven
 * by its owner's next act.  See the definition for why a refused no-op
 * nobody re-drives is a correctness loss rather than a hiccup. */
bool kraftRpcLeaderAppendControlEntry(kraftState *state, kraftStorageCmd cmd,
                                      const void *data, size_t len);

/* THE OWN-TERM NO-OP RE-DRIVE, the one guard every gate that waits on an
 * entry of this leader's term shares: when the log's tail term
 * `tailTerm` (read by the caller) is below `ownTerm` and no leadership
 * transfer is in flight, append the election no-op through
 * kraftRpcLeaderAppendControlEntry.  A tail with no own-term entry — the
 * promotion's no-op refused by the control funnel — has nothing that
 * will ever commit at this term, so a gate that refuses for want of one
 * must append it itself.  Idempotent by the tail-term test: after one
 * append the tail holds one, so it cannot loop.  The transfer guard is
 * the frozen frontier's: under a standing transfer the mint refuses
 * every entry, so the re-drive is not owed until the transfer ends.
 * Answers NOT_OWED when the
 * guard does not hold, APPENDED or REFUSED when the append ran.  An
 * act of the state's owner. */
typedef enum kraftOwnTermNoopRedrive {
    KRAFT_OWN_TERM_NOOP_NOT_OWED = 0,
    KRAFT_OWN_TERM_NOOP_APPENDED,
    KRAFT_OWN_TERM_NOOP_REFUSED,
} kraftOwnTermNoopRedrive;
kraftOwnTermNoopRedrive kraftRpcLeaderRedriveOwnTermNoop(kraftState *state,
                                                         kraftTerm ownTerm,
                                                         kraftTerm tailTerm);

/* THE OWN-TERM DRIVE: when this RAFT leader's tail holds no entry of
 * its own term, re-drive the election no-op
 * (kraftRpcLeaderRedriveOwnTermNoop).  Called by the leader's heartbeat
 * act and by both admission refusals; idempotent by the tail-term test,
 * and not owed under a standing transfer.  An act of the state's owner.
 *
 * The heartbeat act calls it while the F(term) latch is unset, so a
 * promotion no-op refused at its one attempt lands on a later beat.
 * The admission refusals (internals.submit.admit refused an append at a
 * leader's mint point) call it after the hook returned and before the
 * refusal is noted, in the same owner act, so it is no re-entry of the
 * hook: an embedder that admits an entry only once an own-term entry
 * has applied (the control state's append door) would otherwise wait on
 * an entry nothing appends. */
void kraftRpcLeaderOwnTermNoopDrive(kraftState *state);

/* Interal API for event loop processing */
bool kraftRpcProcessLeader(kraftState *state, kraftRpc *rpc,
                           kraftRpcStatus *status);

/* THE ONE WRITER OF A PEER'S REPLICATION RECORD.
 *
 * A record is seeded when nothing this leader believes about the peer's
 * log survives an edge: a NEW STINT (promotion seeds every peer; a first
 * contact seeds a fresh record; a re-seated member out of the known-peers
 * table seeds the object the table kept) or the peer's OBSERVED RESTART.
 * Every edge writes the same fields — match 0, next frontier + 1,
 * visible 0, the drive's flag and memory, the slot, the holds, the
 * install fields and await, the echo stamp.  No field belongs to the
 * peer's incarnation rather than to the edge: no answer of a superseded
 * process reaches the owner after the restart edge (the argument is at
 * the definition), so a restart needs nothing a stint does not.
 * `frontier` is the CALLER's reading (promotion reads the log's last
 * entry once before its walk; the restart edge reads it at rest;
 * an embedder's re-seat passes the pre-mint tail from inside the leader's
 * open log transaction, where the bound-aware read would already see the
 * appended START).  Bumps no counter and names no edge: each caller logs
 * its own reason, and the restart edge's paired counter stays with
 * kraftLeaderPeerRecordResetOnRestart. */
void kraftLeaderPeerRecordSeed(kraftState *state, kraftNode *node,
                               kraftRpcUniqueIndex frontier);

/* THE OBSERVED-RESTART RESET.  Re-initialise ONE
 * peer's replication record — `matchIndex = 0`,
 * `nextIndex = lastLogIndex + 1`, `lastCatchupThroughIndex = 0`,
 * `lastEchoedSendStamp = 0`, and the OUTSTANDING CATCH-UP BATCH with
 * its send stamp and both resume holds (INV-CATCHUP-BOUNDED-REPAIR,
 * kraft.h) — because the embedder has OBSERVED that
 * peer's process restart (an incarnation change at the handshake), and
 * the returning process will never answer a frame sent to the one
 * before it.
 *
 * It exists because a leader that KEEPS its term across a follower's
 * restart never runs the promotion walk that writes those same fields
 * for every peer, and a follower that lost durable entries then comes
 * back with a log SHORTER than the record the leader holds for it.
 * Without this the repair is the MISMATCH walk-back's probe, one
 * heartbeat interval per index of the gap; with it, one round trip.
 *
 * Call it for EVERY consensus state the restarted peer participates in
 * — a multi-raft embedder owes it the singleton and every per-group
 * state, since each holds its own record for that peer.  Safe on a
 * state where this node does not lead (the record is simply re-based on
 * this node's own frontier, and a later promotion seeds it again through
 * the same writer, kraftLeaderPeerRecordSeed), and safe for a voter, a
 * joint-round joiner or a learner alike.
 *
 * `nodeId` is matched EXACTLY against the replication sets — the
 * containers a leader's per-peer record can live in, learners
 * included — so 0 is an ordinary identity here and not a sentinel: a
 * caller that means "no identity was decoded" owes that refusal at its
 * own boundary, never to this walk.
 *
 * A leadership transfer of this state aimed at `nodeId` ends in the same
 * act when a record was reset (kraftTransferLeadershipCancelLocked): its
 * gate and its invitation read the target's record, which the seed has
 * just zeroed.
 *
 * Returns true iff a record for `nodeId` was found and reset, so the
 * caller can count resets against the restarts that produced them.
 * Thread discipline — which threads write these fields, which of them
 * are atomic (the four an off-owner reader takes) and which are plain
 * owner fields — is stated at the definition, beside the argument for
 * why the walk is total. */
bool kraftLeaderPeerRecordResetOnRestart(kraftState *state, kraftNodeId nodeId);

/* User function for sending an RPC to other nodes from the Leader */
bool kraftRpcLeaderSendRpc(kraftState *state, kraftRpc *rpc);

/* Send a per-follower catchup AE directly.  The broadcast's per-peer
 * gate (`eventLoopSendOneNode`) never calls it: a peer the gate skips
 * (behind the frame, or held by the catch-up cap) is flagged
 * `catchupPending`, and the heartbeat-driven drive, the MISMATCH resend
 * and the departing member's last catch-up call this.  It pushes
 * entries from `previousIndex+1` forward, capped at `maxBytes`, in one
 * batched AE.
 *
 * `previousIndex` is the follower's last-known-acked index
 * (its nextIndex - 1).
 *
 * `maxBytes` IS AN ADMISSION THRESHOLD, NOT A CEILING, and the
 * difference is load-bearing.  An entry is admitted whenever the batch
 * is STILL BELOW `maxBytes`, so every entry in a batch STARTS below it
 * and the last one may carry the batch up to one entry ABOVE it.  A
 * ceiling would refuse an entry larger than the cap outright and wedge
 * catch-up on the first one; the admission rule instead guarantees a
 * batch is never empty while entries remain.  Read it as: the longest
 * prefix whose every entry began below `maxBytes`.
 *
 * Answers what the builder did:
 *   SHIPPED          a batch went out;
 *   NOTHING_TO_SHIP  no entry was encoded (the benign classes the empty
 *                    batch's refusal names, a refusal before the reads),
 *                    and no frame went out;
 *   READ_FAILED      a store read the batch needed FAILED (the batch's
 *                    first entry, its previous position, a re-fetch, a
 *                    later entry): no frame, no reset to the log's start,
 *                    the peer's record and the builder's anchor restored
 *                    to their values at entry.  The drive re-raises the
 *                    peer's flag so the next drain re-drives it; a failed
 *                    read is never "no entry" and never a hole. */
typedef enum kraftCatchupShipVerdict {
    KRAFT_CATCHUP_SHIPPED = 0,
    KRAFT_CATCHUP_NOTHING_TO_SHIP,
    KRAFT_CATCHUP_READ_FAILED,
} kraftCatchupShipVerdict;

[[nodiscard]] kraftCatchupShipVerdict
kraftRpcLeaderCatchupShip(kraftState *state, kraftNode *node,
                          kraftRpcUniqueIndex previousIndex, uint32_t maxBytes);

/* THE CATCH-UP CAP's two readers' accessors (test hook,
 * config.testCatchupCapIndex; contract in kraft.h): the cap while armed
 * AND unexpired, else 0 — one relaxed load when unarmed, no clock read —
 * and the marker fire for a frame the cap held.  Read by the catch-up
 * builder and by the broadcast's per-peer gate (rpc.c), the only two
 * places an entry-carrying AppendEntries leaves a leader. */
kraftRpcUniqueIndex kraftLeaderCatchupCapActive(const kraftState *state);
void kraftLeaderCatchupCapFire(kraftState *state);

/* THE FAREWELL FRAME to a member a joint round removes: ONE entry-less
 * AppendEntries carrying `leaderCommit` and a REAL (index, term) pair
 * from this leader's log, sent from the END's commit transition
 * immediately before the GOAWAY.
 *
 * It exists because the catch-up above CANNOT carry this: the departing
 * peer is normally AT the frontier when the END commits, so the builder
 * encodes nothing and refuses — correctly, for a repair drive whose next
 * pass is one heartbeat away, and fatally for a peer whose fan-out the
 * same transition has just closed.  A departing member's own commit of
 * the END is what runs its retirement, so this frame is the whole
 * message it needs.
 *
 * It is NOT the entry-less frame the builder's refusal exists to stop:
 * that one carries `previousIndex == 0`, the one shape a follower's
 * log-match gate skips, so its OK acknowledges nothing.  This one names
 * a pair the follower must HOLD (the highest entry at or below its own
 * reported match point), so the gate runs and the OK names that index.
 *
 * Call it ONLY when the ordinary catch-up sent nothing, and only from
 * the leader: it stamps no in-flight batch and has no next pass, so it
 * is deliberately outside INV-CATCHUP-BOUNDED-REPAIR's gate.  Returns
 * true iff a frame reached the wire; a refusal moves the MUST-STAY-ZERO
 * rail `kraft_farewell_unsent_total`. */
bool kraftRpcLeaderSendFarewell(kraftState *state, kraftNode *node);

/* THE COMMIT NOTICE to a member that stays: the farewell's anchor
 * (the highest entry this leader holds at or below the peer's match
 * point) on an entry-less AppendEntries carrying `leaderCommit`, sent
 * through kraftRpcSendUnasked: it takes no stamp and draws no OK.
 * Sent whenever the committed prefix a member holds
 * grows: on a commit advance, to every member whose match point exceeds
 * the commit before it; and to a member whose OK lifts its match point
 * from below a commit already taken.  The commit it carries is capped
 * at its anchor.  At every acknowledgement level.  Silent when there is
 * no anchor.  Leader-only, on the state's owner.  Returns true iff a
 * frame reached the wire. */
bool kraftRpcLeaderSendCommitNotice(kraftState *state, kraftNode *node);

/* THE per-batch byte cap every catch-up driver passes for `maxBytes`:
 * the heartbeat drain's pass over both runs, and the retirement
 * announce in the JOINT_CONSENSUS_END's commit transition.  Correctness
 * never depends on it — a batch has always been a partial prefix whose
 * every entry started below the threshold (so its last entry may end
 * above it), and the follower's ack drives the next one — so the figure
 * bounds one serial unit of encode work and nothing else. */
#define KRAFT_CATCHUP_MAX_BYTES_PER_BATCH (2u * 1024u * 1024u)

/* Send a custom RPC where user RPC source may have multiple entries we can
 * form into an RPC _once_ instead of appending N times, and write the
 * kraft-assigned [first, last] index range (in monotonic submission order)
 * into out-params when non-NULL.  Embedders gating a synchronous reply path
 * on commit await use the range to bound their wait against the apply
 * callback's published lastApplied watermark.
 *
 * `out_term` (may be NULL) receives the TERM the range was minted
 * under, read beside the indices in the mint's own act.  It is the other half
 * of the entry's identity: `commitIndex >= index` is satisfied by whatever
 * entry stands at that index, and after a leadership change that can be a later
 * leader's (Raft Figure 8), so a consumer holding only the range cannot ask
 * whether the entry is still the one it appended.  The forwarded-proposal RESP
 * carries it back to the requester for exactly that question. */
bool kraftRpcLeaderSendRpcCustomV2(
    kraftState *state, void *customSource, const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry), kraftRpcUniqueIndex *out_first_index,
    kraftRpcUniqueIndex *out_last_index, kraftTerm *out_term);

/* THE SAME SUBMIT, WITH THE REFUSAL CLASS AND THE CALLER'S TERM FENCE.
 * `out_why` (may be NULL) names the refusal class on false and NONE on
 * true.  `expected_term` non-zero mints only while the term the range
 * would be stamped with equals it — one more conjunct of the
 * one-writer-per-term re-test, in the same act — and refuses TERM_FENCED
 * with nothing minted otherwise; 0 is unfenced. */
bool kraftRpcLeaderSendRpcCustomV2Ex(
    kraftState *state, void *customSource, const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry), kraftRpcUniqueIndex *out_first_index,
    kraftRpcUniqueIndex *out_last_index, kraftTerm *out_term,
    kraftTerm expected_term, kraftSubmitRefusal *out_why);

/* Persist user data to disk as appropriate (i.e. if not replicating,
 * just commit to local db, else run the kraft state machine).  V2
 * variant additionally writes the assigned index range (RAFT mode)
 * or the post-write currentIndex range (STANDALONE mode) into out-
 * params when non-NULL.  Out-params are written iff the function
 * returns true. */
bool kraftRpcLeaderPersistCustom(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone);
bool kraftRpcLeaderPersistCustomV2(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone,
    kraftRpcUniqueIndex *out_first_index, kraftRpcUniqueIndex *out_last_index);
/* PersistCustomV2 with the term the entries were minted under, the
 * refusal class and the caller's term fence (`expected_term`, 0 =
 * unfenced), threaded to kraftRpcLeaderSendRpcCustomV2Ex in RAFT mode;
 * the standalone arm applies the same fence to the term its writer is
 * handed.  `out_origin` names the file a refusal was taken on, beside
 * `out_why` (INV-A-REFUSED-BEGIN-IS-A-REFUSAL): the log for a failed max
 * read, a refused log Begin and the RAFT arm's store refusals; the
 * writer's own report for a Begin the writer took; NONE otherwise. */
bool kraftRpcLeaderPersistCustomV2Ex(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone,
    kraftRpcUniqueIndex *out_first_index, kraftRpcUniqueIndex *out_last_index,
    kraftTerm *out_term, kraftTerm expected_term, kraftSubmitRefusal *out_why,
    kraftRefusalOrigin *out_origin);

/* THE GUARDED LEADER-SIDE COMMIT ADVANCE for index N, and the safety
 * contract it enforces: commitIndex advances to N if and ONLY if
 *
 *   (a) a majority of EVERY quorum set of the current configuration
 *       phase has logged N (both sets during a joint window), AND
 *   (b) log[N].term == this leader's currentTerm — read from OUR OWN
 *       log, never the term a follower reported for that index.
 *
 * (b) is Raft §5.4.2: "a leader cannot determine commitment using
 * replica counts for entries from previous terms; only log entries
 * from the leader's current term are committed by counting replicas.
 * Once an entry from the current term has been committed in this way,
 * then all prior entries are committed indirectly because of the Log
 * Matching Property."  Without (b) the log loses Figure 8: a
 * prior-term entry committed on a majority, then legally overwritten
 * by a later leader holding a higher-term entry at the same index.
 *
 * ONE FUNNEL, and it is this one.  The AppendEntries-OK driver and both
 * sole-voter self-commit arms advance the commit through here, so a commit
 * driver added later carries the guard by default rather than by its author's
 * memory — the guard used to be re-derived per driver, which is how
 * one of them shipped without it.
 *
 * Returns true iff N is committable by this leader now: the commit
 * index is then at or above N, whether this call advanced it or an
 * earlier one had (a same-index call answers true and tells nobody).
 * False is one of "no majority", "prior term" or "no readable entry at
 * N"; a caller
 * that must tell them apart takes the verdict from the funnel inside
 * rpcLeader.c.  A prior-term refusal on the OK path is not counted:
 * an ack for a prior-term entry is ordinary catch-up traffic.
 *
 * Called automatically on every AppendEntriesReply ok; ALSO callable
 * directly after a membership-shrink so a leader whose majority just
 * dropped can advance commitIndex without waiting for a peer reply
 * (the removed peer may be dead — no reply will ever arrive).
 *
 * WHERE the apply runs is the caller's word.  `apply_inline` false advances the
 * commit index and hands the apply to the thread that owns lastApplied; the
 * only caller that passes false is the sole-voter submit arm, when the
 * embedder's inline-apply predicate says this thread is inside the durable
 * store's write section (see kraftInternals.apply.inline_unsafe).  Rule (b)
 * applies identically here: a sole voter is its own majority, so the term test
 * is the ONLY thing standing between a leader whose currentTerm has moved past
 * the term it stamped on an entry and a commit by count. */
bool commitIfNecessaryEx(kraftState *state, kraftRpcUniqueIndex N,
                         bool apply_inline);

#endif /* RPC_LEADER_H */
