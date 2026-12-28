#include "rpcLeader.h"
#include "kraftLogTxnWake.h"
#include "leadershipTransfer.h"
#include "readIndex.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

/* Compile-time debug toggle for leader-side AppendEntries reply
 * processing.  Flip 0 → 1 locally to trace matchIndex / commitIndex
 * advancement on every reply received from a follower.  Saved from
 * `#450` deep-dive (the demo-decoder pre-advance bug surfaced as
 * "every reply prevIdx=0" via this trace).  Per-file convention
 * matches `feedback_no_scattered_debug_in_deps.md`. */
#ifndef KRAFT_LEADER_DEBUG
#define KRAFT_LEADER_DEBUG 0
#endif
#if KRAFT_LEADER_DEBUG
#define LEADER_LOG(fmt, ...)                                                   \
    fprintf(stderr, "[kraft-leader] " fmt "\n", ##__VA_ARGS__)
#else
#define LEADER_LOG(...) ((void)0)
#endif

/* RETIRE the outstanding catch-up batch for one peer
 * (INV-CATCHUP-BOUNDED-REPAIR; the stamp's contract
 * is at `catchupInFlightSinceMs` in kraft.h).  Defined HERE, above the
 * reply arms that call it and far above the drain that stamps it,
 * because the reply arms come first in this file and a forward
 * declaration would be a second place for the contract to live.
 *
 * Called from the arms that ANSWER the batch, each at this leader's term
 * and echoing the batch's own send stamp or a later one (the contract is
 * at `catchupInFlightSinceMs` in kraft.h): an AE-OK, and an
 * IDX_TERM_MISMATCH (the record is walked back on its own gate); from a
 * refusal naming an install floor, whatever it echoes; and from the drive
 * when the peer comes to need an install.  The ship rate stays one per
 * round trip because a DECLINING answer leaves `catchupResumeBeat`
 * standing and a LOST verdict leaves `catchupLostAtMs` (kraft.h).
 * Idempotent; a peer with nothing outstanding pays two stores. */
static void leaderCatchupRetireInFlight_(kraftNode *node) {
    if (!node) {
        return;
    }
    /* AN INSTALL IN THE SLOT IS NOT A BATCH: the replies that retire a
     * batch (an AE-OK naming its region, any IDX_TERM_MISMATCH) are what
     * an installing follower says to the HEARTBEATS it keeps receiving,
     * and they answer nothing about the install.  Only its own answer —
     * INSTALL_OK, a refusal naming a higher floor, the embedder's
     * declined answer to a RESERVED request — or the proof of its loss on
     * the link (leaderInstallLostOnLink_) retires it
     * (leaderInstallRetire_). */
    if (node->consensus.leaderData.installMinCovered != 0) {
        return;
    }
    node->consensus.leaderData.catchupInFlightSinceMs = 0;
    node->consensus.leaderData.catchupInFlightSendStamp = 0;
}

/* THE SHIP'S END: the slot's ship fields zeroed and the embedder told,
 * once, to release the payload it holds for the request (contract at
 * internals.snapshot.ship_end).  A slot holding no ship pays one read. */
static void leaderShipEnd_(kraftState *state, kraftNode *node) {
    const uint64_t request = node->consensus.leaderData.installRequest;
    if (node->consensus.leaderData.shipId == 0) {
        return;
    }
    node->consensus.leaderData.shipId = 0;
    node->consensus.leaderData.shipSize = 0;
    node->consensus.leaderData.shipChunk = 0;
    node->consensus.leaderData.shipSentThrough = 0;
    node->consensus.leaderData.shipAckedThrough = 0;
    node->consensus.leaderData.shipRangeStamp = 0;
    node->consensus.leaderData.shipRangeAsked = false;
    if (state && state->internals.snapshot.ship_end) {
        state->internals.snapshot.ship_end(state, node->nodeId, request);
    }
}

/* THE INSTALL'S RETIREMENT: the slot, its install marker, its ship and the
 * request it held, together — RESERVED, SHIPPING or ARMED alike. */
static void leaderInstallRetire_(kraftState *state, kraftNode *node) {
    leaderShipEnd_(state, node);
    node->consensus.leaderData.installMinCovered = 0;
    node->consensus.leaderData.installArmStamp = 0;
    node->consensus.leaderData.installRequest = 0;
    node->consensus.leaderData.catchupInFlightSinceMs = 0;
}

/* THE INSTALL AWAIT's writers (contract at kraftInstallAwait, kraft.h),
 * all on the state's owner.  A set REPLACES whatever kind stood — the
 * newest answer names what the repair now waits on — and an INDEX set
 * lowers the state's minimum, so the apply edge's one compare never
 * skips it.
 *
 * THE RELEASE NAMES ITS CAUSE: every clear of the await goes through
 * leaderInstallAwaitRelease_, which records the release that ended it
 * (kraftInstallDriveCause) for the take to count; the seed and the
 * INSTALL_OK that lands reset it to FRESH.  The only other writer of the
 * cause is the loss on the link (AFTER_LOSS). */
static void leaderInstallAwaitRelease_(kraftNode *node,
                                       const kraftInstallDriveCause cause) {
    node->consensus.leaderData.installAwait = (kraftInstallAwait){0};
    node->consensus.leaderData.installDriveCause = (uint8_t)cause;
}

/* A single-writer count on the owner: one release store of load + 1. */
static void leaderCountOne_(_Atomic uint64_t *n) {
    atomic_store_explicit(n, atomic_load_explicit(n, memory_order_relaxed) + 1u,
                          memory_order_release);
}

static void leaderInstallAwaitSet_(kraftState *state, kraftNode *node,
                                   const kraftInstallAwaitKind kind,
                                   const uint64_t index) {
    kraftInstallAwait *const aw = &node->consensus.leaderData.installAwait;
    *aw = (kraftInstallAwait){.kind = (uint8_t)kind};
    if (kind == KRAFT_INSTALL_AWAIT_INDEX) {
        aw->index = index;
        if (state->installAwaitIndexMin == 0 ||
            index < state->installAwaitIndexMin) {
            state->installAwaitIndexMin = index;
        }
    } else if (kind == KRAFT_INSTALL_AWAIT_PEER) {
        aw->sinceMs = kraftStateStampMs(state);
        aw->beatMark = state->cadenceBeats;
    }
}

/* THE CEILING THE INSTALL PRODUCER CUTS UNDER, read on the owner that
 * writes both halves: min(commit, materializedIndex).  An INDEX await is
 * released when this reaches its index. */
static uint64_t leaderAppliedThrough_(const kraftState *state) {
    const uint64_t c = (uint64_t)kraftStateCommitIndexRelaxed(state);
    const uint64_t m = (uint64_t)atomic_load_explicit(
        &((kraftState *)state)->materializedIndex, memory_order_relaxed);
    return m < c ? m : c;
}

static void leaderCatchupDriveOne_(kraftState *state, kraftNode *node);

/* A PEER THAT WITHHOLDS APPENDS, by either announcement a frame of its
 * can carry: its apply window full (a held prefix, an install applying,
 * a re-host owed) or its participation PAUSED.  The follower's own
 * withhold arm reads both levels and appends nothing under either, so a
 * batch to such a peer is withheld and answered at its start.  Read by
 * the drive's PAUSED decline, the OK arm's decline-and-flag judgement
 * and the refusal arm's flag raise
 * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES: a batch is owed only
 * for entries never sent to a peer that will take them).  The broadcast
 * reads the two levels itself, one counter each. */
static inline bool leaderPeerWithholdsAppends_(const kraftNode *node) {
    return kraftNodeApplyWindowFullAcquire(node) ||
           kraftNodeParticipationAcquire(node) == KRAFT_PARTICIPATION_PAUSED;
}

/* THE PEER'S REPORTED INSTALL FLOOR, recorded MONOTONE — the one writer
 * of a raise, shared by the two refusal arms that carry a floor (a
 * refusal naming one, rpcLeader.c's floor arm, and a refused install's
 * answer, leaderInstallRefused_).  Only the INSTALL_OK that reaches it
 * lowers it (processInstallOk_). */
static void leaderInstallFloorRecord_(kraftNode *node, const uint64_t floor) {
    if (floor > node->consensus.leaderData.installFloor) {
        node->consensus.leaderData.installFloor = floor;
    }
}

/* DRIVE A PEER WHOSE INSTALL REPAIR JUST LEARNED SOMETHING — an answer, a
 * floor, an apply that passed its await — at once, on the owner, never at
 * the next beat.  The flag is raised first so the drive reads the
 * evidence as every drive does; an entries peer is left to the drives
 * that already ship batches (a reply arm never encodes one inline). */
static void leaderInstallDriveNow_(kraftState *state, kraftNode *node) {
    atomic_store_explicit(&node->consensus.leaderData.catchupPending, true,
                          memory_order_release);
    if (kraftSnapshotNodeNeedsSnapshot(state, node)) {
        leaderCatchupDriveOne_(state, node);
    }
}

kraftLeaderSlotState kraftLeaderSlotStateOf(uint64_t sinceMs,
                                            uint64_t installMinCovered,
                                            uint64_t installRequest,
                                            uint64_t shipId) {
    if (installMinCovered != 0 || installRequest != 0) {
        if (sinceMs != 0) {
            return KRAFT_LEADER_SLOT_ARMED;
        }
        return shipId != 0 ? KRAFT_LEADER_SLOT_SHIPPING
                           : KRAFT_LEADER_SLOT_RESERVED;
    }
    return sinceMs != 0 ? KRAFT_LEADER_SLOT_BATCH : KRAFT_LEADER_SLOT_EMPTY;
}

const char *kraftLeaderSlotStateName(kraftLeaderSlotState slot) {
    switch (slot) {
#define KRAFT_LEADER_SLOT_NAME_(name, str)                                     \
    case KRAFT_LEADER_SLOT_##name:                                             \
        return str;
        KRAFT_LEADER_SLOT_STATES(KRAFT_LEADER_SLOT_NAME_)
#undef KRAFT_LEADER_SLOT_NAME_
    case KRAFT_LEADER_SLOT__COUNT:
        break;
    }
    return "unknown";
}

bool kraftLeaderMismatchWalkOf(uint64_t currentNextIndex,
                               uint64_t replyPreviousIndex,
                               uint64_t *out_next) {
    /* The refused frame's previous index is the record's candidate next
     * index (the follower does not hold it, so the next probe anchors one
     * below it).  Index 1 is the floor: a frame with no previous entry is
     * never refused, and no record walks below the log's first index. */
    const uint64_t candidate = replyPreviousIndex > 0 ? replyPreviousIndex : 1;
    /* THE WALK DESCENDS TO THE POSITION THE REFUSAL NAMES, in one step
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES).  The record rides
     * ahead of the peer by every frame in flight, so the first honest
     * refusal of a pipeline names a position FAR below it; the arm that
     * once read such a refusal as "an older pipelined answer" and
     * ignored it is gone — per queue the answers arrive in send order,
     * every frame sent before a walk is anchored at or above the walked
     * position (its refusal is dropped by the never-up arm below), and a
     * refusal from the old stream of a switch descends conservatively at
     * worst (one batch re-sends entries the peer holds).  A refusal
     * sent BEFORE an outstanding batch is gated by its stamp at the
     * caller, not here. */
    /* At or above the record: nothing to walk, and never a raise. */
    if (candidate >= currentNextIndex) {
        return false;
    }
    *out_next = candidate;
    return true;
}

kraftLeaderCatchupAdmission
kraftLeaderCatchupAdmissionOf(kraftLeaderSlotState slot, bool needsSnapshot) {
    switch (slot) {
    case KRAFT_LEADER_SLOT_RESERVED:
    case KRAFT_LEADER_SLOT_SHIPPING:
    case KRAFT_LEADER_SLOT_ARMED:
        return KRAFT_LEADER_CATCHUP_DECLINE;
    case KRAFT_LEADER_SLOT_BATCH:
        return needsSnapshot ? KRAFT_LEADER_CATCHUP_RETIRE_AND_INSTALL
                             : KRAFT_LEADER_CATCHUP_DECLINE;
    case KRAFT_LEADER_SLOT_EMPTY:
    case KRAFT_LEADER_SLOT__COUNT:
        break;
    }
    return KRAFT_LEADER_CATCHUP_DRIVE;
}

static kraftLeaderSlotState leaderSlotStateOf_(const kraftNode *node) {
    return kraftLeaderSlotStateOf(
        node->consensus.leaderData.catchupInFlightSinceMs,
        node->consensus.leaderData.installMinCovered,
        node->consensus.leaderData.installRequest,
        node->consensus.leaderData.shipId);
}

/* THE ONE TERM EXIT OF THE LEADER'S REPLY ARMS: the AE-OK arm, the
 * IDX_TERM_MISMATCH arm (and the refused-install answer it dispatches) and
 * the INSTALL_OK arm each ask it first, and act only on a reply at this
 * leader's term.  A follower adopts a frame's term before answering it, so
 * a reply below this term answers a frame of an earlier stint — of this
 * node or of another leader — and every record this leader holds was
 * seeded at its promotion, after that frame: the reply moves no record,
 * retires no slot and raises no flag.  Counted on
 * ack_rejected_stale_term_total.  A reply above this term never reaches
 * the arms (the dispatcher's §5.1 adoption steps the node down first); a
 * caller that delivers one straight to kraftRpcProcessLeader is answered
 * the same way, uncounted. */
static bool leaderReplyTermIsCurrent_(const kraftState *state,
                                      const kraftRpc *rpc) {
    const kraftTerm self = kraftNodeTermRelaxed(state->self);
    if (rpc->term == self) {
        return true;
    }
    if (rpc->term < self) {
        kraftNoteAckRejectedStaleTerm();
    }
    LEADER_LOG("IGNORING reply of another term: cmd=%s rpc->term=%" PRIu64
               " self_term=%" PRIu64,
               kraftRpcCmdName((uint64_t)rpc->cmd), (uint64_t)rpc->term,
               (uint64_t)self);
    return false;
}

/* A BATCH'S LOSS IS ANSWERED ON ITS OWN LINK, as an install's is below.
 * Does this reply answer the outstanding batch (contract at
 * `catchupInFlightSinceMs` in kraft.h)?  The slot holds a BATCH and the
 * reply echoes the batch's own send stamp or a later one — a frame minted
 * before the batch, queued ahead of it on the link, retires nothing.
 * Shared by the AE-OK and IDX_TERM_MISMATCH arms, each past the term exit
 * (leaderReplyTermIsCurrent_), so the reply carries this leader's term. */
static bool leaderCatchupReplyAnswersBatch_(const kraftRpc *rpc) {
    return rpc->src &&
           leaderSlotStateOf_(rpc->src) == KRAFT_LEADER_SLOT_BATCH &&
           (uint64_t)rpc->timestamp >=
               rpc->src->consensus.leaderData.catchupInFlightSendStamp;
}

/* AN INSTALL'S LOSS IS ANSWERED ON ITS OWN LINK — the one edge that
 * retires an ARMED install whose answer never came; no clock does.
 *
 * THE PREDICATE.  The slot is ARMED, and this reply — an AE-OK or a
 * heartbeat's IDX_TERM_MISMATCH, never the install's own answer (the
 * callers tell INSTALL_OK and the refusal echoing a covered pair apart
 * before they ask) — is unflagged and echoes a send stamp above
 * `installArmStamp`; it carries this leader's term, because both callers
 * ask past the term exit (leaderReplyTermIsCurrent_).  Then the install's
 * answer will never arrive, whatever lost it, and the slot is retired.
 *
 * WHY, by four orderings, each FIFO:
 *   1. Every surviving chunk precedes the judged frame on the wire.  The
 *      embedder answers each RANGE only after its last chunk's enqueue
 *      returned, the slot is armed by a reply naming the whole payload
 *      held (so after every range's answer), the arm reads the send-stamp
 *      sequence then,
 *      and every AppendEntries minted after it takes a larger stamp
 *      (rpc.c, the sequence's one writer is this owner).  Every frame is
 *      appended at the tail of the one per-peer queue, which keeps its
 *      order across a stream change.
 *   2. The peer processes them in that order: one transport loop reads
 *      the link in byte order and routes each frame by group to one owner,
 *      FIFO, so a chunk and a heartbeat of one group meet one owner.
 *   3. The peer answers the install before any later frame.  An assembled
 *      payload raises APPLYING in the act of its last chunk, and every
 *      frame populated while it stands is FLAGGED (kraftRpcPopulate); a
 *      refused or completed install answers inside its one lowering, an
 *      owner act ordered before every later populate.
 *   4. The answer travels back on the peer's own FIFO queue.
 * So an unflagged answer to a post-arm frame, with the slot still ARMED,
 * leaves only these readings: a chunk was lost, the answer was lost, or
 * the answer arrived and retired nothing (an INSTALL_OK this log absorbed
 * or re-anchored on) — each an install the peer will never answer.
 *
 * WHAT IT EXCLUDES.  A flagged reply: an applying, held or window-full
 * peer, whose install may still be running.  A stale-term reply, another
 * stint's frame, never reaches it (the term exit).  A stamp at or below
 * the arm: a frame minted before the
 * install's last chunk was queued, which may overtake nothing.  A
 * RESERVED slot: its producer may still be enqueuing chunks, and a second
 * request would start a second producer for one peer — so neither this
 * edge nor any clock retires one.  A frame that answers no send carries
 * stamp 0 (the seat's announcement, the install's own answers, the
 * visible-advance OK), so none of them is ever judged here.
 *
 * ACROSS A CANONICAL-STREAM SWITCH it is conservative, never unsafe: a
 * leader-side close leaves the kernel's send buffer draining while the
 * leader writes on a surviving twin, so an old stream's chunk or answer
 * can be read after the successor's.  The retire then costs one re-ask;
 * each assembly is keyed by its id and verified whole before it applies,
 * so nothing partial is ever applied.
 *
 * Retires and counts, and DRIVES NOTHING: the caller drives, once, after
 * whatever else the same reply records (a floor the reply names is
 * recorded before the drive, so the request is never taken below it).
 * Counted on the in-flight counter, printed on its own line. */
static bool leaderInstallLostOnLink_(kraftState *state, const kraftRpc *rpc) {
    kraftNode *const node = rpc->src;
    if (!node || leaderSlotStateOf_(node) != KRAFT_LEADER_SLOT_ARMED ||
        (rpc->flags & KRAFT_RPC_FLAG_APPLY_WINDOW_FULL) != 0) {
        return false;
    }
    const uint64_t armStamp = node->consensus.leaderData.installArmStamp;
    const uint64_t echoed = (uint64_t)rpc->timestamp;
    if (echoed <= armStamp) {
        return false;
    }
    leaderInstallRetire_(state, node);
    kraftNoteCatchupInFlightBudgetExpired();
    leaderCountOne_(&node->consensus.leaderData.installLostTotal);
    node->consensus.leaderData.installDriveCause =
        (uint8_t)KRAFT_INSTALL_DRIVE_AFTER_LOSS;
    kraftLogLine("[KRAFT-CATCHUP] install lost on its link group=%" PRIu64
                 " peer=%" PRIu64 " arm_stamp=%" PRIu64 " echoed=%" PRIu64
                 " — a later frame was answered first; re-asked if the "
                 "peer still needs an install\n",
                 (uint64_t)(uintptr_t)state->userData, (uint64_t)node->nodeId,
                 armStamp, echoed);
    return true;
}

/* THE SHIP'S WINDOW, in bytes: at most this much of a payload is enqueued
 * past what the peer acknowledged.  One catch-up batch's worth — the share
 * of the per-peer queue one group's repair may hold — in whole chunks, and
 * never less than one chunk. */
static uint64_t leaderShipWindowBytes_(const kraftNode *node) {
    const uint64_t chunk = node->consensus.leaderData.shipChunk;
    const uint64_t chunks = (uint64_t)KRAFT_CATCHUP_MAX_BYTES_PER_BATCH / chunk;
    return (chunks ? chunks : 1) * chunk;
}

/* THE SHIP'S DRIVE: ask the embedder for the next range, ONE RANGE OUT AT
 * A TIME.  Nothing is asked while a range's answer is owed, nor while the
 * peer has not acknowledged everything sent: the next range starts at the
 * acknowledged extent, so the embedder's queue to the peer never holds
 * more than one window of the payload, whatever its size.  A hook that
 * does not take the range leaves nothing asked, and the next drive asks
 * again. */
static void leaderShipDrive_(kraftState *state, kraftNode *node) {
    if (node->consensus.leaderData.shipRangeAsked ||
        node->consensus.leaderData.shipAckedThrough <
            node->consensus.leaderData.shipSentThrough ||
        node->consensus.leaderData.shipAckedThrough >=
            node->consensus.leaderData.shipSize) {
        return;
    }
    bool (*const chunks)(struct kraftState *, kraftNodeId, uint64_t, uint64_t,
                         uint64_t) = state->internals.snapshot.ship_chunks;
    if (!chunks) {
        return;
    }
    const uint64_t from = node->consensus.leaderData.shipAckedThrough;
    const uint64_t size = node->consensus.leaderData.shipSize;
    const uint64_t window = leaderShipWindowBytes_(node);
    const uint64_t to = size - from > window ? from + window : size;
    /* Asked BEFORE the hook, as the reservation is taken before
     * ship_install: the RANGE answer is an owner entry that may be posted
     * the moment the hook hands the range to the embedder's worker. */
    node->consensus.leaderData.shipRangeAsked = true;
    if (!chunks(state, node->nodeId, node->consensus.leaderData.installRequest,
                from, to)) {
        node->consensus.leaderData.shipRangeAsked = false;
    }
}

/* THE SHIP IS WHOLE ON THE PEER: SHIPPING -> ARMED.  The arm stamp is the
 * send-stamp sequence now: every chunk was enqueued before the RANGE
 * answer that recorded it, so every AppendEntries minted from here queues
 * behind the whole payload, and the armed slot's loss predicate
 * (leaderInstallLostOnLink_) holds as it is written. */
static void leaderShipArm_(kraftState *state, kraftNode *node) {
    const uint64_t minCovered = node->consensus.leaderData.installMinCovered;
    const uint64_t nowMs = kraftStateNowMs(state);
    node->consensus.leaderData.installArmStamp = state->readIndex.sendStampSeq;
    node->consensus.leaderData.catchupInFlightFrom = minCovered;
    node->consensus.leaderData.catchupInFlightThrough = minCovered;
    node->consensus.leaderData.catchupInFlightSinceMs = nowMs ? nowMs : 1;
    LEADER_LOG(
        "install request %" PRIu64 " to node %" PRIu64 " covering >= %" PRIu64
        " is whole on the peer (%" PRIu64 " bytes) — the slot is armed",
        node->consensus.leaderData.installRequest, (uint64_t)node->nodeId,
        minCovered, node->consensus.leaderData.shipSize);
}

/* WHAT THE PEER HOLDS OF THE SHIP, from any reply of this term that names
 * the ship's id (its EXTENT replies, and the extent every frame of it
 * states): the acknowledged extent only rises here.  At the payload's size
 * the slot is ARMED; at everything sent, the next range is asked. */
static void leaderShipNoteExtent_(kraftState *state, const kraftRpc *rpc) {
    kraftNode *const node = rpc->src;
    if (!node || leaderSlotStateOf_(node) != KRAFT_LEADER_SLOT_SHIPPING ||
        rpc->installId != node->consensus.leaderData.shipId) {
        return;
    }
    const uint64_t size = node->consensus.leaderData.shipSize;
    const uint64_t held = rpc->installExtent > size ? size : rpc->installExtent;
    if (held > node->consensus.leaderData.shipAckedThrough) {
        node->consensus.leaderData.shipAckedThrough = held;
        /* Bytes a rewind took back and an earlier chunk still delivered. */
        if (node->consensus.leaderData.shipSentThrough < held) {
            node->consensus.leaderData.shipSentThrough = held;
        }
    }
    if (node->consensus.leaderData.shipAckedThrough >= size) {
        leaderShipArm_(state, node);
        return;
    }
    leaderShipDrive_(state, node);
}

/* A SHIP'S LOSS IS ANSWERED ON ITS OWN LINK — the ship's one resend, on
 * proof, never on a clock (contract at leaderData.shipId, kraft.h).
 *
 * Asked by the AE-OK and IDX_TERM_MISMATCH arms, each past the term exit.
 * First the reply's extent is noted, as any reply's is.  Then THE REWIND:
 * the slot is still SHIPPING, no range is asked (a range being enqueued
 * has no stamp yet), and this reply is unflagged and echoes a send stamp
 * above `shipRangeStamp`.  The RANGE answer that wrote that stamp ran
 * after its last chunk's enqueue returned, and every AppendEntries minted
 * after it took a larger stamp, so on the one FIFO link every chunk sent
 * so far precedes the frame this reply answers: the peer processed them
 * all, or never will.  The extent the reply states for this id — 0 when it
 * names another install or none — is therefore everything it will ever
 * hold of what was sent; below `shipSentThrough`, the rest was lost, and
 * sent and acked return to it.  The embedder resends from the same
 * payload: bytes under one ship id never change.
 *
 * A flagged reply judges nothing: a peer applying an install, holding a
 * prefix or owing a re-host may answer for another install's assembly. */
static void leaderShipJudgeReply_(kraftState *state, const kraftRpc *rpc) {
    kraftNode *const node = rpc->src;
    if (!node || leaderSlotStateOf_(node) != KRAFT_LEADER_SLOT_SHIPPING) {
        return;
    }
    leaderShipNoteExtent_(state, rpc);
    if (leaderSlotStateOf_(node) != KRAFT_LEADER_SLOT_SHIPPING ||
        node->consensus.leaderData.shipRangeAsked ||
        (rpc->flags & KRAFT_RPC_FLAG_APPLY_WINDOW_FULL) != 0 ||
        (uint64_t)rpc->timestamp <= node->consensus.leaderData.shipRangeStamp) {
        return;
    }
    const uint64_t sent = node->consensus.leaderData.shipSentThrough;
    const uint64_t held = rpc->installId == node->consensus.leaderData.shipId
                              ? rpc->installExtent
                              : 0;
    if (held >= sent) {
        return;
    }
    node->consensus.leaderData.shipSentThrough = held;
    node->consensus.leaderData.shipAckedThrough = held;
    leaderCountOne_(&node->consensus.leaderData.shipRewindTotal);
    kraftLogLine("[KRAFT-CATCHUP] ship rewound group=%" PRIu64 " peer=%" PRIu64
                 " ship=%" PRIu64 " sent=%" PRIu64 " held=%" PRIu64
                 " range_stamp=%" PRIu64 " echoed=%" PRIu64
                 " — a frame sent after the range was answered and the peer "
                 "holds less than was sent; resent from there\n",
                 (uint64_t)(uintptr_t)state->userData, (uint64_t)node->nodeId,
                 node->consensus.leaderData.shipId, sent, held,
                 node->consensus.leaderData.shipRangeStamp,
                 (uint64_t)rpc->timestamp);
    leaderShipDrive_(state, node);
}

/* THE leader log transaction's terminals, in ONE place.
 *
 * Every close of this connection's transaction — commit or abort —
 * is the edge after which a re-mintable submit refusal's re-submit
 * can land: the refusal classes STALE_MINT / INDEX_OCCUPIED /
 * BEGIN_FOREIGN all mean "another transaction owns the log right
 * now", and all of them clear here.  Routing every terminal through
 * these two wrappers is what keeps the publish from being six copies
 * of one line that a seventh terminal could silently skip.
 *
 * Published AFTER the terminal has completed, so a consumer the
 * observer reaches re-reads a connection that is already free. */
/* IS THIS THREAD INSIDE THE LEADER'S OWN LOG TRANSACTION?
 *
 * A level, raised across exactly the transaction below, so the durable
 * store can NAME the holder of that bracket.  The store's refusals ask
 * "who holds this connection", and it answers only from levels the
 * layers above it keep: the embedder's holder-class probe reads its
 * own drain and the follower's receive loop, and this is the third —
 * the propose thread, which is neither of those.  Without it every
 * leader-side Begin resolves to the store's undecided class and is
 * counted as unnamed, which is a gap in the wiring rather than in the
 * model.
 *
 * A DEPTH rather than a flag: a nested Begin on this connection is
 * refused (one bracket per connection), and a flag cleared by that
 * refusal would blank the level while the OUTER transaction still
 * stands.  The leave is FLOORED because a failed COMMIT is followed by
 * an ABORT of the same transaction, so two terminals can fire for one
 * bracket. */
static __thread uint32_t t_leader_log_txn_depth;

bool kraftLeaderLogAppendOnThisThread(void) {
    return t_leader_log_txn_depth > 0;
}

static inline void leaderLogTxnLeave_(void) {
    if (t_leader_log_txn_depth > 0) {
        t_leader_log_txn_depth--;
    }
}

/* THE leader's log-transaction opener.  The level is raised BEFORE the
 * Begin, never after: the durable store consults its holder-class
 * probe from INSIDE the Begin, so a level raised afterwards would
 * arrive too late to name the very bracket it describes.  A refused
 * Begin lowers it again at once — nothing was opened.  Answers the
 * store's Begin verdict, which its callers name by its class
 * (kraftSubmitRefusalOfBegin): only TRANSACTION_ACTIVE is a foreign
 * bracket. */
[[nodiscard]] static inline kvidxError leaderLogTxnOpen(kraftState *state,
                                                        const bool durable) {
    t_leader_log_txn_depth++;
    const kvidxError begun = durable
                                 ? kvidxBeginTxnDurable(KRAFT_ENTRIES(state))
                                 : kvidxBeginTxn(KRAFT_ENTRIES(state));
    if (begun != KVIDX_OK) {
        leaderLogTxnLeave_();
    } else {
        /* THE MINT'S BRACKET IS A CHAIN BRACKET: its appends'
         * chain digests are staged, published at the commit below and
         * dropped at the abort (a failed batch's torn prefix takes its
         * digests with it). */
        kraftLogChainBracketOpen(state);
    }
    return begun;
}

static inline bool leaderLogTxnCommit(kraftState *state) {
    const bool ok = kvidxCommit(KRAFT_ENTRIES(state));
    kraftLogChainBracketClose(state, ok);
    leaderLogTxnLeave_();
    kraftLogTxnWakePublish();
    return ok;
}

static inline void leaderLogTxnAbort(kraftState *state) {
    kvidxAbort(KRAFT_ENTRIES(state));
    kraftLogChainBracketClose(state, false);
    leaderLogTxnLeave_();
    kraftLogTxnWakePublish();
}

/* THE TAIL'S BELT after an abort or a stale mint: restate currentIndex to
 * the log's durable max, read under logReadLock.  A FAILED read leaves the
 * tail exactly as it stood: a tail is never restated from a read never
 * made, and the next mint's own max read refuses until the store answers.
 * Answers the restated tail, or the standing one. */
static kraftRpcUniqueIndex leaderTailToDurableMax_(kraftState *state) {
    kraftRpcUniqueIndex durableMax = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError read = kraftLogReadMaxIndexLocked(state, &durableMax);
    pthread_mutex_unlock(&state->logReadLock);
    if (read != KVIDX_OK) {
        return kraftNodeCurrentIndexRelaxed(state->self);
    }
    kraftNodeCurrentIndexStore(state->self, durableMax);
    return durableMax;
}

/* THE STANDALONE MINT'S OWN RE-ENTRY GUARD.
 *
 * The STANDALONE write path mints `currentIndex + 1…` and then calls
 * the EMBEDDER's own writer to append the rows.  That writer is the
 * persist drain: it appends to data shards, each append fires the
 * replication hook, and the hook submits.  If that submit routes back to
 * THIS state, it is a mint nested inside a mint on ONE thread: the outer
 * mint has read its tail and is mid-way through writing rows there, so
 * the nested one would mint at the same tail — two writers of one index
 * range, interleaved by the call stack.  It is refused REENTRANT
 * instead (retry-safe: nothing minted, nothing appended).
 *
 * Nothing in the tree reaches it today, but the guard is a side effect
 * of unrelated conditions (which routing mode is active, what the
 * command built), so it is closed BY CONSTRUCTION here rather than
 * re-derived on each edit.  A thread-local stack because one thread may
 * legitimately be inside two different states' callbacks (a per-group
 * submit nested under the singleton's mints on a different state); the
 * refusal is per STATE, never process-wide.
 *
 * Growable, never a fixed cap. */
static __thread const kraftState **t_submit_callback_states;
static __thread size_t t_submit_callback_count;
static __thread size_t t_submit_callback_cap;

/* `__thread` storage carries no destructor: the stack also stands under a
 * pthread key, whose destructor releases it when its thread ends. */
static pthread_key_t g_submit_callback_key;
static pthread_once_t g_submit_callback_once = PTHREAD_ONCE_INIT;

static void submitCallbackThreadExit(void *states) {
    zfree(states);
    t_submit_callback_states = NULL;
    t_submit_callback_count = 0;
    t_submit_callback_cap = 0;
}

static void submitCallbackKeyInit(void) {
    (void)pthread_key_create(&g_submit_callback_key, submitCallbackThreadExit);
}

bool kraftSubmitWouldReenter(const kraftState *state) {
    for (size_t i = 0; i < t_submit_callback_count; i++) {
        if (t_submit_callback_states[i] == state) {
            return true;
        }
    }
    return false;
}

/* Returns false when the marker could not be pushed; the caller then
 * runs the callback WITHOUT the guard rather than refusing a durable
 * write over an allocation, which is the same disposition the store's
 * own registry takes when its entry cannot be built. */
static bool submitCallbackEnter(const kraftState *state) {
    if (t_submit_callback_count == t_submit_callback_cap) {
        const size_t new_cap =
            t_submit_callback_cap ? t_submit_callback_cap * 2 : 4;
        const kraftState **grown =
            zrealloc(t_submit_callback_states, new_cap * sizeof(*grown));
        if (!grown) {
            return false;
        }
        t_submit_callback_states = grown;
        t_submit_callback_cap = new_cap;
        pthread_once(&g_submit_callback_once, submitCallbackKeyInit);
        (void)pthread_setspecific(g_submit_callback_key, grown);
    }
    t_submit_callback_states[t_submit_callback_count++] = state;
    return true;
}

static void submitCallbackLeave(const kraftState *state) {
    for (size_t i = t_submit_callback_count; i > 0; i--) {
        if (t_submit_callback_states[i - 1] == state) {
            memmove(&t_submit_callback_states[i - 1],
                    &t_submit_callback_states[i],
                    (t_submit_callback_count - i) *
                        sizeof(t_submit_callback_states[0]));
            t_submit_callback_count--;
            return;
        }
    }
}

/* May THIS thread not apply now — it is inside the durable store's write
 * section, or its embedder must act on the minted index before any apply
 * of it?  Answered by the embedder, because kraft can see neither; NULL
 * is the fast path and preserves the inline behaviour exactly.  See
 * kraftInternals.apply.inline_unsafe. */
static bool applyInlineUnsafeHere(const kraftState *state) {
    return state->internals.apply.inline_unsafe &&
           state->internals.apply.inline_unsafe(
               state->internals.apply.inline_unsafe_ctx);
}

/* Append 'data' to 'rpc' as new entry */
bool kraftRpcPopulateEntryAppend(kraftState *state, kraftRpc *rpc,
                                 kraftStorageCmd cmd, const void *data,
                                 const size_t len) {
    /* CODEC GATE — FIRST, before any state is touched.  This function is
     * THE index-minting funnel: it re-syncs currentIndex off durable max,
     * stamps the leadership term, and hands the entry to
     * `internals.entry.encode`.  With the codec unwired (runtime tier
     * transition, or a per-group state published before its codec
     * install) that final call dereferences NULL — and the currentIndex
     * re-sync above it has ALREADY run, so a crash here leaves the
     * frontier moved for an entry nothing can encode or broadcast.
     *
     * Only kraftSubmit's RAFT arm screened this; the other four callers
     * (joint-consensus START, JOINT_CONSENSUS_END finalize, the §5.4.2
     * election no-op, the readIndex liveness no-op) reached the encode
     * unscreened.  Refuse at the funnel instead — every caller already
     * handles `false` by deferring and re-driving, and refusal is honest:
     * without a codec nothing can be broadcast, so the entry could never
     * commit anyway.
     *
     * CAPTURED ONCE into a local and called through the local below.
     * Every mint is an act of the state's owner: a submit posted from
     * an embedder thread reaches the owner through its mailbox and is
     * minted there.  The tier transition that nulls these slots is not
     * ordered by this function, so the slot is read once and the gate's
     * answer and the call can never disagree on the pointer.  The
     * encoder itself is pure serialization into `rpc` — it never
     * touches the log that the transition is closing — so finishing
     * this one call against the captured pointer is correct. */
    if (!state) {
        return false;
    }
    bool (*const encodeEntry)(kraftRpc *, kraftRpcUniqueIndex, kraftTerm,
                              kraftStorageCmd, const void *, size_t) =
        state->internals.entry.encode;
    if (!encodeEntry) {
        kraftLogLine("[KRAFT-INTEGRITY] entry append REFUSED: entry codec "
                     "unwired (tier transition / pre-install window) — no "
                     "index minted, nothing appended, caller re-drives after "
                     "rewire\n");
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED);
        return false;
    }

    /* TRANSFER WRITE FREEZE (Raft thesis §3.10), judged at the mint.
     * From the instant the transfer gate goes READY until the transfer
     * ends, the log frontier must not move: the gate read
     * targetMatch >= currentIndex and sent TimeoutNow, and one more
     * entry here would make every voter deny the target's vote on log
     * comparison.  Every caller of this function — the RAFT submit,
     * the control-entry funnel (the §5.4.2 no-op, the readIndex no-op,
     * joint-consensus START and END) — passes this judge, so no control
     * entry can lengthen the log under the freeze.  The gate and this
     * check are acts of the same owner, so a mint that passes precedes
     * READY and is inside the gate's snapshot.
     *
     * kraftSubmit keeps its own copy ahead of this one: the embedder
     * admission between that door and this mint has a side effect (its
     * control floor raise), which must not run for a submit the freeze
     * refuses.  Placed after the codec gate and before the frontier
     * read: nothing minted, nothing moved.  TRANSFER_BLOCKED is a
     * routing class, never re-minted; the refused entry is re-driven by
     * its caller once the freeze ends. */
    if (kraftTransferIsBlocking(state)) {
        kraftNoteSubmitRefusedTransferBlocked();
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED);
        return false;
    }

    /* CRITICAL FIX: Base index on storage's actual max, not cached
     * currentIndex. Previously, currentIndex was incremented blindly, which
     * caused gaps when operations failed to persist entries to storage. This
     * manifested as:
     * - Entry 2 in storage, but currentIndex=7
     * - New entries have prevIdx=0 (wrong!) because kvidxReadPrev can't find
     *   the expected previous entry (e.g., looking for entry 6 when only 2
     * exists)
     * - Followers reject these entries, but leader's currentIndex keeps growing
     * - Eventually causes non-monotonic terms in logs and Leader Completeness
     *   violations
     *
     * By fetching max from storage, we ensure the new entry index is always
     * contiguous with existing entries. If previous operations failed to
     * persist, we simply retry at the correct index. */
    kraftRpcUniqueIndex maxIndex = 0;
    /* logReadLock (a leaf; the caller is the state's owner):
     * scalar-only shared-statement read.  A FAILED read mints nothing: the
     * next index is unknown, and a mint from a read never made could
     * reuse a committed index.  The refusal is named by the read's class
     * and the caller's own re-driver retries it. */
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kraftLogReadMaxIndexLocked(state, &maxIndex);
    pthread_mutex_unlock(&state->logReadLock);
    if (maxRead != KVIDX_OK) {
        kraftSubmitRefusalNote(kraftSubmitRefusalOfBegin(maxRead));
        return false;
    }

    kraftRpcUniqueIndex index = maxIndex + 1;

    /* Update currentIndex to match storage reality */
    if (kraftNodeCurrentIndexRelaxed(state->self) != index) {
        D("SYNC: currentIndex was %" PRIu64 " but storage max is %" PRIu64
          " - setting to %" PRIu64,
          kraftNodeCurrentIndexRelaxed(state->self), maxIndex, index);
    }
    /* NOT published here: the tail is restated after the COMMIT that makes
     * the row durable (INV-LOG-TAIL-DURABLE, kraft.h `currentIndex`).  The
     * mint is storage-based, so it needs no published level to chain. */

    D("INCREMENTED CURRENT INDEX TO: %" PRIu64 " (storage max was %" PRIu64 ")",
      kraftNodeCurrentIndexRelaxed(state->self), maxIndex);

    /* Stamp the leadership term, not the live term (one-writer-per-term;
     * see the leaderTerm field docblock) — a deposed leader appends its
     * old term, never forks the current term.  leaderTerm==0 (role forced
     * outside the election path) falls back to the live term. */
    kraftTerm term = state->self->consensus.leaderTerm
                         ? state->self->consensus.leaderTerm
                         : kraftNodeTermRelaxed(state->self);

    const bool encoded = encodeEntry(rpc, index, term, cmd, data, len);
    if (encoded && kraftStorageCmdIsConfiguration((uint64_t)cmd)) {
        rpc->carriesConfiguration = true;
    }
    if (!encoded) {
        /* A silent false here read as KRAFT_SUBMIT_REFUSAL_NONE at the
         * control funnel — non-remintable, uncounted.  Every refusal
         * names a class — its OWN class, so a codec fault is never
         * folded into the storage fault's reading. */
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_ENCODE_FAILED);
    }
    return encoded;
}

/* PRE-MINTED CONTROL APPEND — mint + append + broadcast, ONE attempt.
 *
 * kraft's four internal control appends (the §5.4.2 election no-op, the
 * readIndex liveness no-op, joint-consensus START and END) all mint an
 * index in kraftRpcPopulateEntryAppend — which reads the log's max
 * (kraftLogReadMaxIndexLocked) OUTSIDE any transaction — and only then hand
 * it to kraftRpcLeaderSendRpc, which opens its transaction and
 * RE-VALIDATES the mint against durable max as seen from inside it.  A
 * refusal there is decided by the log's state at this attempt:
 * BEGIN_FOREIGN when another transaction holds the log connection,
 * STORE_BUSY, STORE_FAILED or STORE_CLOSED when the store refused the
 * Begin, the insert or a read by its own class, STALE_MINT or
 * INDEX_OCCUPIED when a write this act does not order took the index.
 * Nothing is minted (the tail stays at durable max), and the class is
 * noted on this thread (kraftSubmitRefusalLastOnThread).
 *
 * NO THREAD WAITS HERE.  The caller is the state's owner, the thread
 * that ticks every other group it owns, so waiting for another thread's
 * terminal would hold every one of those groups for as long as that
 * bracket stands.  A refused entry is re-driven by its owner's next act
 * instead, and that act mints at the then-current tail: the own-term
 * no-op by the leader's next heartbeat act (kraftRpcLeaderOwnTermNoopDrive),
 * END by the next commit advance or the embedder's tick, START by its
 * caller.
 *
 * A refusal nobody re-drives is a correctness loss for the §5.4.2
 * no-op, not a hiccup: the leader then holds NO entry at its own term,
 * so it can commit nothing from prior terms, its F(term) latch never
 * sets, its heartbeats carry no agreement anchor, and every readIndex on
 * the group refuses for the whole leadership stint.  That is why the
 * heartbeat act re-drives it for as long as the latch is unset.
 *
 * Caller contract: an act of the state's owner — the whole
 * mint/append/broadcast flow is one owner act.  Returns false on any
 * refusal, with its class noted. */
bool kraftRpcLeaderAppendControlEntry(kraftState *state, kraftStorageCmd cmd,
                                      const void *data, const size_t len) {
    if (!state) {
        return false;
    }

    kraftRpc entry = {0};
    kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_NONE);
    bool ok = false;
    if (kraftRpcPopulateEntryAppend(state, &entry, cmd, data, len)) {
        ok = kraftRpcLeaderSendRpc(state, &entry);
    }
    /* Caller-owned entry buffer, same ownership contract as
     * kraftSubmit's RAFT block. */
    if (entry.entry && state->internals.entry.release) {
        state->internals.entry.release(&entry);
    }
    return ok;
}

/* THE OWN-TERM NO-OP RE-DRIVE — contract in rpcLeader.h. */
kraftOwnTermNoopRedrive kraftRpcLeaderRedriveOwnTermNoop(kraftState *state,
                                                         kraftTerm ownTerm,
                                                         kraftTerm tailTerm) {
    if (!state || tailTerm >= ownTerm ||
        state->transfer.state != KRAFT_TRANSFER_NONE) {
        return KRAFT_OWN_TERM_NOOP_NOT_OWED;
    }
    return kraftRpcLeaderAppendControlEntry(
               state, KRAFT_STORAGE_CMD_NOOP_ON_ELECTION, NULL, 0)
               ? KRAFT_OWN_TERM_NOOP_APPENDED
               : KRAFT_OWN_TERM_NOOP_REFUSED;
}

/* THE OWN-TERM NO-OP DRIVE — contract in rpcLeader.h. */
void kraftRpcLeaderOwnTermNoopDrive(kraftState *state) {
    if (!state || !state->self ||
        state->mode.runningAs != KRAFT_RUN_MODE_RAFT ||
        !IS_LEADER(state->self)) {
        return;
    }
    const kraftTerm ownTerm = state->self->consensus.leaderTerm
                                  ? state->self->consensus.leaderTerm
                                  : kraftNodeTermRelaxed(state->self);
    kraftRpcUniqueIndex tailIndex = 0;
    kraftTerm tailTerm = 0;
    if (kraftStateReadLastLogEntry(state, &tailIndex, &tailTerm) != KVIDX_OK) {
        /* The tail's term is unread, so whether the no-op is owed is not
         * known: this act skips, and the next heartbeat act re-drives. */
        return;
    }
    /* The drive's outcome is the next beat's to read: an appended no-op is
     * seen by the F(term) latch, a refused one is re-driven by this level
     * drive at the next heartbeat act. */
    (void)kraftRpcLeaderRedriveOwnTermNoop(state, ownTerm, tailTerm);
}

/* ====================================================================
 * NON-SPEC: Persist as appropriate depending on 'runningAs'
 * ==================================================================== */
bool kraftRpcLeaderPersistCustom(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone) {
    return kraftRpcLeaderPersistCustomV2(
        state, customSource, sourceLength, sourceGetEntry, sourceFreeEntry,
        sourceWriteEntriesStandalone, NULL, NULL);
}

bool kraftRpcLeaderPersistCustomV2(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone,
    kraftRpcUniqueIndex *out_first_index, kraftRpcUniqueIndex *out_last_index) {
    return kraftRpcLeaderPersistCustomV2Ex(
        state, customSource, sourceLength, sourceGetEntry, sourceFreeEntry,
        sourceWriteEntriesStandalone, out_first_index, out_last_index,
        /*out_term=*/NULL, /*expected_term=*/0, /*out_why=*/NULL,
        /*out_origin=*/NULL);
}

/* A refusal's file, written when the caller asked for it. */
static void persistOriginSet_(kraftRefusalOrigin *out_origin,
                              const kraftRefusedFile file,
                              const uint64_t dataIndex) {
    if (out_origin) {
        *out_origin =
            (kraftRefusalOrigin){.file = file, .dataIndex = dataIndex};
    }
}

bool kraftRpcLeaderPersistCustomV2Ex(
    kraftState *restrict state, void *restrict customSource,
    const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry),
    kraftStandaloneWriter *sourceWriteEntriesStandalone,
    kraftRpcUniqueIndex *out_first_index, kraftRpcUniqueIndex *out_last_index,
    kraftTerm *out_term, kraftTerm expected_term, kraftSubmitRefusal *out_why,
    kraftRefusalOrigin *out_origin) {
    if (out_why) {
        *out_why = KRAFT_SUBMIT_REFUSAL_OTHER;
    }
    persistOriginSet_(out_origin, KRAFT_REFUSED_FILE_NONE, 0);
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): a leader mint is the
     * owner's append; counted, never refused. */
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcLeaderPersistCustomV2Ex");
    /* Depending on our operating mode, we need two different behaviors:
     *  - RAFT MODE
     *      - We must generate a linearization of custom entry for event log
     *  - STANDALONE MODE
     *      - We can just send the entry down to the custom handler DIRECTLY
     */

    if (state->mode.runningAs == KRAFT_RUN_MODE_RAFT) {
        /* RAFT mode: append the entries to the leader's local
         * log and broadcast AppendEntries RPCs to followers.
         * Followers commit on quorum-ack and run their own
         * apply callback.  The leader's apply callback fires
         * for newly-committed entries via kraft's apply loop
         * (eventual; embedder observes the entry materialize
         * into its state DB once commitIndex advances).
         *
         * Embedders that need persist-before-reply semantics
         * use the out-param index range AND the optional
         * `internals.data.notify_applied` hook to gate their
         * reply path on commit.  Kraft itself just guarantees
         * that committed entries WILL fire the apply callback
         * exactly once on every voter.
         *
         * If `sourceGetEntry` is NULL the embedder cannot
         * produce serialized entries — typically because the
         * caller is in a pre-election / non-leader fallback
         * shape that wants the embedder's local writer to run
         * without broadcasting.  Fall through to the local
         * write path when `sourceWriteEntriesStandalone` is
         * provided, otherwise refuse the submission cleanly. */
        if (sourceGetEntry) {
            kraftSubmitRefusal raftWhy = KRAFT_SUBMIT_REFUSAL_NONE;
            const bool sent = kraftRpcLeaderSendRpcCustomV2Ex(
                state, customSource, sourceLength, sourceGetEntry,
                sourceFreeEntry, out_first_index, out_last_index, out_term,
                expected_term, &raftWhy);
            if (out_why) {
                *out_why = raftWhy;
            }
            /* The RAFT arm's store refusals are its own log act's. */
            if (!sent && (raftWhy == KRAFT_SUBMIT_REFUSAL_STORE_BUSY ||
                          raftWhy == KRAFT_SUBMIT_REFUSAL_STORE_FAILED ||
                          raftWhy == KRAFT_SUBMIT_REFUSAL_STORE_CLOSED ||
                          raftWhy == KRAFT_SUBMIT_REFUSAL_BEGIN_FOREIGN)) {
                persistOriginSet_(out_origin, KRAFT_REFUSED_FILE_LOG, 0);
            }
            return sent;
        }
        if (!sourceWriteEntriesStandalone) {
            return false;
        }
        /* TRANSFER WRITE FREEZE: this fall-through mints leader indexes
         * through the embedder's writer, so it is judged by the same
         * predicate as the mint funnel (kraftRpcPopulateEntryAppend) and
         * the custom submit (kraftRpcLeaderSendRpcCustomV2Ex): under a
         * standing transfer no minter on a RAFT leader moves the log
         * frontier. */
        if (kraftTransferIsBlocking(state)) {
            kraftNoteSubmitRefusedTransferBlocked();
            kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED);
            if (out_why) {
                *out_why = KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED;
            }
            return false;
        }
        /* fall through to the local-write path below */
    }

    /* else, is standalone (yes, INVALID also exists, but we don't care here) */

    /* THE ARM MINTS ONLY THROUGH THE EMBEDDER'S WRITER: a call that names
     * none is refused here, before the arm reads, guards or mints
     * anything, as the RAFT fall-through above refuses it. */
    if (!sourceWriteEntriesStandalone) {
        return false;
    }

    /* The currentIndex read-modify-write + local write below is an act of
     * the standalone state's registered owner (the embedder's stage; the
     * entry check above counts any other thread), so no other mint can
     * interleave it.
     *
     * THE WRITER OWNS THE LOG BRACKET FOR ITS OWN ROWS.  This arm opens
     * no transaction: the embedder's writer is handed the log and mints
     * its rows there, so it takes the log's EXCLUSIVE Begin itself before
     * its first row and ends it itself — the third shape of the one
     * door (rpc.h, kraftLogAppendDurable).  The writer COMMITS ITS ROWS
     * BEFORE IT RETURNS: the embedder's own data first, then the log's,
     * so a log row is never durable ahead of the data it indexes, and the
     * tail restated below names committed rows only.  A writer whose
     * Begin is refused commits nothing after it and REPORTS it, and the
     * arm refuses the call with that Begin's class and file
     * (INV-A-REFUSED-BEGIN-IS-A-REFUSAL): a refused Begin is never read as
     * a write.  The arm's own refusals are judged before the writer runs,
     * each with its class in `out_why`: the caller's own term fence (a
     * fenced caller names the term its rows may be minted in, and the
     * writer is handed this state's), and a FAILED read of the log's max
     * (STORE_BUSY or STORE_FAILED, the log its file): the tail the writer
     * would mint from is unknown, so the writer is never called and
     * `currentIndex` is never stored from a read never made. */
    if (expected_term != 0 &&
        kraftNodeCurrentTermRelaxed(state->self) != expected_term) {
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TERM_FENCED);
        if (out_why) {
            *out_why = KRAFT_SUBMIT_REFUSAL_TERM_FENCED;
        }
        return false;
    }

    /* CRITICAL FIX: Sync currentIndex with storage before use.
     * Same fix as other increment locations - prevents index gaps. */
    kraftRpcUniqueIndex maxIndex = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kraftLogReadMaxIndexLocked(state, &maxIndex);
    pthread_mutex_unlock(&state->logReadLock);
    if (maxRead != KVIDX_OK) {
        const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(maxRead);
        kraftSubmitRefusalNote(why);
        if (out_why) {
            *out_why = why;
        }
        persistOriginSet_(out_origin, KRAFT_REFUSED_FILE_LOG, 0);
        return false;
    }
    if (kraftNodeCurrentIndexRelaxed(state->self) != maxIndex) {
        D("SYNC [C]: currentIndex was %" PRIu64 " but storage max is %" PRIu64,
          kraftNodeCurrentIndexRelaxed(state->self), maxIndex);
        kraftNodeCurrentIndexStore(state->self, maxIndex);
    }

    /* In STANDALONE mode, we DO NOT USE THE RAFT RPC LOG. We go DIRECTLY into
     * the custom-provided state DB. */

    const kraftRpcUniqueIndex prevIndex =
        kraftNodeCurrentIndexRelaxed(state->self);
    /* THE TERM THE WRITER'S ROWS CARRY, read ONCE on the owner: the writer,
     * the tail restated below, the commit advance and `out_term` all name
     * this one value. */
    const kraftTerm term = kraftNodeCurrentTermRelaxed(state->self);
    /* MARKED for the whole callback: it is the embedder's persist drain,
     * appending at the tail read above, and everything it appends fires
     * the replication hook.  A hook submit that routes back to THIS state
     * refuses REENTRANT instead of minting at the same tail. */
    const bool guarded = submitCallbackEnter(state);
    kraftWriterRefusal refused = {.begun = KVIDX_OK};
    kraftRpcUniqueIndex newIndex = sourceWriteEntriesStandalone(
        &state->log.kvidx, customSource,
        kraftNodeCurrentIndexRelaxed(state->self), term, &refused);
    if (guarded) {
        submitCallbackLeave(state);
    }

    /* THE WRITER IS A LOG WRITER: it inserted rows
     * [prevIndex + 1, newIndex] the library never saw, and committed them
     * before it returned.  On a RAFT state — this arm is reachable there
     * when the caller has no entry getter — the chain vector folds them
     * now through the fold source's range form, so every later position
     * this state states is the chain of its rows (PD-1).  A STANDALONE
     * state states no position (it has no peer to state one to; its
     * vector is unfolded at its first chain step), so nothing is folded
     * and the writer's hot path pays nothing. */
    if (state->mode.runningAs == KRAFT_RUN_MODE_RAFT && newIndex > prevIndex) {
        kraftLogChainFoldAppended(state, prevIndex + 1, newIndex);
    }

    /* Restate the log tail (currentIndex, currentTerm) */
    kraftStateSetLogTail(state, newIndex, term);

    D("INCREMENTED CURRENT INDEX [C] TO: %" PRIu64 "",
      kraftNodeCurrentIndexRelaxed(state->self));

    /* THE WRITER'S OWN REFUSED BEGIN is the call's refusal: false, the
     * Begin's class, the file the writer names; no range is written. */
    if (refused.begun != KVIDX_OK) {
        const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(refused.begun);
        kraftSubmitRefusalNote(why);
        if (out_why) {
            *out_why = why;
        }
        persistOriginSet_(out_origin, refused.origin.file,
                          refused.origin.dataIndex);
        return false;
    }

    /* A SINGLE VOTER IS ITS OWN QUORUM, AND ITS WRITER IS THE APPLY: on a
     * STANDALONE state the rows [prevIndex + 1, newIndex] are LOCAL_INDEX
     * rows whose data the writer committed before them, so they are
     * committed and applied here, after the tail above names them (commit
     * never stands past the tail) and after the refusal test (a refused
     * call advances nothing; rows a writer committed before a refused
     * Begin are walked by the next call's advance).  The range form pairs
     * with the RAFT arm's fold above. */
    if (state->mode.runningAs == KRAFT_RUN_MODE_STANDALONE &&
        newIndex > prevIndex) {
        kraftStandaloneCommitWriterRange(state, prevIndex + 1, newIndex, term);
    }

    /* Publish the post-write index range.  In STANDALONE mode
     * the writer's own returned `newIndex` is the last assigned
     * index; first is `prevIndex + 1` if the writer touched at
     * least one row, or 0 otherwise (zero-row writer is a no-op
     * — both out-params left as 0). */
    if (newIndex > prevIndex) {
        if (out_first_index) {
            *out_first_index = prevIndex + 1;
        }
        if (out_last_index) {
            *out_last_index = newIndex;
        }
    } else {
        if (out_first_index) {
            *out_first_index = 0;
        }
        if (out_last_index) {
            *out_last_index = 0;
        }
    }
    /* The term the writer was handed: the one value read above. */
    if (out_term) {
        *out_term = term;
    }
    if (out_why) {
        *out_why = KRAFT_SUBMIT_REFUSAL_NONE;
    }

    return true;
}

/* ====================================================================
 * NON-SPEC: Extract values from 'customSource' then run AppendEntries RPC
 * ==================================================================== */
bool kraftRpcLeaderSendRpcCustomV2(
    kraftState *state, void *customSource, const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry), kraftRpcUniqueIndex *out_first_index,
    kraftRpcUniqueIndex *out_last_index, kraftTerm *out_term) {
    return kraftRpcLeaderSendRpcCustomV2Ex(
        state, customSource, sourceLength, sourceGetEntry, sourceFreeEntry,
        out_first_index, out_last_index, out_term, /*expected_term=*/0,
        /*out_why=*/NULL);
}

bool kraftRpcLeaderSendRpcCustomV2Ex(
    kraftState *state, void *customSource, const size_t sourceLength,
    bool (*sourceGetEntry)(void *customSource, size_t i, void **data,
                           size_t *len),
    void (*sourceFreeEntry)(void *entry), kraftRpcUniqueIndex *out_first_index,
    kraftRpcUniqueIndex *out_last_index, kraftTerm *out_term,
    kraftTerm expected_term, kraftSubmitRefusal *out_why) {
    (void)sourceFreeEntry; /* reserved for future per-entry cleanup */
    /* THE REFUSAL CLASS, reported to a caller that asked for it.  OTHER
     * until an arm names its own class, so a return this function adds
     * later without naming one can never read as a success. */
#define SEND_V2_WHY(w_)                                                        \
    do {                                                                       \
        if (out_why) {                                                         \
            *out_why = (w_);                                                   \
        }                                                                      \
    } while (0)
    SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_OTHER);
    /* CODEC GATE — before the lock, before any index is minted.  This is
     * the SECOND submit funnel (kraftSubmit's twin) and the hot one: it
     * carries every embedder data write.  Its encode call
     * (`internals.entry.encodeBulk`) sits BELOW the local append loop and
     * BELOW the kvidxCommit that makes those rows durable — so with the
     * codec unwired this path DURABLY COMMITS a batch at
     * (leaderTerm, idx..) and then dies on the NULL encodeBulk before
     * `kraftRpcSendBroadcast` ever runs.  Those rows are exactly the
     * phantom log entries kraftSubmit's refusal was added to prevent,
     * except made durable: on restart they raise the restated tail for the
     * §5.4.1 election comparison, so this node can win a later election
     * carrying entries the cluster never agreed to and force-deliver
     * them over the true leader's DIFFERENT entries at the same
     * (term, index).  Refuse retryably instead — nothing minted,
     * nothing appended, nothing broadcast.
     *
     * CAPTURED ONCE: a whole kvidx transaction (append loop + commit)
     * runs between the gate and the encode, so the slot is read once and
     * called through the captured pointer; the encoder only serializes
     * into `rpc` and never touches the log. */
    if (!state) {
        return false;
    }
    bool (*const encodeEntriesBulk)(kraftRpc *, kraftTerm, kraftStorageCmd,
                                    const size_t, const kraftRpcUniqueIndex[],
                                    const void *[], const size_t[]) =
        state->internals.entry.encodeBulk;
    if (!encodeEntriesBulk) {
        kraftLogLine("[KRAFT-INTEGRITY] custom submit REFUSED: entry codec "
                     "unwired (tier transition / pre-install window) — no "
                     "index minted, nothing appended, caller retries after "
                     "rewire\n");
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED);
        SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_CODEC_UNWIRED);
        return false;
    }
    /* THE MINT'S EXCLUSION: index assignment + the kvidx append
     * transaction + the broadcast are one act of the state's owner
     * (kraft.h, `ownerId`), so no other mint can interleave them.
     *
     * ONE WRITER PER TERM.  If our term has advanced (or we were demoted)
     * since the caller decided to submit here, appending now would stamp
     * the NEW term at our local next index and fork the log at the same
     * (term,index) as the true leader's entry — a permanent State Machine
     * Safety violation.  Refuse retryably; the caller forwards to the
     * real leader.
     *
     * Counted rather than silent: a refusal here and a healthy submit
     * are indistinguishable to the caller (both are just `false`), so
     * without the tally the fence firing constantly and the fence never
     * firing read exactly alike. */
    const kraftTerm lterm = state->self->consensus.leaderTerm;
    if (!IS_LEADER(state->self) ||
        (lterm != 0 && kraftNodeTermRelaxed(state->self) != lterm)) {
        kraftNoteSubmitRefusedTermAdvanced();
        SEND_V2_WHY(IS_LEADER(state->self) ? KRAFT_SUBMIT_REFUSAL_TERM_ADVANCED
                                           : KRAFT_SUBMIT_REFUSAL_NOT_LEADER);
        return false;
    }
    /* TRANSFER WRITE FREEZE (Raft thesis §3.10): an in-flight leadership
     * transfer freezes the log frontier so the catch-up gate's
     * targetMatch >= currentIndex snapshot stays true through the
     * target's election.  Without this, writes landing between the
     * gate's snapshot and the target's RequestVote lengthen our log
     * past the target's and we DENY its vote on log comparison — the
     * target sticks as candidate and every re-driven transfer repeats
     * the race (the resharded-group election storm).  This minter has
     * its own frontier logic and never passes the mint funnel, so it
     * carries its own copy of the rule whose other home is
     * kraftRpcPopulateEntryAppend; both are judged in the owner's act,
     * the same act the transfer gate runs in.  Refusal is retryable,
     * bounded by the per-transfer timeout. */
    if (kraftTransferIsBlocking(state)) {
        kraftNoteSubmitRefusedTransferBlocked();
        SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED);
        return false;
    }
    /* leaderTerm==0 only for a role forced outside the election path (test
     * harness); fall back to the live term so behavior is unchanged there. */
    const kraftTerm term =
        (lterm != 0) ? lterm : kraftNodeTermRelaxed(state->self);
    /* THE CALLER'S TERM FENCE, beside the one-writer-per-term re-test and
     * in the same act: `term` is what every entry of the range is stamped
     * with, so a caller that named another term mints nothing.  Refused
     * before the log transaction's Begin — retry-safe in the strongest
     * sense. */
    if (expected_term != 0 && term != expected_term) {
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TERM_FENCED);
        SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_TERM_FENCED);
        return false;
    }
    /* THE EMBEDDER'S ADMISSION (kraft.h, internals.submit), once per source
     * entry, the last test before the log transaction's Begin and in the
     * same owner act as the mint: no other append can land between an
     * answer and the index it admits.  One refusal refuses the whole
     * range — nothing minted, nothing appended — and the forwarded
     * proposal's receive answers it not-appended (first = last = 0).  A
     * state with no hook pays one NULL test. */
    if (state->internals.submit.admit) {
        for (size_t i = 0; i < sourceLength; i++) {
            void *d = NULL;
            size_t l = 0;
            if (!sourceGetEntry(customSource, i, &d, &l) ||
                !state->internals.submit.admit(state, (const uint8_t *)d, l)) {
                kraftRpcLeaderOwnTermNoopDrive(state);
                kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_ADMISSION);
                SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_ADMISSION);
                return false;
            }
        }
    }

    kraftRpc rpc_ = {0};
    kraftRpc *rpc = &rpc_;

    /* Incoming zvm has:
     *  - user command, user data (key->value or key->{field,value}.
     *  - We need to generate: entryIndex per command */

    /* MUST iterate RPC to:
     *  - pull commands and data/parameters
     *  - append all the data points to the local log. (generating entryIndex
     * for each row)
     *  - convert commands+params into linear encoding for replication
     *
     *  We want to iterate ONCE, which means we need one iterator for the
     *  RPC to: extract indexed data and append data as we come across it. */

    /* TODO: implement entrySize API and make it a param, or just make
     *       it a const argument */

    /* Fixed-size function-scope stack arrays + heap fallback for
     * larger inputs.  Mirrors the canonical MULTIMAP_STACK_THRESHOLD
     * pattern in deps/datakit/src/multimap.c.  No VLAs (even at
     * function scope) — VLA codegen is harder to audit and bypasses
     * ASAN stack-poisoning, and the previous ternary-VLA form here
     * was the same shape that hid `entryCoderEncodeBulk`'s dangling-
     * pointer bug for far too long. */
#define KRAFT_LEADER_BULK_STACK_THRESHOLD 64
    kraftRpcUniqueIndex idx_stack[KRAFT_LEADER_BULK_STACK_THRESHOLD];
    void *data_stack[KRAFT_LEADER_BULK_STACK_THRESHOLD];
    size_t len_stack[KRAFT_LEADER_BULK_STACK_THRESHOLD];

    kraftRpcUniqueIndex *idx_ = idx_stack;
    void **data_ = data_stack;
    size_t *len_ = len_stack;
    bool created = false;

    if (sourceLength > KRAFT_LEADER_BULK_STACK_THRESHOLD) {
        idx_ = zmalloc(sizeof(*idx_) * sourceLength);
        data_ = zmalloc(sizeof(*data_) * sourceLength);
        len_ = zmalloc(sizeof(*len_) * sourceLength);
        if (!idx_ || !data_ || !len_) {
            zfree(idx_);
            zfree(data_);
            zfree(len_);
            SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_ENCODE_FAILED);
            return false;
        }
        created = true;
    }

    /* Open transaction on the local log.  A failed Begin is a REFUSAL,
     * not a degrade: on every real backend Begin fails only when a
     * transaction is ALREADY OPEN on THIS LOG's connection (kvidx
     * sqlite: nested BEGIN; on an embedder's shard-WAL adapter the holder is
     * whoever opened a bracket on that handle — the embedder's own
     * persist drain, or, before one owner per state program-ordered
     * it with this mint, this node's AppendEntries receive path), so the
     * appends would ride a
     * FOREIGN transaction whose owner can abort them AFTER this
     * function reported accepted and broadcast — the silent
     * config-entry-loss corruption (a widowed JOINT_CONSENSUS_END
     * with its START gone from the durable log, permanent divergent
     * membership after restart).  The prior comment's
     * "degrades to per-statement autocommit" was false for exactly
     * that case, and the `txn_open &&` guard on the commit check
     * below made the durability verification unreachable while the
     * submit still returned true.  Durable while a membership round is
     * open: every entry it appends then lies inside the round. */
    const kvidxError begun =
        leaderLogTxnOpen(state, kraftOperatingUnderJointConsensusAny(state));
    if (begun != KVIDX_OK) {
        /* THE BEGIN'S OWN CLASS: only TRANSACTION_ACTIVE is a foreign
         * bracket (remintable on its terminal); a busy file, a closed
         * store or a failure is named as itself, never BEGIN_FOREIGN. */
        const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(begun);
        LEADER_LOG("leader=%" PRIu64 " term=%" PRIu64
                   " log Begin REFUSED (%s, %s) — REFUSING the custom "
                   "submit rather than appending outside its own bracket",
                   (uint64_t)state->self->nodeId,
                   (uint64_t)kraftNodeTermRelaxed(state->self),
                   kraftSubmitRefusalName(why), kvidxErrorString(begun));
        kraftSubmitRefusalNote(why);
        SEND_V2_WHY(why);
        if (created) {
            zfree(idx_);
            zfree(data_);
            zfree(len_);
        }
        return false;
    }

    /* CRITICAL FIX: Sync currentIndex with storage before incrementing.
     * Same fix as kraftRpcPopulateEntryAppend - prevents index gaps.  A
     * FAILED read mints nothing: the bracket aborts and the submit
     * refuses by the read's class. */
    kraftRpcUniqueIndex maxIndex = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError maxRead = kraftLogReadMaxIndexLocked(state, &maxIndex);
    pthread_mutex_unlock(&state->logReadLock);
    if (maxRead != KVIDX_OK) {
        const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(maxRead);
        leaderLogTxnAbort(state);
        kraftSubmitRefusalNote(why);
        SEND_V2_WHY(why);
        if (created) {
            zfree(idx_);
            zfree(data_);
            zfree(len_);
        }
        return false;
    }
    if (kraftNodeCurrentIndexRelaxed(state->self) != maxIndex) {
        D("SYNC [B]: currentIndex was %" PRIu64 " but storage max is %" PRIu64,
          kraftNodeCurrentIndexRelaxed(state->self), maxIndex);
        kraftNodeCurrentIndexStore(state->self, maxIndex);
    }

    for (size_t i = 0; i < sourceLength; i++) {
        void *d;
        size_t l;

        /* TODO: implement entryGet API */
        /* TODO: do we need entryFree? how will this entry be encoded? */
        sourceGetEntry(customSource, i, &d, &l);

        /* MINT on the state's owner, LOCALLY: the first index is one
         * past this thread's own restated tail (relaxed — it wrote it, or
         * synced it from storage above), each later one is its
         * predecessor plus one.  NOTHING IS PUBLISHED HERE: the tail is
         * restated once, after the commit below, so an off-owner acquire
         * never names a row that is not yet durable
         * (INV-LOG-TAIL-DURABLE, kraft.h `currentIndex`).  The owner is
         * the one minter, which is what makes a local counter exact. */
        idx_[i] =
            (i == 0 ? kraftNodeCurrentIndexRelaxed(state->self) : idx_[i - 1]) +
            1;
        data_[i] = d;
        len_[i] = l;

        D("INCREMENTED CURRENT INDEX [B] TO: %" PRIu64
          " (storage max was %" PRIu64 ")",
          kraftNodeCurrentIndexRelaxed(state->self), maxIndex);

        if (i == 0) {
            /* Need to send RPC header with previous fields. */
            /* We could *potentially* use cached values here, but evaluate how
             * saving this value could interact during failover or startup. */
            pthread_mutex_lock(&state->logReadLock);
            const kvidxError prev = kraftLogReadEntryBeforeLocked(
                state, idx_[i], &rpc->previousIndex, &rpc->previousTerm,
                &rpc->previousDigest);
            pthread_mutex_unlock(&state->logReadLock);

            if (prev == KVIDX_ERROR_NOT_FOUND) {
                /* Neither the body nor a CUT bound names an entry before
                 * this one: it is index 1 of a log that was never cut, and
                 * we are starting new logs on all followers.  A cut log
                 * always answers with its bound. */
                rpc->previousIndex = 0;
                rpc->previousTerm = 0;
                rpc->previousDigest = 0;
            } else if (prev != KVIDX_OK) {
                /* The previous entry was not read: a frame without its
                 * previous position cannot go, and nothing is appended
                 * yet, so the bracket aborts and the submit refuses by the
                 * read's class. */
                const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(prev);
                leaderLogTxnAbort(state);
                kraftSubmitRefusalNote(why);
                SEND_V2_WHY(why);
                if (created) {
                    zfree(idx_);
                    zfree(data_);
                    zfree(len_);
                }
                return false;
            }
        }

        // JC if necessary

        /* TODO: we need TWO PATHS HERE:
         *          - PATH A: Full Raft state machine by append to log, sending
         *                    to followers, waiting for quorum, then applying to
         *                    state machine (includes updating on-disk DB).
         *          - PATH B: no Raft log, just update on-disk DB directly. */
        const kvidxError inserted = kraftLogAppendRow(
            state, idx_[i], term, KRAFT_STORAGE_CMD_APPEND_ENTRIES, d, l);
        if (inserted != KVIDX_OK) {
            /* An occupied index (the log store refuses to overwrite one),
             * a busy file or a store failure, each named by its own
             * class (kraftSubmitRefusalOfInsert).  LOUD + graceful: the
             * prior assert here aborted the whole server in test builds
             * before the recovery arm below could run. */
            const kraftSubmitRefusal why = kraftSubmitRefusalOfInsert(inserted);
            kraftLogLine(
                "[KRAFT-INTEGRITY] leader append REFUSED at index %" PRIu64
                " (%s: %s) — submit refuses, nothing broadcast\n",
                (uint64_t)idx_[i], kraftSubmitRefusalName(why),
                kvidxErrorString(inserted));
            kraftSubmitRefusalNote(why);
            SEND_V2_WHY(why);
            /* ABORT, never commit: a failed mid-batch
             * append with a COMMIT here durably persisted the torn
             * PREFIX of a batch the caller was told failed — replay
             * then folds entries the leader never acknowledged.  Same
             * discipline as the commit-failure path below: roll back
             * so the durable log matches the false return — including
             * currentIndex, so the phantom mints from this batch do
             * not stand until the next SYNC [B]. */
            leaderLogTxnAbort(state);
            (void)leaderTailToDurableMax_(state);
            if (created) {
                zfree(idx_);
                zfree(data_);
                zfree(len_);
            }
            return false;
        }
    }

    /* Commit the local log transaction — and REFUSE the submit if the
     * commit did not land.  Broadcasting entries whose local append
     * silently failed forks the log at the same (term, index): the
     * next submit's currentIndex re-sync (SYNC [B] above) re-assigns
     * the same indexes to DIFFERENT entries and re-broadcasts, while
     * followers that stored the first broadcast keep it forever —
     * a same-term same-index conflict passes a log-matching check that
     * compares terms only — the follower's position check (pair and chain
     * digest) can only HOLD it once it is there, never repair it — so the
     * divergence is permanent and every replica's applied state forks.  Proven
     * from WAL forensics: two clusters-worth of entries at one
     * committed index.  On commit failure: ABORT the open transaction,
     * roll currentIndex back to durable storage truth, and return false
     * — the caller refuses retryably, nothing was broadcast. */
    if (!leaderLogTxnCommit(state)) {
        /* A failed COMMIT leaves the transaction OPEN with our
         * just-appended rows still pending on this connection.  Without
         * an explicit abort, the caller's 20ms submit retry re-reads
         * the max on the SAME connection, sees the uncommitted row,
         * and re-appends the identical entry at the NEXT index; a later
         * successful commit then persists BOTH — one logical write
         * committed at two (term,index) coordinates and folded on every
         * replica (a +delta over-count), invisible to the follower's
         * term-only log-matching check.  Abort FIRST so the max read
         * reports true durable truth and the retry re-appends once at the
         * same index. */
        leaderLogTxnAbort(state);
        [[maybe_unused]] const kraftRpcUniqueIndex durableMax =
            leaderTailToDurableMax_(state);
        LEADER_LOG(
            "leader=%" PRIu64 " term=%" PRIu64
            " COMMIT failed: txn aborted, currentIndex rolled to %" PRIu64
            " (submit refuses retryably, nothing broadcast)",
            (uint64_t)state->self->nodeId,
            (uint64_t)kraftNodeTermRelaxed(state->self), (uint64_t)durableMax);
        SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_TXN_COMMIT_FAILED);
        if (created) {
            zfree(idx_);
            zfree(data_);
            zfree(len_);
        }
        return false;
    }

    /* INV-LOG-TAIL-DURABLE: the tail is restated HERE, strictly after
     * leaderLogTxnCommit returned true and still inside the owner's act,
     * so every later acquire of currentIndex names a durable row and the
     * owner's next mint chains from it.  The abort arm above restates
     * nothing, because nothing was published to take back. */
    kraftStateSetLogTail(state, idx_[sourceLength - 1], term);
    /* THE FRAME NAMES ITS LAST INDEX (kraft.h, kraftRpc.lastIndex): the
     * tail just restated, which a sent frame advances the peer's record
     * to. */
    rpc->lastIndex = idx_[sourceLength - 1];

    /* Publish the assigned index range to the embedder BEFORE
     * the broadcast — embedders that arm a commit-await handle
     * use these out-params to bound their wait. */
    if (out_first_index) {
        *out_first_index = idx_[0];
    }
    if (out_last_index) {
        *out_last_index = idx_[sourceLength - 1];
    }
    /* AND THE TERM THOSE INDICES WERE MINTED UNDER, published with them
     * and under the same held lock.  `term` is the value stamped into
     * every entry of this batch a few lines above; read by the caller
     * afterwards it would name the term the append was OBSERVED under,
     * which is a different statement in exactly the leadership-change
     * window the (index, term) pair exists to describe. */
    if (out_term) {
        *out_term = term;
    }

    /* encodeBulk signature is (rpc, term, originalCmd, count, ...) per
     * kraft.h — pass them in that order.  Earlier revisions of this
     * call swapped term and originalCmd, which only worked when the
     * raft term happened to be > 0 (the assertion `originalCmd > 0`
     * inside the encoder only fires when term has not yet been
     * advanced by an election; the kraft test framework's elections
     * always run before the test submits, so the bug stayed hidden
     * until a real-world embedder submitted before its elections
     * stabilized). */
    encodeEntriesBulk(rpc, term, KRAFT_STORAGE_CMD_APPEND_ENTRIES, sourceLength,
                      idx_, (const void **const)data_, len_);

    /* Populate RPC with common request parameters AND tag the
     * command so the broadcast path's assertion in
     * `eventLoopSendNodes` (rpc.c:354 — `rpc->cmd > 0`) is
     * satisfied.  The non-custom AppendEntries send path
     * (`kraftRpcLeaderSendRpc`) does both of these explicitly;
     * this custom path missed them, so any embedder driving
     * persist-custom RAFT-mode hit the assertion at the
     * broadcast-time send.  The kraft test suite (Test 78
     * onward) exercises this path directly. */
    kraftRpcPopulate(state, rpc);
    rpc->cmd = KRAFT_RPC_APPEND_ENTRIES;

    /* "then issues AppendEntries RPCs in parallel to each of the other
     * servers to replicate the entry."
     *
     * THE MINT, THE APPEND AND THE SEND ARE ONE ACT OF THE STATE'S
     * OWNER (kraft.h, `ownerId`): every leader mint is reached on the
     * owner, so the broadcast is made here, in the mint's own program
     * order, with no handoff. */
    kraftRpcSendBroadcast(state, rpc);
    /* THE SENDER FREES WHAT IT MINTED: each send encoded the entries into
     * the embedder's own buffer and kept no pointer into them. */
    if (rpc->entry && state->internals.entry.release) {
        state->internals.entry.release(rpc);
        rpc->entry = NULL;
    }

    /* Single-voter quorum advance: if the leader is the only voter
     * AND we are not in joint consensus (where nodesNew also gates
     * commit), no AppendEntriesOk reply will ever arrive to fire
     * the normal commit-advance path.  The leader's own +1 already
     * satisfies majority of nodesOld, so the entries are committed
     * the moment they hit the local log.  Walk the assigned index
     * range and fire commitIfNecessaryEx so the commit-await waiter
     * wakes synchronously instead of timing out.
     *
     * THE PREDICATE IS EVERY RUN OF THE PHASE'S QUORUM, not NODES_OLD's
     * count (kraftQuorumViewSoleVoter, rpc.c, carries the proof): it
     * fires only when THIS node alone is a majority of every run the
     * held view names.  During the OldNew transition of a singleton
     * growing to multi-node, C_new holds more than one voter, so the
     * both-configurations rule keeps this from firing and the round
     * waits for its acks.  It DOES fire when the phase's single run is
     * this node alone — the C_new-only phase of a round that shrinks
     * the group to one voter, where the departing peer may already be
     * gone — and in the joint window of a round that adds only
     * learners to a sole-voter group (C_old = C_new = {self} as voter
     * prefixes), where no ack that counts can ever arrive. */
    {
        const bool soleVoter = kraftQuorumViewSoleVoter(state);
        if (soleVoter) {
            /* THE SECOND-HANDLE DISCIPLINE.  This advance runs the
             * whole apply chain INLINE on the submitting thread.  When
             * that thread is already inside the durable store's write
             * section — the embedder's replicated write path submits
             * from inside a data shard's writer scope — the apply
             * would open a SECOND handle on the file this thread holds
             * and be refused as a self-deadlock class, failing an
             * append that was already durable.  The same answer comes
             * back when the embedder must act on the minted index before
             * its apply.  Commit either way; let the state's owner (the
             * writer of lastApplied) do the applying. */
            const bool apply_inline = !applyInlineUnsafeHere(state);
            for (size_t i = 0; i < sourceLength; i++) {
                if (!commitIfNecessaryEx(state, idx_[i], apply_inline)) {
                    break;
                }
            }
        }
    }

    if (created) {
        zfree(idx_);
        zfree(data_);
        zfree(len_);
    }

    /* Success: entries appended to local log + AppendEntries
     * broadcast initiated.  Quorum-ack and apply happen
     * asynchronously as followers reply.  Returning true
     * signals "submission accepted by the leader" — NOT
     * "committed", which is a separate (later) milestone
     * the embedder observes via its registered apply
     * callback firing. */
    SEND_V2_WHY(KRAFT_SUBMIT_REFUSAL_NONE);
    return true;
#undef SEND_V2_WHY
}

/* THE `kraft.membership.start_orphan` LEVEL, armed and unexpired?
 * Reports the form through `out_form`.  Same 0-default short-circuit as
 * the catch-up cap: an unarmed leader pays one relaxed load per submit
 * and never reads the clock. */
static bool membershipStartOrphanActive_(const kraftState *state,
                                         uint64_t *out_form) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testMembershipStartOrphanUntilMs, memory_order_relaxed);
    if (until == 0 || kraftStateNowMs(state) >= until) {
        return false;
    }
    if (out_form) {
        *out_form = atomic_load_explicit(
            &state->config.testMembershipStartOrphanForm, memory_order_relaxed);
    }
    return true;
}

bool kraftMembershipStartOrphanSet(kraftState *state, const bool armed,
                                   const uint64_t form, const uint64_t budgetMs,
                                   void (*fired)(kraftState *state)) {
    if (!state) {
        return false;
    }
    if (armed && (budgetMs == 0 ||
                  (form != (uint64_t)KRAFT_MEMBERSHIP_START_ORPHAN_REFUSE &&
                   form != (uint64_t)KRAFT_MEMBERSHIP_START_ORPHAN_ORPHAN))) {
        /* A zero budget reads ARMED and destroys nothing, which is the
         * one state a fixture cannot tell from a hook that never
         * landed; an unnamed form is the same thing by another route. */
        return false;
    }
    /* Form and callback first, deadline second: the reader checks the
     * deadline and then loads the form, so a reader that sees the arm
     * sees the form it intends.  All relaxed — the deadline is the
     * level, and a stale read of it costs one submit, never a torn
     * value.  MANDATORY expiry, same discipline as the catch-up cap. */
    atomic_store_explicit(&state->config.testMembershipStartOrphanForm,
                          armed ? form : 0, memory_order_relaxed);
    atomic_store_explicit(&state->config.testMembershipStartOrphanFired,
                          armed ? fired : NULL, memory_order_relaxed);
    atomic_store_explicit(&state->config.testMembershipStartOrphanUntilMs,
                          armed ? kraftStateNowMs(state) + budgetMs : 0,
                          memory_order_relaxed);
    return true;
}

/* ====================================================================
 * SPEC: AppendEntries RPC
 * "AppendEntries RPCs are initiated by leaders to replicate log entries and
 * to provide a form of heartbeat (Section 5.3)"
 * ==================================================================== */
/* SPEC: Leader portion of AppendEntries RPC */
bool kraftRpcLeaderSendRpc(kraftState *state, kraftRpc *rpc) {
    if (!IS_LEADER(state->self)) {
        /* DEPOSED BETWEEN THE CALLER'S LEADERSHIP TEST AND THE SEND.
         *
         * Every caller re-tests IS_LEADER in its own owner act before
         * minting, and the step between that re-test and this test (the
         * populate) is not proven free of an inline deposition.  So
         * losing leadership after the re-test and before this test is
         * answered as a legal interleaving, not a broken invariant; it
         * was reached in practice under pause/partition churn when
         * step-down ran on a thread the submit did not serialize with.
         *
         * What the caller has already done is SAFE: it encoded the entry
         * into `rpc` and nothing else.  The local log transaction opens
         * below this test, so nothing has been appended, `currentIndex`
         * was not moved (the populate publishes no tail), and nothing
         * has been sent.  The correct outcome is therefore the same one the
         * caller's own re-test produces: a routing-
         * class refusal (never re-minted — kraftSubmitRefusalIsRemintable
         * excludes it) that the embedder re-routes to the live leader.
         * The former assert here turned this interleaving into a crash
         * of the whole node. */
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_NOT_LEADER);
        kraftNoteSubmitRefusedDeposedMidSubmit();
        return false;
    }

    /* Populate RPC with common request parameters */
    kraftRpcPopulate(state, rpc);

    /* Tell RPC we're APPEND_ENTRIES */
    rpc->cmd = KRAFT_RPC_APPEND_ENTRIES;

    /* Replicate to majority of nodes */
    /* SYNCHRONOUS:
     *   - If successfully replicated, commit, apply to state machine, return
     * result.
     *   - If a mjaority of other nodes have more updated data, update our data.
     * (§5.3, §5.4)
     * ASYNC:
     *   - replicate, apply locally, return result.
     * ASYNC ERROR:
     *   - if error detected from previous async replication, return to SYNC
     * flow. */

    /* "In Raft, the leader handles inconsistencies by forcing the followers’
     * logs to duplicate its own. This means that conflicting entries in
     * follower logs will be overwritten with entries from the leader’s log." */

    /* "To bring a follower’s log into consistency with its own, the leader must
     * find the latest log entry where the two logs agree, delete any entries in
     * the follower’s log after that point, and send the follower all of the
     * leader’s entries after that point. All of these actions happen in
     * response to the consistency check performed by AppendEntries RPCs." */

    /* "We recommend that if a client request is blocked by the extra condition
     * on commitment, the leader should create a no-op entry in its log and
     * replicate this across the cluster. We refer the reader to our technical
     * report for a detailed analysis of this issue.
     *
     * (The “extra condition on commitment” refers to the fact that a new leader
     * can only commit entries from a previous term once it has successfully
     * replicated an entry from the current term)." */

    /* "The leader appends the command to its log as a new entry" */
    kraftTerm entryTerm = 0;
    kraftRpcUniqueIndex entryIndex = 0;
    uint8_t *entry = NULL;
    size_t entryLen = 0;
    kraftStorageCmd originalCmd;
    bool first = true;

    /* Track the appended index range so a single-voter cluster can
     * self-commit below (no AppendEntriesOk reply will ever arrive). */
    kraftRpcUniqueIndex appendedFirstIndex = 0;
    kraftRpcUniqueIndex appendedLastIndex = 0;
    kraftTerm appendedTerm = 0;

    /* The `kraft.membership.start_orphan` level's two decisions, taken
     * inside the append loop and acted on after it: REFUSE makes the
     * commit below take its failure arm, ORPHAN has already undone and
     * removed the START and only needs the broadcast suppressed.  Both
     * are false on every flavour with the level unarmed, which is every
     * flavour that carries no test hooks. */
    bool commit_forced_fail = false;
    bool orphaned = false;

    /* If we get called here, we expect to have at least one
     * entry available. If we don't have an entry, it's a logic error. */
    assert(rpc->entry && rpc->remaining);

    /* Reset resume pointer to start of flex for decoding */
    rpc->resume = flexHead(rpc->entry);

    /* Open transaction on the local log.  A failed Begin is a REFUSAL
     * (see the CustomV2 twin's full rationale): the appends would ride
     * a FOREIGN already-open transaction whose owner can abort them
     * after this submit reported accepted — the silent
     * config-entry-loss corruption class.  This twin carries the
     * JOINT_CONSENSUS entries, so the stakes here are membership
     * itself.  Durable while a round is open, or when this frame carries
     * a configuration entry (its populate said so): a store never applies
     * past a configuration entry its leader's log could still lose. */
    const kvidxError begun =
        leaderLogTxnOpen(state, kraftOperatingUnderJointConsensusAny(state) ||
                                    rpc->carriesConfiguration);
    if (begun != KVIDX_OK) {
        /* Restate the tail from the durable max — a BELT only, since the
         * populate step no longer publishes its mint (INV-LOG-TAIL-
         * DURABLE): nothing above durable truth was ever claimed, so the
         * next submit cannot skip an index slot.  The refusal carries
         * the Begin's own class: only TRANSACTION_ACTIVE is a foreign
         * bracket. */
        [[maybe_unused]] const kraftRpcUniqueIndex durableMax =
            leaderTailToDurableMax_(state);
        const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(begun);
        LEADER_LOG("leader=%" PRIu64 " term=%" PRIu64
                   " log Begin REFUSED (%s, %s) — REFUSING the entry "
                   "submit rather than appending outside its own bracket "
                   "(currentIndex at %" PRIu64 ")",
                   (uint64_t)state->self->nodeId,
                   (uint64_t)kraftNodeTermRelaxed(state->self),
                   kraftSubmitRefusalName(why), kvidxErrorString(begun),
                   (uint64_t)durableMax);
        kraftSubmitRefusalNote(why);
        return false;
    }
    while (state->internals.entry.decode(rpc, &entryIndex, &entryTerm,
                                         &originalCmd, &entry, &entryLen)) {
        assert(entryIndex > 0);
        assert(originalCmd > 0);

        /* MINT RE-VALIDATION (inside the transaction).  This twin's
         * indices were minted by kraftRpcPopulateEntryAppend BEFORE
         * kvidxBeginTxn, and kvidxReadMaxKey on the shared connection reads
         * ANOTHER submitter's uncommitted rows — so a mint can land on
         * top of rows whose owner later aborts, leaving a durable HOLE
         * that a retry refills AFTER the applied frontier moved past
         * it (observed: an operator FORGET row committed at an index
         * the embedder's metadata frontier had already stepped over —
         * silent, permanent loss of a membership decision).  The
         * CustomV2 twin already mints inside its own transaction; this
         * check gives the pre-minted path the same atomicity: the
         * first entry must sit exactly on durable-max+1 as seen from
         * INSIDE our transaction, or the whole submit refuses
         * retryably and the caller re-mints against durable truth. */
        if (first) {
            kraftRpcUniqueIndex durableMax = 0;
            pthread_mutex_lock(&state->logReadLock);
            const kvidxError maxRead =
                kraftLogReadMaxIndexLocked(state, &durableMax);
            pthread_mutex_unlock(&state->logReadLock);
            if (maxRead != KVIDX_OK) {
                /* The mint cannot be re-validated against a max never
                 * read: nothing is appended, the bracket aborts, the
                 * tail stands, and the refusal names the read's class. */
                leaderLogTxnAbort(state);
                kraftSubmitRefusalNote(kraftSubmitRefusalOfBegin(maxRead));
                return false;
            }
            if (entryIndex != durableMax + 1) {
                kraftLogLine("[KRAFT-INTEGRITY] stale index mint refused: "
                             "entry pre-minted at %" PRIu64 " but durable "
                             "max inside the append transaction is %" PRIu64
                             " — submit refuses retryably, caller re-mints\n",
                             (uint64_t)entryIndex, (uint64_t)durableMax);
                leaderLogTxnAbort(state);
                kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_STALE_MINT);
                kraftNodeCurrentIndexStore(state->self, durableMax);
                return false;
            }
        }

        /* "When sending an AppendEntries RPC, the leader includes the index
         * and term of the entry in its log that immediately precedes the
         * new entries." */
        if (first) {
            /* If this is the first entry in the RPC (meaning then
             * _lowest_ index in the RPC, then we want to get the previous
             * index/term pair for sending the RPC (AppendEntries contract). */

            /* We could *potentially* use cached values here, but evaluate how
             * that could interact during failover or startup. */
            pthread_mutex_lock(&state->logReadLock);
            const kvidxError prev = kraftLogReadEntryBeforeLocked(
                state, entryIndex, &rpc->previousIndex, &rpc->previousTerm,
                &rpc->previousDigest);
            pthread_mutex_unlock(&state->logReadLock);

            if (prev == KVIDX_ERROR_NOT_FOUND) {
                /* Neither the body nor a CUT bound names an entry before
                 * this one: it is index 1 of a log that was never cut, and
                 * we are starting new logs on all followers.  A cut log
                 * always answers with its bound. */
                rpc->previousIndex = 0;
                rpc->previousTerm = 0;
                rpc->previousDigest = 0;
            } else if (prev != KVIDX_OK) {
                /* The previous entry was not read: nothing is appended
                 * yet, the bracket aborts, the tail stands, and the
                 * refusal names the read's class. */
                leaderLogTxnAbort(state);
                kraftSubmitRefusalNote(kraftSubmitRefusalOfBegin(prev));
                return false;
            }

            first = false;
        }

        const kraftTerm appendTerm = state->self->consensus.leaderTerm
                                         ? state->self->consensus.leaderTerm
                                         : kraftNodeTermRelaxed(state->self);
        const kvidxError inserted =
            /* leaderTerm, not the live term (one-writer-per-term; see the
             * leaderTerm field docblock) — never fork the current term. */
            kraftLogAppendRow(state, entryIndex, appendTerm, originalCmd, entry,
                              entryLen);
        if (inserted != KVIDX_OK) {
            /* An occupied index, a busy file or a store failure, each
             * named by its own class (kraftSubmitRefusalOfInsert).  LOUD
             * + graceful; the prior assert aborted test builds before
             * recovery could run. */
            const kraftSubmitRefusal why = kraftSubmitRefusalOfInsert(inserted);
            kraftLogLine(
                "[KRAFT-INTEGRITY] leader append REFUSED at index %" PRIu64
                " (%s: %s) — submit refuses, nothing broadcast\n",
                (uint64_t)entryIndex, kraftSubmitRefusalName(why),
                kvidxErrorString(inserted));
            kraftSubmitRefusalNote(why);
            /* ABORT, never commit — see the sibling
             * append-failure arm: committing the torn prefix of a
             * failed batch persists entries the leader reported as
             * not-submitted.  The batch's earlier folds go back with
             * their rows.  Roll currentIndex to durable truth like
             * every other refusal arm: leaving the phantom mint
             * standing lets commit math read an index that was never
             * appended until the next mint happens to re-sync. */
            leaderLogTxnAbort(state);
            if (appendedFirstIndex != 0) {
                kraftRpcConfigUndoRollbackFrom(state, appendedFirstIndex);
            }
            (void)leaderTailToDurableMax_(state);
            return false;
        }

        if (appendedFirstIndex == 0) {
            appendedFirstIndex = entryIndex;
        }
        appendedLastIndex = entryIndex;
        appendedTerm = appendTerm;

        /* IfNecessary must fire exactly once per log entry application —
         * same invariant as the data apply callback.  Calling AFTER the
         * append (vs before) means if any future code path re-enters
         * SendRpc with the same already-stored entry the append's dup-
         * index check rejects before we'd re-fire the state-machine
         * mutation hook.
         *
         * appendTerm, not the live term: it is the term the entry was
         * APPENDED under (one-writer-per-term — see the leaderTerm
         * docblock), so it is the term this entry will carry on every
         * follower, and the configuration epoch it stamps here is the
         * pair those followers stamp too.
         *
         * A FOLD WHOSE READ FAILED mutated nothing (it reads before it
         * mutates), so this entry's row may not stand without its fold:
         * the bracket aborts, the batch's earlier folds go back with
         * their rows, and the submit refuses by the read's class. */
        const kvidxError folded = kraftRpcJointConsensusFold(
            state, entryIndex, appendTerm, originalCmd, entry, entryLen);
        if (folded != KVIDX_OK) {
            const kraftSubmitRefusal why = kraftSubmitRefusalOfBegin(folded);
            kraftLogLine("[KRAFT-INTEGRITY] leader configuration fold at "
                         "index %" PRIu64 " could not read the log (%s) — "
                         "the append aborts, submit refuses (%s)\n",
                         (uint64_t)entryIndex, kvidxErrorString(folded),
                         kraftSubmitRefusalName(why));
            leaderLogTxnAbort(state);
            kraftRpcConfigUndoRollbackFrom(state, appendedFirstIndex);
            (void)leaderTailToDurableMax_(state);
            kraftSubmitRefusalNote(why);
            return false;
        }

        /* THE `kraft.membership.start_orphan` LEVEL, read HERE because
         * here is where a START has just had its transition applied and
         * is still inside the open log transaction — the exact position
         * the follower's conflict arm undoes from.  Both forms are
         * decided now and acted on below; the ORPHAN form's two
         * statements run inside this transaction, which is the model
         * rpcFollower's arm sets. */
        uint64_t orphan_form = 0;
        if (originalCmd == KRAFT_STORAGE_CMD_JOINT_CONSENSUS_START &&
            membershipStartOrphanActive_(state, &orphan_form)) {
            void (*const fired)(kraftState *) = atomic_load_explicit(
                &state->config.testMembershipStartOrphanFired,
                memory_order_relaxed);
            if (fired) {
                fired(state);
            }
            if (orphan_form == (uint64_t)KRAFT_MEMBERSHIP_START_ORPHAN_REFUSE) {
                /* The commit below is taken as having FAILED, so the
                 * one append-then-refuse arm a START has runs in full:
                 * the log rolled back, the configuration transition
                 * reverted with it, the refusal class named. */
                commit_forced_fail = true;
            } else {
                /* The round's own undo, then the entry out of this
                 * node's log — and nothing on the wire.  The submit
                 * reports OK, which is what leaves the caller's success
                 * path running against a round that no longer exists. */
                kraftRpcConfigUndoRollbackFrom(state, entryIndex);
                (void)kraftLogTrimFrom(state, entryIndex);
                orphaned = true;
            }
        }
    }

    if (commit_forced_fail) {
        LEADER_LOG("leader=%" PRIu64
                   " kraft.membership.start_orphan REFUSE form in force — "
                   "the local commit is taken as failed",
                   (uint64_t)state->self->nodeId);
    }

    /* Commit the local log transaction — REFUSE (no broadcast) if the
     * commit did not land: broadcasting entries the local log lost
     * lets the next submit's index re-sync assign the same (term,
     * index) to different entries, a permanent same-term fork that
     * the follower log-matching check cannot see (it compares terms
     * only).  Mirrors the CustomV2 twin above — including the ABORT of
     * the open transaction so a submit retry cannot re-append the same
     * entry at the next index (the +delta duplicate-commit path). */
    if (commit_forced_fail || !leaderLogTxnCommit(state)) {
        leaderLogTxnAbort(state);
        /* THE CONFIGURATION FOLLOWS THE LOG BACK.  A
         * JOINT_CONSENSUS_START applied its transition above, at the
         * IfNecessary call that runs per appended entry: C_new is
         * installed, jointConsensusStartIndex names this entry and the
         * undo journal holds the record (rpc.c, the START arm's
         * configUndoRecord).  The abort just removed that entry from
         * the log, and Ongaro section 4.1's second half reverts to the
         * prior configuration when the entry is removed — so the same
         * two statements the follower's conflict arm performs run here.
         * Without the revert the window stays open over an index the
         * log no longer holds, and the only repair for that runs inside
         * a fresh START, which kraftSubmitMembershipChange refuses
         * while the window is open. */
        if (appendedFirstIndex != 0) {
            kraftRpcConfigUndoRollbackFrom(state, appendedFirstIndex);
        }
        [[maybe_unused]] const kraftRpcUniqueIndex durableMax =
            leaderTailToDurableMax_(state);
        LEADER_LOG(
            "leader=%" PRIu64 " term=%" PRIu64
            " COMMIT failed: txn aborted, currentIndex rolled to %" PRIu64
            " (submit refuses retryably, nothing broadcast)",
            (uint64_t)state->self->nodeId,
            (uint64_t)kraftNodeTermRelaxed(state->self), (uint64_t)durableMax);
        /* Named, never silent: the control funnel reads the class, and
         * the class names the durable store. */
        kraftSubmitRefusalNote(KRAFT_SUBMIT_REFUSAL_TXN_COMMIT_FAILED);
        return false;
    }

    if (orphaned) {
        /* The entry this submit appended is gone from the log and its
         * transition is undone, so there is no tail to restate and
         * nothing to broadcast.  currentIndex is rolled to durable
         * truth, exactly as every refusal arm does — and the submit
         * still reports OK, because "appended and replication has
         * begun" is what the caller was told and what this level
         * exists to make a lie. */
        [[maybe_unused]] const kraftRpcUniqueIndex durableMax =
            leaderTailToDurableMax_(state);
        LEADER_LOG("leader=%" PRIu64
                   " kraft.membership.start_orphan ORPHAN form in force — "
                   "the round was appended, undone and removed; nothing "
                   "broadcast (currentIndex rolled to %" PRIu64 ")",
                   (uint64_t)state->self->nodeId, (uint64_t)durableMax);
        return true;
    }

    /* INV-LOG-TAIL-DURABLE: restated after the commit, inside the owner's
     * act, exactly as the CustomV2 twin above. */
    if (appendedLastIndex != 0) {
        kraftStateSetLogTail(state, appendedLastIndex, appendedTerm);
    }

    /* THE FRAME NAMES ITS LAST INDEX (kraft.h, kraftRpc.lastIndex): the
     * tail this mint restated, which is what a sent frame advances the
     * peer's record to. */
    rpc->lastIndex = appendedLastIndex;

    /* "then issues AppendEntries RPCs in parallel to each of the other
     * servers to replicate the entry."  Sent in the mint's own act, on
     * the owner, exactly as the CustomV2 twin above. */
    kraftRpcSendBroadcast(state, rpc);

    /* Single-voter quorum advance: if the leader is the only voter AND
     * we are not in joint consensus (where nodesNew also gates commit),
     * no AppendEntriesOk reply will ever arrive to fire the normal
     * commit-advance path.  The leader's own +1 already satisfies a
     * majority of nodesOld, so the entries commit the moment they hit
     * the local log.  Walk the appended range and fire commitIfNecessaryEx
     * so commitIndex advances synchronously instead of stalling.
     *
     * This mirrors the identical single-voter advance in
     * kraftRpcLeaderSendRpcCustomV2.  Without it, the fresh-election
     * no-op (and any other entry routed through this path) never commits
     * on a singleton group, leaving commitIndex==0 and any commit-
     * readiness gate hanging.  The predicate is EVERY RUN of the phase's
     * quorum, for the reasons spelled out at the sibling site in
     * kraftRpcLeaderSendRpcCustomV2 and proved at kraftQuorumViewSoleVoter
     * (rpc.c): a run holding more than one voter never self-commits; runs
     * that are each this node alone — one run, or the two voter prefixes
     * of a learner-only round on a sole voter — always may. */
    if (appendedLastIndex > 0) {
        const bool soleVoter = kraftQuorumViewSoleVoter(state);
        if (soleVoter) {
            /* Same second-handle discipline as the sibling site. */
            const bool apply_inline = !applyInlineUnsafeHere(state);
            for (kraftRpcUniqueIndex idx = appendedFirstIndex;
                 idx <= appendedLastIndex; idx++) {
                if (!commitIfNecessaryEx(state, idx, apply_inline)) {
                    break;
                }
            }
        }
    }

    return true;
}

void kraftLeaderCatchupCapSet(kraftState *state, bool armed, uint64_t capIndex,
                              uint64_t budgetMs) {
    if (!state) {
        return;
    }
    /* Cap first, deadline second: the reader checks the deadline and
     * then reads the cap, so a reader that sees the arm sees the cap.
     * Both relaxed — the deadline is the level, and a stale read of it
     * costs one batch, never a torn value.  MANDATORY expiry, same
     * discipline as the follower withhold. */
    const bool live = armed && budgetMs != 0;
    atomic_store_explicit(&state->config.testCatchupCapIndex,
                          live ? capIndex : 0, memory_order_relaxed);
    atomic_store_explicit(&state->config.testCatchupCapUntilMs,
                          live ? kraftStateNowMs(state) + budgetMs : 0,
                          memory_order_relaxed);
}

/* The leader-side catch-up cap while armed AND unexpired, else 0 (no
 * cap).  The 0 default short-circuits before the clock call, so an
 * unarmed leader pays one relaxed load per frame.  Contract in
 * rpcLeader.h. */
kraftRpcUniqueIndex kraftLeaderCatchupCapActive(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testCatchupCapUntilMs, memory_order_relaxed);
    if (until == 0 || kraftStateNowMs(state) >= until) {
        return 0;
    }
    return (kraftRpcUniqueIndex)atomic_load_explicit(
        &state->config.testCatchupCapIndex, memory_order_relaxed);
}

void kraftLeaderCatchupCapFire(kraftState *state) {
    void (*const fired)(struct kraftState *) = atomic_load_explicit(
        &state->config.testCatchupCapFired, memory_order_relaxed);
    if (fired) {
        fired(state);
    }
}

kraftCatchupShipVerdict
kraftRpcLeaderCatchupShip(kraftState *state, kraftNode *node,
                          kraftRpcUniqueIndex previousIndex,
                          uint32_t maxBytes) {
    if (!IS_LEADER(state->self)) {
        return KRAFT_CATCHUP_NOTHING_TO_SHIP;
    }

    /* CATCH-UP CAP test hook (config.testCatchupCapIndex): the loop
     * below stops at the cap, and a batch that would START above it
     * sends nothing (the follower's matchIndex stays where its last
     * accepted batch left it).  Read once per batch, after the
     * matchIndex==0 restart below has had its say about where the batch
     * starts.  Inert at the calloc'd default. */
    const kraftRpcUniqueIndex catchupCap = kraftLeaderCatchupCapActive(state);

    /* CODEC GATE.  The per-entry `internals.entry.encode` in the loop
     * below is unguarded; with the codec unwired it dereferences NULL
     * and kills the node from the reply/broadcast path.  Catchup is
     * re-driven by the follower's next MISMATCH/OK reply, so refusing
     * here only defers repair until the codec is rewired — it mints no
     * index and mutates no log state (unlike the submit funnels, so no
     * submit-refusal class is noted: this is not a submit).
     *
     * Captured once and called through the local, same reasoning as
     * the submit funnels: the loop below holds logReadLock and copies
     * entry bytes between this gate and each encode. */
    bool (*const encodeEntry)(kraftRpc *, kraftRpcUniqueIndex, kraftTerm,
                              kraftStorageCmd, const void *, size_t) =
        state->internals.entry.encode;
    if (!encodeEntry) {
        kraftLogLine("[KRAFT-INTEGRITY] catchup REFUSED: entry codec unwired "
                     "(tier transition / pre-install window) — nothing sent, "
                     "the follower's next reply re-drives it\n");
        return KRAFT_CATCHUP_NOTHING_TO_SHIP;
    }

    D("Sending Leader RPC Catchup!");

    kraftRpc rpc = {0};
    rpc.cmd = KRAFT_RPC_APPEND_ENTRIES;

    /* Populate RPC with common request parameters */
    kraftRpcPopulate(state, &rpc);

    bool first = true;
    /* previousIndex is the reported highest index from the follower.
     * Upon bootstraping a new follower, previousIndex == 0, so our
     * nextIndex is our first entry in the log.
     *
     * Empty-follower catchup: if the follower has never acknowledged
     * ANY entry (matchIndex == 0), its log is empty and it can only
     * accept entries with previousIndex == 0.  Sending a catchup
     * starting at `previousIndex+1` with prevEntryIndex derived from
     * the leader's kvidxReadPrev would set prevIdx > 0, which the
     * empty follower rejects.  The leader then sees the rejection
     * reply, but the loop below has already incremented nextIndex
     * past the rejected index — so the stale-check on the reply
     * handler (rpcLeader.c above) ignores it and progress stops.
     * Restart from index 1 in this case so the very first entry
     * sent has prevIdx=0 and the follower accepts immediately.
     * Holds the convergence: once follower acks index K via OK
     * reply, matchIndex advances past 0 and subsequent catchups
     * (if any) can safely use the optimistic previousIndex+1 form.
     *
     * THE LOG'S START IS ITS CUT BOUND + 1, not 1.  Below the bound this
     * log holds nothing to send, so the restart — and any catch-up whose
     * prefix starts below the bound — begins at the bound, anchored on
     * the bound's own (index, term): a follower holding that committed
     * entry (in its body, or as its own CUT bound at or above it) takes
     * the batch; one that does not refuses, its walk-back reaches the
     * bound, and the drive installs it (leaderCatchupDriveOne_) — never
     * a reset to index 1. */
    if (node->consensus.leaderData.matchIndex == 0 && previousIndex > 0) {
        D("CATCHUP: follower matchIndex=0 (empty log), "
          "restarting from the log's start (was previousIndex=%" PRIu64 ")",
          previousIndex);
        previousIndex = 0;
    }
    {
        pthread_mutex_lock(&state->logReadLock);
        const kraftRpcUniqueIndex cutBound =
            state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT
                ? state->snapshot.lastIncludedIndex
                : 0;
        pthread_mutex_unlock(&state->logReadLock);
        if (previousIndex < cutBound) {
            previousIndex = cutBound;
        }
    }
    D("CATCHUP for node %p: Setting nextIndex from %" PRIu64 " to %" PRIu64
      " (previousIndex=%" PRIu64 ")",
      (void *)node, node->consensus.leaderData.nextIndex, previousIndex + 1,
      previousIndex);
    /* The record and the anchor as they stood, restored whole when a read
     * this batch needs FAILS: a batch that was never built moves nothing. */
    const kraftRpcUniqueIndex recordAtEntry =
        node->consensus.leaderData.nextIndex;
    const uint64_t anchorAtEntry =
        node->consensus.leaderData.catchupBuilderFrom;
    bool readFailed = false;
    kvidxError readClass = KVIDX_OK;
    node->consensus.leaderData.nextIndex = previousIndex + 1;
    /* THE BUILDER'S OWN ANCHOR (kraft.h, catchupBuilderFrom): what the
     * slot's stamp reads as From, so a batch that reaches the frontier
     * can leave the record at its last encoded index + 1 (below) without
     * the slot losing the start the batch asserted. */
    node->consensus.leaderData.catchupBuilderFrom = (uint64_t)previousIndex;

    /* Populate 'rpc' with entries until we reach 'maxBytes' or run out
     * of entries.  Local loop variable `iterIndex` tracks which entry
     * to encode next; the record is written ONCE after the loop: a batch
     * that reached the frontier leaves it at the last encoded index + 1
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES, below), a batch
     * that stopped short leaves it at `previousIndex + 1`.  An older
     * scheme advanced `node->nextIndex` per encoded entry and met a
     * feedback bug on retry — the batch's own refusal, naming the start
     * K, read as "stale" against a record at M+1 and was ignored — which
     * the walk's descent-to-the-named-position rule removes: that refusal
     * now walks the record to K (rpc.h, kraftLeaderMismatchWalkOf), and a
     * refusal older than the batch is gated by its stamp. */
    /* ENTRY-COUNT CAP — batch LATENCY, not the quadratic.
     *
     * RE-DERIVED, because the first derivation was tautological and did
     * not bind.  It computed `maxBytes / 64` — "the count at which
     * minimum-size entries would reach the byte cap anyway" — which by
     * construction can only bind when entries are SMALLER than the
     * assumed minimum.  At the 2 MB catchup cap that is 32768 entries,
     * so N stayed free to reach tens of thousands, and the next thread
     * census showed the encode's realloc share UNCHANGED at 89.3%.  A
     * cap derived from the bound it is meant to tighten is not a cap.
     *
     * The quadratic is now fixed at its source: the codec assembles via
     * one exact-sized flexBulkMergeFlex instead of appending into a
     * growing flex, so the encode is O(total bytes) and no longer needs
     * a count cap to stay tractable.
     *
     * What a count cap still buys is BATCH LATENCY: one catchup batch
     * is one serial unit of work on whichever thread drives it, and
     * tens of thousands of entries is a long unit even at O(N).  Bound
     * that directly with a figure chosen for the purpose rather than
     * derived from the byte cap, so the two caps constrain genuinely
     * different things — bytes bound large entries, count bounds the
     * per-batch work unit.
     *
     * Correctness is unaffected either way: a catchup batch has always
     * been a partial prefix, and the loop's admission test below is what
     * that means precisely — every entry in a batch STARTS below
     * maxBytes, so the last entry may take the batch up to one entry
     * above the threshold, and a batch is never empty while entries
     * remain (which is what keeps an entry larger than the threshold
     * shippable at all).  The follower's ack drives the next batch, so a
     * smaller batch costs round trips and nothing else. */
    enum { KRAFT_CATCHUP_MAX_ENTRIES_PER_BATCH = 2048 };
    const size_t maxEntriesThisBatch = KRAFT_CATCHUP_MAX_ENTRIES_PER_BATCH;
    size_t entriesEncoded = 0;

    kraftRpcUniqueIndex iterIndex = node->consensus.leaderData.nextIndex;
    while (rpc.len < maxBytes && entriesEncoded < maxEntriesThisBatch) {
        if (catchupCap != 0 && iterIndex > catchupCap) {
            /* The cap is the batch boundary: send what is below it. */
            kraftLeaderCatchupCapFire(state);
            break;
        }
        /* Encode 'index' into RPC.
         *
         * The whole read sequence for this iteration (Get, the
         * first-entry GetPrev, the re-fetch) runs under logReadLock and
         * ends with a COPY of the entry bytes; the encode below runs on
         * the copy AFTER release.  This catchup is the owner's act
         * (inside the broadcast, or the heartbeat's deferred drain),
         * and the lock is for the off-owner log-identity readers of the
         * same instance — unlocked, either side re-steps the shared
         * statement under the other's borrowed row pointer (the proven
         * mid-decode clobber).  logReadLock is a leaf; the critical
         * section is kvidx calls + memcpy only.  EVERY exit from the
         * locked span below releases the lock first. */
        kraftTerm entryTerm = 0;
        const uint8_t *entry = NULL;
        size_t entryLen = 0;
        uint64_t originalCmd = 0;
        uint8_t entryStack[512];
        uint8_t *entryCopy = NULL;
        bool resetToBeginning = false;
        bool prevInvariantBroken = false;

        pthread_mutex_lock(&state->logReadLock);
        kvidxError entryRead =
            kvidxRead(KRAFT_ENTRIES(state), iterIndex, &entryTerm, &originalCmd,
                      &entry, &entryLen);

        if (entryRead == KVIDX_ERROR_NOT_FOUND) {
            pthread_mutex_unlock(&state->logReadLock);
            D("Aborting catchup -- entry not found at index %" PRIu64,
              iterIndex);
            /* We ran out of entries; send what we have. */
            break;
        }
        if (entryRead != KVIDX_OK) {
            /* A FAILED read is never the log's end: no frame goes out. */
            pthread_mutex_unlock(&state->logReadLock);
            readFailed = true;
            readClass = entryRead;
            break;
        }

        /* For the first entry in our AppendedEntries, we must populate the
         * *previous* index and term as well. */
        if (first) {
            kraftRpcUniqueIndex prevEntryIndex = 0;
            kraftTerm prevEntryTerm = 0;
            uint64_t prevEntryDigest = 0;
            /* The body's previous entry, or the CUT bound when the body
             * holds nothing between it and `iterIndex`, as a position. */
            const kvidxError previous =
                kraftLogReadEntryBeforeLocked(state, iterIndex, &prevEntryIndex,
                                              &prevEntryTerm, &prevEntryDigest);
            if (kvidxReadFailed(previous)) {
                /* The previous position was not read: no frame goes
                 * out, and no reset — a failed read is never a hole. */
                pthread_mutex_unlock(&state->logReadLock);
                readFailed = true;
                readClass = previous;
                break;
            }

            /* If no previous, then 'index' is our first entry. */
            if (previous == KVIDX_ERROR_NOT_FOUND) {
                /* CRITICAL: no previous entry is valid only for
                 * iterIndex=1 on a log with no bound (the start above a CUT
                 * bound is answered by the bound itself).  Anywhere else
                 * neither the body nor the bound names the previous entry
                 * although every read answered: a HOLE below `iterIndex`,
                 * and entries cannot go without it.  Reset to the log's
                 * start (the retry clamps a zero prefix to the bound).
                 * (Flag + fall out of the locked span first — the retry
                 * re-enters this function and re-acquires the lock;
                 * recursing while holding it self-deadlocks.) */
                if (iterIndex > 1) {
                    resetToBeginning = true;
                }
                prevEntryIndex = 0;
                prevEntryTerm = 0;
                prevEntryDigest = 0;
            }

            /* Note: prevEntryIndex may not equal (nextIndex - 1) if the log has
             * gaps due to compaction. The important thing is that
             * prevEntryIndex is strictly less than iterIndex and is the actual
             * previous entry we have available. The follower will verify this
             * matches. */
            if (!resetToBeginning && prevEntryIndex >= iterIndex) {
                prevInvariantBroken = true;
            }

            if (!resetToBeginning && !prevInvariantBroken) {
                rpc.previousIndex = prevEntryIndex;
                rpc.previousTerm = prevEntryTerm;
                rpc.previousDigest = prevEntryDigest;
                first = false;

                /* The previous-entry lookup reads the chain vector, which
                 * touches no kvidx scratch; only while the vector is
                 * UNFOLDED does it fall back to kvidxReadPrev, which shares
                 * the read scratch with the kvidxRead that produced
                 * `entry` — per the kvidx borrowed-pointer contract ("data
                 * valid only until the next call, ANY op") `entry` then
                 * dangles, so THIS index is re-fetched before the copy
                 * below. */
                if (!kraftLogChainFolded(state)) {
                    entryRead =
                        kvidxRead(KRAFT_ENTRIES(state), iterIndex, &entryTerm,
                                  &originalCmd, &entry, &entryLen);
                }
            }
        }

        /* Copy the entry bytes out while still holding the lock; the
         * encode below consumes the copy after release. */
        if (entryRead == KVIDX_OK && !resetToBeginning &&
            !prevInvariantBroken && entry && entryLen > 0) {
            entryCopy = (entryLen <= sizeof(entryStack)) ? entryStack
                                                         : zmalloc(entryLen);
            if (entryCopy) {
                memcpy(entryCopy, entry, entryLen);
            }
        }
        pthread_mutex_unlock(&state->logReadLock);

        if (resetToBeginning) {
            /* A RE-SHIP FROM THE LOG'S START, and until this rail it left
             * no trace anywhere.  It is reached from ONE NOT_FOUND answer
             * of kraftLogReadEntryBeforeLocked below an index above the
             * log's start — every read answered, and neither the body nor
             * the CUT bound names the previous entry — which on a gapless
             * log is a HOLE; a FAILED read never lands here, it is
             * READ_FAILED above (INV-LOG-READ-ERROR-IS-NEVER-ABSENCE).  A
             * compacted prefix never lands here: the bound answers for it,
             * and a peer below the bound is installed.  The cost is real and
             * invisible: the rebuilt batch starts at the log's start and
             * runs to the batch caps, and the follower's reply cannot
             * advance a record standing above the batch's end, so the
             * next drive reads the same behindFrom again.  MUST STAY ZERO
             * on a hole-free log. */
            kraftNoteCatchupResetToBeginning();
            kraftLogLine(
                "[KRAFT-CATCHUP] re-ship from the log's start: no entry "
                "below index %" PRIu64 " — the batch restarts at the start "
                "and repairs nothing this leader's record can book\n",
                (uint64_t)iterIndex);
            D("WARNING: Leader missing entry before index %" PRIu64
              ", resetting to 1",
              iterIndex);
            node->consensus.leaderData.nextIndex = 1;
            /* Retry from the beginning (lock released above); its verdict
             * is this batch's. */
            return kraftRpcLeaderCatchupShip(state, node, 0, maxBytes);
        }
        if (prevInvariantBroken) {
            D("ERROR: prevEntryIndex >= iterIndex=%" PRIu64, iterIndex);
            return KRAFT_CATCHUP_NOTHING_TO_SHIP;
        }
        if (entryRead != KVIDX_OK) {
            /* The re-fetch under the same hold did not answer the row the
             * first read found: no frame is built on it. */
            D("Aborting catchup -- entry unread at index %" PRIu64
              " on re-fetch",
              iterIndex);
            readFailed = true;
            readClass = entryRead == KVIDX_ERROR_NOT_FOUND
                            ? KVIDX_ERROR_INTERNAL
                            : entryRead;
            break;
        }
        if (entryLen > 0 && !entryCopy) {
            /* Copy allocation failed — send what we have so far; the
             * follower's next OK/MISMATCH reply re-drives the rest. */
            D("Aborting catchup -- entry copy alloc failed at %" PRIu64,
              iterIndex);
            break;
        }

        D("Encoding entry at index=%" PRIu64 " (previousIndex=%" PRIu64
          ", first=%d)",
          iterIndex, rpc.previousIndex, first ? 1 : 0);

        encodeEntry(&rpc, iterIndex, entryTerm, originalCmd, entryCopy,
                    entryLen);
        if (entryCopy && entryCopy != entryStack) {
            zfree(entryCopy);
        }

        entriesEncoded++;
        iterIndex++;
    }

    if (readFailed) {
        /* READ_FAILED: no frame, no reset, the record and the anchor as
         * they stood; the entries encoded so far are released unsent.  The
         * drive re-raises the peer's flag, so the next drain re-reads. */
        if (rpc.entry && state->internals.entry.release) {
            state->internals.entry.release(&rpc);
        }
        atomic_store_explicit(&node->consensus.leaderData.nextIndex,
                              recordAtEntry, memory_order_release);
        node->consensus.leaderData.catchupBuilderFrom = anchorAtEntry;
        kraftLogLine("[KRAFT-CATCHUP] batch from %" PRIu64 " NOT built: a log "
                     "read failed (%s) — no frame, the record unmoved, the "
                     "drive re-raises the peer\n",
                     (uint64_t)(previousIndex + 1),
                     kvidxErrorString(readClass));
        return KRAFT_CATCHUP_READ_FAILED;
    }

    if (entriesEncoded == 0) {
        /* A CATCH-UP THAT ENCODED NOTHING SENDS NOTHING.
         *
         * Unconditional, and it must be: this frame came from
         * `kraftRpc rpc = {0}` plus kraftRpcPopulate, which never
         * touches `previousIndex`, so an entry-less catch-up goes out
         * with `previousIndex == 0` — the one shape a follower's
         * log-match gate skips entirely.  The follower answers OK
         * reporting matchIndex 0, the leader's same-chain test calls an
         * empty prefix a match, and the reply lands as a genuine
         * acknowledgement: contact refreshed, echo stamp advanced,
         * nothing repaired.  A leader wedged that way manufactures its
         * own proof that a truncated follower is healthy and never
         * re-elects, so the state is permanent for the life of the
         * process.
         *
         * THE BATCH IS EMPTY FOR THREE REASONS, and none of them wants
         * a frame.  (This comment used to claim TWO and name only the
         * first pair; the third is the DOMINANT one in steady state,
         * measured at 4.5–5.0% of drain passes on two different leaders
         * under two different loads — a per-pass probability, not an
         * error, and reading it as a defect cost an audit.)
         *
         *   1. The test cap put the whole batch out of reach.
         *   2. The peer's nextIndex sits above this log's end — the
         *      truncation case, whose repair is the MISMATCH walk-back
         *      and not a frame that asserts nothing.
         *   3. A `catchupPending` flag raised while the peer WAS behind
         *      and drained after it CAUGHT UP.  The flag is raised on
         *      the transport loop by the OK backstop whenever
         *      `matchIndex < currentIndex` at reply time; between that
         *      raise and the drain's exchange the peer can reach the
         *      frontier, and the drain then ships from
         *      `behindFrom = matchIndex = frontier`, which makes the
         *      first read one PAST the log's end — a genuine, correct,
         *      expected absence.
         *
         * So this counter is INFORMATIONAL and expected non-zero on any
         * leader whose peers oscillate around the frontier; it is not
         * evidence of a read error.  "Still your leader" has its own
         * carrier: the periodic heartbeat, which the tick sends anyway
         * and which names a real (index, term) pair. */
        kraftNoteCatchupEmptyBatchRefused();
        return KRAFT_CATCHUP_NOTHING_TO_SHIP;
    }

    /* THE ENCODE'S SIZE, recorded at the ONE site a catch-up frame
     * reaches the wire and with the length the builder actually
     * produced — never with `maxBytes`, which is an admission threshold
     * the batch's last entry is allowed to carry it past.  Read as a
     * DELTA by an embedder whose serial loop brackets this send, so an
     * over-budget step can name its cargo instead of reading as an
     * unattributable hold (contract at kraftNoteCatchupBytesShipped). */
    kraftNoteCatchupBytesShipped((uint64_t)rpc.len);
    /* THE BATCH NAMES ITS LAST INDEX, and a batch that REACHED THE
     * FRONTIER leaves the record at that index + 1
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): the next mint's
     * frame is then SENT behind this batch on the same queue instead of
     * finding the peer "behind" and driving another batch on this one's
     * acknowledgement — which under continuous writers kept a peer that
     * ever entered the slot batch-paced for as long as the load ran.  A
     * batch that stopped short (the byte or entry cap, the test cap)
     * leaves the record at its start: the peer IS behind, and the skip
     * arm declines until this batch's answer.  The slot's From is the
     * builder's own anchor (catchupBuilderFrom), so a DECLINED answer
     * re-anchors the record at From + 1 (the AE-OK arm).  The frontier is
     * this owner's own tail, read after the encode. */
    const kraftRpcUniqueIndex lastEncoded = iterIndex - 1;
    rpc.lastIndex = lastEncoded;
    if (lastEncoded >= kraftNodeCurrentIndexAcquire(state->self)) {
        atomic_store_explicit(&node->consensus.leaderData.nextIndex,
                              lastEncoded + 1, memory_order_release);
    }
    /* Now send the entire aggregated RPC.  A send the transport refuses
     * is the transport's own reading; the batch is built and the reply
     * (or its absence) drives the next one.
     *
     * THE SENDER FREES WHAT IT MINTED; THE EMBEDDER COPIES WHAT IT KEEPS.
     * The entry the encode built is this frame's alone: the send encodes
     * it into the embedder's own buffer and keeps no pointer into it, so
     * it is released here, after the send, as the READ_FAILED exit
     * releases its unsent entries above.  Every other return leaves
     * before the first encode (the reset's re-ship releases its own). */
    (void)kraftRpcSendSingle(state, &rpc, node);
    if (rpc.entry && state->internals.entry.release) {
        state->internals.entry.release(&rpc);
    }
    return KRAFT_CATCHUP_SHIPPED;
}

/* THE FAREWELL FRAME — the ONE commit carrier a departing member has.
 *
 * WHY IT IS NOT THE CATCH-UP.  A joint round's END commit transition
 * swaps C_new into the baseline, which narrows this leader's
 * AppendEntries fan-out in the same step; from that instant the
 * broadcast, the heartbeat and the catch-up drain address the departing
 * peer no more, and a GOAWAY follows on the same call.  The transition
 * therefore sends that peer one last AppendEntries, whose whole cargo is
 * `leaderCommit` — at or above the END's index — because the member's
 * OWN commit of the END is what runs its retirement (the OLD<-NEW swap,
 * notify_self_removed, the timer stops).  The ORDINARY case is that the
 * peer is already AT the frontier: it is in the replication set until
 * the END commits, so it received the END in the same broadcast as every
 * survivor and acked it, and the catch-up builder then reads one PAST
 * the log's end, encodes nothing and — correctly, for a repair drive —
 * SENDS NOTHING.  The refusal is right for the drive and fatal here: the
 * departing peer holds the END with its commit one below it, for ever,
 * and the round's retirement never runs at the one node it is about.
 *
 * THE ENTRY-LESS FRAME THE REFUSAL EXISTS TO STOP IS A DIFFERENT FRAME.
 * What is unsafe is an entry-less AppendEntries carrying `previousIndex
 * == 0`: that is the one shape a follower's §5.3 log-match gate skips
 * entirely, so it answers OK reporting matchIndex 0 and the leader books
 * its own manufactured frame as a healthy acknowledgement of a chain it
 * proved nothing about.  This frame is stamped with a REAL (index,
 * term) pair out of this leader's own log, so the gate RUNS, and the
 * OK it draws names that same index — there is no prev-zero shape to
 * mistake for a match.  The refusal stays exactly as it is for the
 * drive; this path never enters the builder.
 *
 * THE ANCHOR is the highest entry this leader holds AT OR BELOW the
 * peer's `matchIndex`, and it is chosen because the follower must HOLD
 * it: matchIndex is a position the peer itself reported and this leader
 * verified, so the gate passes by construction in the case this exists
 * for.  Two independent arms of the follower's commit rule then license
 * the advance, and the frame satisfies BOTH: the verified previous pair
 * (`matchProof`, term-independent) and the current-term log tail
 * (`tailProof`) — see rpcFollower.c.  The cap is
 * `max(tailProof, matchProof)`, which for a peer at the END's index is
 * the END's index, so `MIN(leaderCommit, cap)` is the END and its commit
 * transition fires there, exactly as it does on a surviving follower.
 * A peer whose match point this leader no longer holds (a compacted
 * prefix) is anchored at the highest entry below it instead: the gate
 * then either passes, or answers IDX_TERM_MISMATCH, which is an honest
 * refusal and not a false acknowledgement.
 *
 * OUTSIDE INV-CATCHUP-BOUNDED-REPAIR's in-flight gate, and it stamps no
 * in-flight batch: that invariant bounds a level-triggered repair DRIVE
 * that is re-evaluated for ever, while this is ONE frame per departing
 * member per round with a GOAWAY behind it and no next pass.  Stamping
 * an in-flight batch here would suppress nothing that exists and would
 * leave a stamp on a record the transition is about to abandon.
 *
 * IT TAKES NO SEND STAMP, and that is what makes it legal on the thread
 * that commits the END (the commit-advance producer, not the leader send
 * owner).  It is sent through kraftRpcSendUnasked (rpc.c), whose
 * contract carries the proof for both of its populations: a departing
 * member, whose echo no quorum walk reads, and a member of C_new
 * addressed by a leader the round removes, whose readIndex rounds all
 * retire in the same transition, before any echo can return.
 *
 * Returns true iff a frame was put on the wire.  A refusal is counted on
 * the MUST-STAY-ZERO rail `kraft_farewell_unsent_total` (contract in
 * kraft.h) and announced, because a departing member that hears nothing
 * is a node only an embedder-level backstop can retire. */
/* THE ANCHOR an entry-less AppendEntries to `node` is stamped with: the
 * highest entry this leader holds AT OR BELOW the peer's matchIndex — a
 * position the peer itself reported and this leader verified, so the
 * follower's log-match gate passes by construction.  Shared by the
 * farewell and the commit notice.
 * `matchOut` carries the match point read, for a caller that names it.
 * False when the match point is 0, or lies BELOW this log's CUT bound
 * (it names nothing this log holds at or below it), or no entry is
 * found: the caller then sends nothing, because the only entry-less
 * frame left is the `previousIndex == 0` false-acknowledgement shape. */
/* The highest entry this leader holds at or below the peer's match point,
 * as a position.  KVIDX_OK with the anchor; KVIDX_ERROR_NOT_FOUND when
 * there is none (match 0, below the CUT bound, no entry); else the read's
 * failure class: a failed read is never "no log entry". */
[[nodiscard]] static kvidxError
leaderMatchAnchorRead_(kraftState *state, kraftNode *node,
                       kraftRpcUniqueIndex *matchOut,
                       kraftRpcUniqueIndex *anchorIndex, kraftTerm *anchorTerm,
                       uint64_t *anchorDigest) {
    const kraftRpcUniqueIndex match = (kraftRpcUniqueIndex)atomic_load_explicit(
        &node->consensus.leaderData.matchIndex, memory_order_relaxed);
    *matchOut = match;
    *anchorIndex = 0;
    *anchorTerm = 0;
    *anchorDigest = 0;
    kvidxError anchor = KVIDX_ERROR_NOT_FOUND;
    if (match > 0) {
        /* logReadLock: scalar outputs only, the same shape the heartbeat's
         * own prev lookup uses.  The entry at or below the match point, as
         * a position: the body's, or this log's CUT bound when the match
         * point is the bound itself. */
        pthread_mutex_lock(&state->logReadLock);
        const kraftRpcUniqueIndex cutBound =
            state->snapshot.boundShape == KRAFT_BOUND_SHAPE_CUT
                ? state->snapshot.lastIncludedIndex
                : 0;
        if (match >= cutBound) {
            anchor = kraftLogReadEntryBeforeLocked(
                state, match + 1, anchorIndex, anchorTerm, anchorDigest);
        }
        pthread_mutex_unlock(&state->logReadLock);
    }
    if (anchor == KVIDX_OK && *anchorIndex == 0) {
        return KVIDX_ERROR_NOT_FOUND;
    }
    return anchor;
}

bool kraftRpcLeaderSendFarewell(kraftState *state, kraftNode *node) {
    if (!state || !node || !state->self || !IS_LEADER(state->self)) {
        kraftNoteFarewellUnsent();
        return false;
    }

    kraftRpcUniqueIndex match = 0;
    kraftRpcUniqueIndex anchorIndex = 0;
    kraftTerm anchorTerm = 0;
    uint64_t anchorDigest = 0;
    const kvidxError anchor = leaderMatchAnchorRead_(
        state, node, &match, &anchorIndex, &anchorTerm, &anchorDigest);
    if (anchor != KVIDX_OK) {
        /* NO ANCHOR, SO NO FRAME.  Sending an entry-less AppendEntries
         * at previousIndex 0 is precisely the false-acknowledgement
         * shape, so the honest answer is to send nothing and say so —
         * naming a failed read by its class, never as "no log entry".
         * This is unreachable on the path the farewell exists for — a
         * peer at the frontier has a non-zero match point and this
         * leader holds the entry at it — which is why the rail below is
         * MUST STAY ZERO. */
        kraftNoteFarewellUnsent();
        if (anchor == KVIDX_ERROR_NOT_FOUND) {
            kraftLogLine("[KRAFT-MEMBERSHIP] farewell UNSENT to node %" PRIu64
                         ": no log entry at or below its match point %" PRIu64
                         " — this departing member can learn the round's END "
                         "only from an embedder-level self-retire\n",
                         (uint64_t)node->nodeId, (uint64_t)match);
        } else {
            kraftLogLine(
                "[KRAFT-MEMBERSHIP] farewell UNSENT to node %" PRIu64
                ": the anchor read at or below its match point %" PRIu64
                " FAILED (%s) — this departing member can learn the "
                "round's END only from an embedder-level "
                "self-retire\n",
                (uint64_t)node->nodeId, (uint64_t)match,
                kvidxErrorString(anchor));
        }
        return false;
    }

    kraftRpc rpc = {0};
    rpc.cmd = KRAFT_RPC_APPEND_ENTRIES;
    /* Populate stamps term, identity and — because we are the leader —
     * `leaderCommit`, which the caller's own transition has just
     * advanced to at or above the END's index. */
    kraftRpcPopulate(state, &rpc);
    rpc.previousIndex = anchorIndex;
    rpc.previousTerm = anchorTerm;
    rpc.previousDigest = anchorDigest;

    kraftLogLine("[KRAFT-MEMBERSHIP] farewell to node %" PRIu64
                 ": prev=(%" PRIu64 ", %" PRIu64 ") leaderCommit=%" PRIu64
                 " — the departing member's own commit of the END is what "
                 "runs its retirement\n",
                 (uint64_t)node->nodeId, (uint64_t)anchorIndex,
                 (uint64_t)anchorTerm, (uint64_t)rpc.leaderCommit);

    kraftRpcSendUnasked(state, &rpc, node);
    return true;
}

/* THE COMMIT NOTICE: the farewell's frame, to a member that STAYS.
 *
 * A member learns a commit only from an AppendEntries carrying
 * `leaderCommit`.  Left to the frames that carry entries, it would learn
 * write k's commit from write k + 1's frame, and on a group with
 * nothing more to append from the heartbeat: its apply of k would ride
 * the next write's acknowledgement, and a write issued at a follower
 * would wait a beat for its own replica.  This frame is the commit's own
 * edge, at every acknowledgement level: an
 * entry-less AppendEntries anchored at the highest entry this leader
 * holds at or below the peer's match point (leaderMatchAnchorRead_), with
 * `leaderCommit` from Populate.  The follower's gate runs on a pair it
 * reported holding, and its commit rule admits only
 * `MIN(leaderCommit, max(tail proof, match proof))` against its own log
 * (rpcFollower.c), so the notice can never make a follower commit an
 * index it does not hold on this chain.
 *
 * THE FAREWELL'S SEND: it asks no answer (kraftRpcSendUnasked), because
 * its OK could name only the anchor this leader already read back from
 * the member.  NOT a heartbeat pass: every heartbeat pass
 * re-arms the heartbeat timer (leaderHeartbeatSlotRearm_), so a commit
 * rate above one per interval would starve the beat, and the heartbeat
 * pass runs CHECK-QUORUM.  Silent on no anchor: a staying voter at
 * match 0 or below the CUT bound is ordinary, and its frontier arrives
 * on its catch-up or install reply.  Leader-only, on the state's owner.
 * Returns true iff a frame was put on the wire. */
bool kraftRpcLeaderSendCommitNotice(kraftState *state, kraftNode *node) {
    if (!state || !node || !state->self || node->isOurself ||
        !IS_LEADER(state->self)) {
        return false;
    }
    kraftRpcUniqueIndex match = 0;
    kraftRpcUniqueIndex anchorIndex = 0;
    kraftTerm anchorTerm = 0;
    uint64_t anchorDigest = 0;
    if (leaderMatchAnchorRead_(state, node, &match, &anchorIndex, &anchorTerm,
                               &anchorDigest) != KVIDX_OK) {
        /* No anchor, or its read failed: no frame this time; the next
         * commit advance or beat re-sends. */
        return false;
    }
    kraftRpc rpc = {0};
    rpc.cmd = KRAFT_RPC_APPEND_ENTRIES;
    kraftRpcPopulate(state, &rpc);
    rpc.previousIndex = anchorIndex;
    rpc.previousTerm = anchorTerm;
    rpc.previousDigest = anchorDigest;
    /* THE COMMIT A NOTICE CARRIES IS CAPPED AT ITS ANCHOR: the committed
     * prefix this leader has verified the member holds, and nothing
     * above it.  The member's own rule would admit more on a
     * current-term tail; the notice never asks it to, so every commit a
     * notice moves rests on a position this leader read back from the
     * member's own OK. */
    if (rpc.leaderCommit > anchorIndex) {
        rpc.leaderCommit = anchorIndex;
    }
    kraftRpcSendUnasked(state, &rpc, node);
    return true;
}

/* THE COMMIT ADVANCE'S EDGE.
 *
 * THE RULE: this leader tells a member whenever the committed prefix
 * that member holds grows.  The prefix a member holds is the smaller of
 * this leader's commit index and the member's match point, so it grows
 * at exactly two events, and each has its arm:
 *   - the commit advances from `commitBefore`: the prefix grows for
 *     every member whose match point exceeds `commitBefore` — this
 *     fan-out;
 *   - a member's OK lifts its match point from below the commit: the
 *     prefix grows for that member — the lagging arm in the OK path
 *     (kraftRpcProcessLeader), unless that same OK advanced the commit,
 *     in which case its new match point exceeds `commitBefore` and this
 *     fan-out reaches it.
 * A member whose match point is at or below `commitBefore` holds nothing
 * the advance committed; it was told what it holds when that was
 * committed, or will be when its own OK arrives.
 *
 * WHAT EACH NOTICE CARRIES: a commit capped at its anchor
 * (kraftRpcLeaderSendCommitNotice), so a member commits through a notice
 * exactly the prefix this leader verified it holds.
 *
 * THE RECIPIENTS are the broadcast's: every member of the replication
 * sets — voters and learners, both runs while a joint round is open, a
 * peer the embedder aliases into both visited once.  The follower's
 * commit rule proves no role and no level.
 *
 * Re-checks the role: an END's commit can step a removed leader down
 * inside the funnel that just ran. */
static void leaderCommitNoticeVisit_(kraftState *state, kraftNode *node,
                                     bool inOld, bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    if (node->isOurself) {
        return;
    }
    const kraftRpcUniqueIndex commitBefore = *(const kraftRpcUniqueIndex *)ctx;
    const kraftRpcUniqueIndex match = (kraftRpcUniqueIndex)atomic_load_explicit(
        &node->consensus.leaderData.matchIndex, memory_order_relaxed);
    if (match > commitBefore) {
        (void)kraftRpcLeaderSendCommitNotice(state, node);
    }
}

static void leaderCommitNoticeFanout_(kraftState *state,
                                      kraftRpcUniqueIndex commitBefore) {
    if (!IS_LEADER(state->self)) {
        return;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderCommitNoticeVisit_, &commitBefore);
}

/* How many members of ONE run of the held view have logged index N:
 * the leader counts itself (its matchIndex is not tracked through its
 * own AppendEntries OK), every other row resolves to its live node
 * under the hold and is counted iff that node's matchIndex has reached
 * N.  A row whose node has left the live sets resolves to NULL and
 * counts as "not logged", the conservative side of a commit decision. */
static uint32_t runLoggedCount_(const kraftMembershipHold *hold,
                                const kraftQuorumViewRun *run,
                                kraftRpcUniqueIndex N) {
    uint32_t logged = 0;
    for (uint32_t i = 0; i < run->count; i++) {
        const kraftMembershipMember *row = &run->rows[i];
        if (row->isSelf) {
            logged++;
            continue;
        }
        const kraftNode *node = kraftMembershipRowNode(hold, row);
        if (!node) {
            continue;
        }
        D("Checking node %" PRIu64 " matchindex %" PRIu64 " >= N %" PRIu64,
          (uint64_t)row->nodeId, node->consensus.leaderData.matchIndex, N);
        if (node->consensus.leaderData.matchIndex >= N) {
            logged++;
        }
    }
    return logged;
}

/* THE COMMIT RULE, over ONE held view.  Every run the view's phase
 * names must agree independently: "agreement (for elections and entry
 * commitment) requires separate majorities from both the old and new
 * configurations" during the joint window, and C_new alone from the
 * JOINT_CONSENSUS_END's APPEND — which is where the NEW-run arm becomes
 * live, since the OLD<-NEW swap rides that entry's commit rather than
 * its append.  The threshold of a run is MAJORITY of the rows the
 * numerator was folded over, so numerator <= denominator holds by
 * construction; an empty run approves nothing, so a
 * JOINT view whose NEW run this state could not name commits nothing,
 * and a state with no published view approves nothing. */
static bool majorityOfAllNodesLoggedEntry(kraftState *state,
                                          kraftRpcUniqueIndex N) {
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    kraftQuorumViewRun runs[2];
    const uint32_t runCount = kraftQuorumViewSets(hold.view, runs);
    for (uint32_t s = 0; s < runCount; s++) {
        const uint32_t logged = runLoggedCount_(&hold, &runs[s], N);
        D("Majority check run %" PRIu32 ": logged=%" PRIu32 " of %" PRIu32
          ", needed=%" PRIu32,
          s, logged, runs[s].count, (uint32_t)MAJORITY(runs[s].count));
        if (runs[s].count == 0 || logged < MAJORITY(runs[s].count)) {
            return false;
        }
    }

    return true;
}

/* How many voters of ONE run have REPORTED a store-visible frontier at or
 * above N: self by the state's own frontier (its OKs never reach itself),
 * every other row by the record its OKs built; a row whose node has left
 * the live sets counts as "not visible". */
static uint32_t runVisibleCount_(const kraftState *state,
                                 const kraftMembershipHold *hold,
                                 const kraftQuorumViewRun *run,
                                 kraftRpcUniqueIndex N) {
    uint32_t visible = 0;
    for (uint32_t i = 0; i < run->count; i++) {
        const kraftMembershipMember *row = &run->rows[i];
        if (row->isSelf) {
            if (kraftStateVisibleIndexAcquire(state) >= N) {
                visible++;
            }
            continue;
        }
        const kraftNode *node = kraftMembershipRowNode(hold, row);
        if (!node) {
            continue;
        }
        if (atomic_load_explicit(&node->consensus.leaderData.visibleIndex,
                                 memory_order_acquire) >= N) {
            visible++;
        }
    }
    return visible;
}

/* THE EVERY-VOTER RULE, over ONE held view: every run
 * kraftEveryVoterViewSets names must be WHOLLY visible — both voter
 * prefixes from a START's append until its END COMMITS, the one run
 * otherwise.  NOT the commit rule's phases: commit counts C_new alone
 * from the END's append, and a voter that END removes is still a voter of
 * the committed configuration until the END commits.  The numerator is
 * folded over voter prefixes, so a learner is neither required nor
 * counted.  Contract in kraft.h. */
bool kraftEveryVoterVisible(kraftState *state, kraftRpcUniqueIndex N) {
    if (!state) {
        return false;
    }
    KRAFT_MEMBERSHIP_HOLD(hold, state);
    kraftQuorumViewRun runs[2];
    const uint32_t runCount = kraftEveryVoterViewSets(hold.view, runs);
    if (runCount == 0) {
        return false;
    }
    for (uint32_t s = 0; s < runCount; s++) {
        if (runs[s].count == 0 ||
            runVisibleCount_(state, &hold, &runs[s], N) < runs[s].count) {
            return false;
        }
    }
    return true;
}

/* The term of the leader's OWN log entry at N — the §5.4.2 subject.
 * Never the term a follower reported for it: a reply names what the
 * follower holds, the guard asks what THIS leader is about to commit.
 * A memory read of the published chain vector under logReadLock, the
 * store only while the vector is unfolded.  False when the entry was not
 * read (absent, or the read failed): either way the verdict refuses this
 * advance (ENTRY_UNREADABLE) and the next advance reads again, so no
 * commit is decided on a term never read. */
static bool leaderLogTermAt(kraftState *state, kraftRpcUniqueIndex N,
                            kraftTerm *term) {
    uint64_t digest = 0;
    pthread_mutex_lock(&state->logReadLock);
    const kvidxError read =
        kraftLogReadPositionAtLocked(state, N, term, &digest);
    pthread_mutex_unlock(&state->logReadLock);
    return read == KVIDX_OK;
}

/* THE verdict on "may this leader advance commitIndex to N by counting
 * replicas?"  Three refusals rather than one boolean because the
 * drivers act differently on them: an AppendEntries-OK driver only
 * declines, while the voter-shrink walk must tell PREV_TERM (count it,
 * keep walking — a later current-term index commits it indirectly)
 * from NO_MAJORITY (stop — majority is monotone in N, so no higher
 * index can have one either). */
typedef enum kraftCommitVerdict {
    /* A majority of EVERY quorum set holds N and log[N].term is this
     * leader's current term: the one state in which Raft permits a
     * commit by replica count. */
    KRAFT_COMMIT_VERDICT_COMMITTABLE = 0,

    /* No majority in at least one of the configuration phase's quorum
     * sets.  Monotone in N. */
    KRAFT_COMMIT_VERDICT_NO_MAJORITY,

    /* Raft §5.4.2: a majority holds N, but the entry is from an
     * EARLIER term.  Committing it by count is the Figure-8 loss — a
     * later leader holding a higher-term entry at the same index may
     * still legally overwrite it. */
    KRAFT_COMMIT_VERDICT_PREV_TERM,

    /* This leader's own log has no readable entry at N (index 0, or a
     * suffix truncated underneath the caller).  Nothing to commit on. */
    KRAFT_COMMIT_VERDICT_ENTRY_UNREADABLE,
} kraftCommitVerdict;

/* THE §5.4.2 AUTHORITY.  Every commit-by-replica-count decision in
 * this file is taken here and nowhere else: the guard used to be
 * re-implemented per driver (the AppendEntries-OK path had its own
 * copy, the voter-shrink walk had another, the two sole-voter
 * self-commit arms had none and rested on a construction argument
 * about their append term), which is precisely the shape that let one
 * driver ship without it.  With one authority a driver added later is
 * guarded by default; there is no per-path reasoning burden to carry.
 *
 * ORDER MATTERS: majority first, term second.  The term test is the
 * tripwire's subject, and a tripwire that MUST STAY ZERO may only fire
 * on an index that would OTHERWISE have committed — an earlier-term
 * index no majority holds was never a commit candidate, and counting
 * it would make the rail ring on ordinary catch-up.
 *
 * `entryTerm` is optional and is written only when the entry was
 * readable, so a caller that wants to name the refused term in a log
 * line does not pay a second log read for it. */
static kraftCommitVerdict
commitVerdict(kraftState *state, kraftRpcUniqueIndex N, kraftTerm *entryTerm) {
    if (!majorityOfAllNodesLoggedEntry(state, N)) {
        D("Not committing %" PRIu64, N);
        return KRAFT_COMMIT_VERDICT_NO_MAJORITY;
    }

    kraftTerm logTerm = 0;
    if (!leaderLogTermAt(state, N, &logTerm)) {
        return KRAFT_COMMIT_VERDICT_ENTRY_UNREADABLE;
    }

    if (entryTerm) {
        *entryTerm = logTerm;
    }

    /* "a leader cannot determine commitment using replica counts for
     * entries from previous terms; only log entries from the leader's
     * current term are committed by counting replicas.  Once an entry
     * from the current term has been committed in this way, then all
     * prior entries are committed indirectly because of the Log
     * Matching Property." (Raft §5.4.2) */
    if (logTerm != kraftNodeTermRelaxed(state->self)) {
        return KRAFT_COMMIT_VERDICT_PREV_TERM;
    }

    return KRAFT_COMMIT_VERDICT_COMMITTABLE;
}

/* THE guarded commit advance — take the verdict, then act on it.  The
 * ONLY place in this file that hands a leader-decided index to the
 * commit funnel; every driver reaches kraftUpdateCommitIndex through
 * here, so no driver can commit an index the authority above refused. */
static kraftCommitVerdict commitAdvanceGuarded(kraftState *state,
                                               kraftRpcUniqueIndex N,
                                               bool apply_inline) {
    const kraftCommitVerdict verdict = commitVerdict(state, N, NULL);
    if (verdict != KRAFT_COMMIT_VERDICT_COMMITTABLE) {
        return verdict;
    }

#if KRAFT_LEADER_DEBUG
    {
        KRAFT_MEMBERSHIP_HOLD(dbgHold, state);
        kraftQuorumViewRun dbgRuns[2];
        const uint32_t dbgRunCount = kraftQuorumViewSets(dbgHold.view, dbgRuns);
        for (uint32_t s = 0; s < dbgRunCount; s++) {
            LEADER_LOG("leader=%" PRIu64 " term=%" PRIu64
                       " committing idx=%" PRIu64 " (run %" PRIu32
                       ": logged=%" PRIu32 " of %" PRIu32 ", need=%" PRIu32 ")",
                       (uint64_t)state->self->nodeId,
                       (uint64_t)kraftNodeTermRelaxed(state->self), N, s,
                       runLoggedCount_(&dbgHold, &dbgRuns[s], N),
                       dbgRuns[s].count, (uint32_t)MAJORITY(dbgRuns[s].count));
        }
    }
#endif

    D("Committing index %" PRIu64 " because majority logged the entry!", N);
    const kraftRpcUniqueIndex commitBefore =
        kraftStateCommitIndexRelaxed(state);
    /* TELL, THEN APPLY.  The commit notice leaves once commitIndex is stored
     * (Populate ships it as `leaderCommit`) and BEFORE this node applies: a
     * commit is a fact of the majority's logs and waits for no apply, and an
     * entry that takes long to apply is then applied by the members told at
     * the same time as here, not after.  Only on an ADVANCE: a same-index
     * call re-drives a held apply and tells a follower nothing new. */
    if (kraftCommitIndexAdvance(state, N)) {
        leaderCommitNoticeFanout_(state, commitBefore);
    }
    if (apply_inline) {
        kraftApplyCommitted(state);
    } else {
        kraftApplyCommittedDefer(state);
    }

    return KRAFT_COMMIT_VERDICT_COMMITTABLE;
}

bool commitIfNecessaryEx(kraftState *state, kraftRpcUniqueIndex N,
                         bool apply_inline) {
    return commitAdvanceGuarded(state, N, apply_inline) ==
           KRAFT_COMMIT_VERDICT_COMMITTABLE;
}

/* THE JOINT-END DECLINE LEVEL, armed and unexpired?  Same 0-default
 * short-circuit as the catch-up cap: an unarmed leader pays one relaxed
 * load per commit advance and never reads the clock. */
static bool leaderJointEndDeclineActive_(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testJointEndDeclineUntilMs, memory_order_relaxed);
    return until != 0 && kraftStateNowMs(state) < until;
}

void kraftLeaderJointEndDeclineSet(kraftState *state, const bool armed,
                                   const uint64_t budgetMs) {
    if (!state) {
        return;
    }
    /* Relaxed: the deadline is the level, and a stale read of it costs
     * one commit advance, never a torn value.  MANDATORY expiry, same
     * discipline as the catch-up cap. */
    const bool live = armed && budgetMs != 0;
    atomic_store_explicit(&state->config.testJointEndDeclineUntilMs,
                          live ? kraftStateNowMs(state) + budgetMs : 0,
                          memory_order_relaxed);
}

/* Build the END's payload: a flex holding ONE unsigned, the log index
 * of the START this END closes.  The same encoding discipline the START
 * payload uses (flex push on the write side, flexValidateBuffer before
 * any read on the receive side) — no manual offset math anywhere. */
static flex *jointEndRoundKeyEncode_(const kraftRpcUniqueIndex startIdx) {
    flex *key = flexNew();
    if (!key) {
        return NULL;
    }
    flexPushUnsigned(&key, (uint64_t)startIdx, FLEX_ENDPOINT_TAIL);
    return key;
}

kraftJointEndOutcome kraftLeaderJointEndDrive(kraftState *state,
                                              const kraftJointEndDriver driver,
                                              kraftJointEndReport *out) {
    kraftJointEndReport report = {0};
    if (out) {
        *out = report;
    }

    if (!state || !state->self) {
        return KRAFT_JOINT_END_NOT_LEADER;
    }
    /* THE OWNER'S ENTRY (kraft.h, `ownerId`): the END's mint. */
    (void)kraftStateOwnerNoteEntry(state, "kraftLeaderJointEndDrive");
    if (state->mode.runningAs != KRAFT_RUN_MODE_RAFT) {
        return KRAFT_JOINT_END_NOT_LEADER;
    }
    /* UNLOCKED PRE-SCREEN so the common case (no window open) costs a
     * scalar read on the calling thread and never touches a lock.
     * NOTHING IS DECIDED HERE — every condition is re-read below, which
     * is the whole of INV-JOINT-ONE-END: a gate read out here and acted
     * on down there is how a second END gets appended for a round the
     * other driver already closed. */
    if (!IS_LEADER(state->self)) {
        return KRAFT_JOINT_END_NOT_LEADER;
    }
    /* `Any`, NOT `OldNew`.  On a leader the END's apply runs INSIDE its
     * own append — kraftRpcLeaderSendRpc fires
     * kraftRpcJointConsensusFold for the entry it has just
     * stored — so the instant this round's END is appended the window
     * closes and the node stands in the C_new-only phase:
     * jointConsensusStartIndex is 0 while jointConsensusEndIndex names
     * the END.  Screening on OldNew alone answers NO_ROUND for exactly
     * that state, which is a DECISION, and the wrong one: the round HAS
     * its END, and a caller arriving now is the second producer this
     * invariant exists to refuse.  `Any` still short-circuits the true
     * steady state (both indices 0), so the lock avoidance this screen
     * exists for is unchanged; what it no longer does is decide. */
    if (!kraftOperatingUnderJointConsensusAny(state)) {
        return KRAFT_JOINT_END_NO_ROUND;
    }

    /* THE TEST HOOK'S GAP — exactly where the pre-fix defect lived: the
     * commit-advance producer had decided out here and had yet to
     * enter the decision below.  Armed, this driver DECLINES here and
     * appends nothing, so a single-threaded runner can let the tick
     * driver append the round's END first and then read this driver's
     * ALREADY_ENDED — the refusal as an oracle rather than a race.  A
     * decline and never a hold: both drivers are the state's owner's
     * acts, so nothing could run in a hold's shadow. */
    if (driver == KRAFT_JOINT_END_DRIVER_COMMIT_ADVANCE &&
        leaderJointEndDeclineActive_(state)) {
        return KRAFT_JOINT_END_DECLINED_BY_HOOK;
    }

    /* THE DECISION, whole, inside the owner act that appends.
     *
     * (1) Appending an END is the same act as closing the window: the
     *     append fires kraftRpcJointConsensusFold, which zeroes
     *     jointConsensusStartIndex and sets jointConsensusEndIndex
     *     before this act ends.  So reading jointConsensusStartIndex
     *     HERE is a proof about what every other producer can still do
     *     — and because BOTH drivers reach the append only through
     *     here, as acts of the one owner, the proof covers all of them.
     *     One producer, one owner, the decision inside.
     * (2) The log scan is the durable half of the same claim, covering
     *     a window index restored by replay rather than set by a live
     *     append.  An END physically present above the START means the
     *     round already has one, and this call must not add a second.
     *
     * LOCKING: the only lock taken beyond what the append itself takes
     * is logReadLock, a leaf, exactly as the control append below takes
     * it, so this adds no edge to the lock graph.  Both log probes take and
     * release logReadLock themselves, so neither is called holding it. */
    kraftJointEndOutcome outcome = KRAFT_JOINT_END_NO_ROUND;
    kvidxError startHeld = KVIDX_OK;
    kvidxError endHeld = KVIDX_ERROR_NOT_FOUND;
    const kraftRpcUniqueIndex startIdx = state->jointConsensusStartIndex;
    report.commitIndex = kraftStateCommitIndexRelaxed(state);
    report.roundStart = startIdx;
    if (!IS_LEADER(state->self)) {
        outcome = KRAFT_JOINT_END_NOT_LEADER;
    } else if (startIdx == 0) {
        /* An END phase standing with no window is THIS round already
         * ended — by the other driver, between our pre-screen and this
         * lock.  Both indices zero is the steady state. */
        outcome = state->jointConsensusEndIndex != 0
                      ? KRAFT_JOINT_END_ALREADY_ENDED
                      : KRAFT_JOINT_END_NO_ROUND;
        report.roundStart = state->jointConsensusEndRoundStart;
        report.endIndex = state->jointConsensusEndIndex;
    } else if (kraftStateCommitIndexRelaxed(state) < startIdx) {
        outcome = KRAFT_JOINT_END_START_UNCOMMITTED;
    } else if ((startHeld = kraftLogReadHoldsConfigStartAt(state, startIdx)) ==
               KVIDX_ERROR_NOT_FOUND) {
        /* The window names an index the log no longer holds — a
         * removal path left it orphaned, and the START arm's repair
         * owns that state.  There is no round here to end. */
        outcome = KRAFT_JOINT_END_NO_ROUND;
    } else if (startHeld != KVIDX_OK ||
               kvidxReadFailed(endHeld = kraftLogReadHoldsJointEndInRange(
                                   state, startIdx, 0, &report.endIndex))) {
        /* A PROBE WHOSE READ FAILED decides nothing: neither "no round"
         * nor "no END" may be read from a read never made, and
         * INV-JOINT-ONE-END's uniqueness proof needs the scan whole.
         * This attempt refuses with nothing appended; the next commit
         * advance or the embedder's tick re-drives it. */
        outcome = KRAFT_JOINT_END_UNREAD;
        LEADER_LOG(
            "JOINT_CONSENSUS_END for START %" PRIu64 " not decided: "
            "a log probe failed (%s) — the next commit advance or "
            "maintenance pass re-drives it",
            (uint64_t)startIdx,
            kvidxErrorString(startHeld != KVIDX_OK ? startHeld : endHeld));
    } else if (endHeld == KVIDX_OK) {
        /* The DURABLE half of the same claim: the round's END is
         * physically in the log while this node still holds the window
         * open — the shape the END apply's structural refusal leaves.
         * A LEVEL, so it re-declines on every pass, which is why the
         * line below prints once per round and the counter carries the
         * rate.  The probe names the END it found so that line can too. */
        outcome = KRAFT_JOINT_END_ALREADY_ENDED;
        report.endFoundInLog = true;
    } else {
        /* Through the control-append funnel, which owns the entry
         * buffer's release and makes one attempt.  A refused append is
         * SAFE to leave refused: the round is re-driven by the next
         * commit advance while the window holds, and by the maintenance
         * tick on a group that has no next commit advance; each driver
         * re-decides the round here, inside its own owner act. */
        flex *roundKey = jointEndRoundKeyEncode_(startIdx);
        outcome = KRAFT_JOINT_END_APPEND_REFUSED;
        if (roundKey) {
            if (kraftRpcLeaderAppendControlEntry(
                    state, KRAFT_STORAGE_CMD_JOINT_CONSENSUS_END, roundKey,
                    flexBytes(roundKey))) {
                outcome = KRAFT_JOINT_END_APPENDED;
                /* The index the funnel just minted, read while the lock
                 * still stands: the append moved the frontier to it. */
                report.endIndex = kraftNodeCurrentIndexRelaxed(state->self);
            }
            flexFree(roundKey);
        }
        if (outcome != KRAFT_JOINT_END_APPENDED) {
            LEADER_LOG("JOINT_CONSENSUS_END append refused at startIdx="
                       "%" PRIu64 "; the next commit advance or "
                       "maintenance pass re-drives it",
                       (uint64_t)startIdx);
        }
    }

    /* THE DECLINE'S LINE, printed ONCE PER ROUND from inside the lock
     * that decided it — the counter carries the rate, this names the
     * round.  Whichever driver arrived second says so, and names the
     * other as the producer that got there first, so a bundle's stderr
     * and its WAL-log dump agree on which round is being
     * discussed. */
    if (outcome == KRAFT_JOINT_END_ALREADY_ENDED) {
        report.declineAlreadyReported =
            state->jointEndDeclineReportedRound == report.roundStart;
        if (!report.declineAlreadyReported) {
            state->jointEndDeclineReportedRound = report.roundStart;
            const char *const self_driver =
                driver == KRAFT_JOINT_END_DRIVER_TICK ? "tick"
                                                      : "commit-advance";
            if (report.endFoundInLog) {
                /* The durable arm: the END stands in the log above a
                 * window this node still holds open — an END whose
                 * apply was structurally refused, or one learned by
                 * replay.  No producer is named because none is known;
                 * "the other driver" would blame a producer that may
                 * never have run on this node. */
                kraftLogLine(
                    "[KRAFT-MEMBERSHIP] JOINT_CONSENSUS_END for START %" PRIu64
                    " already stands in the log at %" PRIu64 " with the "
                    "window still open — the %s driver's re-drive declined "
                    "(joint_end.refused_already_ended_total)\n",
                    (uint64_t)report.roundStart, (uint64_t)report.endIndex,
                    self_driver);
            } else {
                kraftLogLine(
                    "[KRAFT-MEMBERSHIP] JOINT_CONSENSUS_END for START %" PRIu64
                    " already appended at %" PRIu64 " by the %s producer — "
                    "the %s driver's re-drive declined "
                    "(joint_end.refused_already_ended_total)\n",
                    (uint64_t)report.roundStart, (uint64_t)report.endIndex,
                    driver == KRAFT_JOINT_END_DRIVER_TICK ? "commit-advance"
                                                          : "tick",
                    self_driver);
            }
        }
    }
    if (out) {
        *out = report;
    }

    switch (outcome) {
    case KRAFT_JOINT_END_APPENDED:
        kraftNoteJointEndAppended(driver == KRAFT_JOINT_END_DRIVER_TICK);
        /* THE act that raises deferred cancels.  The append above fires
         * the joint-consensus apply hook for the END entry, and when
         * the new voter set excludes this node that hook steps the
         * leader down and REQUESTS a transfer cancel mid-append.
         * Draining here, immediately past the append, keeps the
         * step-down's effect synchronous; the drain is total.  A
         * deferral cannot let a deposed leader invite an election:
         * BECOME(FOLLOWER) ran before the request was raised, and every
         * TimeoutNow emitter sits below the stint-stale test. */
        (void)kraftTransferLeadershipCancelDrain(state);
        break;
    case KRAFT_JOINT_END_ALREADY_ENDED:
        kraftNoteJointEndRefusedAlreadyEnded();
        break;
    case KRAFT_JOINT_END_NOT_LEADER:
    case KRAFT_JOINT_END_NO_ROUND:
    case KRAFT_JOINT_END_START_UNCOMMITTED:
    case KRAFT_JOINT_END_UNREAD:
    case KRAFT_JOINT_END_APPEND_REFUSED:
    case KRAFT_JOINT_END_DECLINED_BY_HOOK:
        /* Nothing owed (the first three), a refusal its own line named
         * and the next drive re-reads (UNREAD), already counted by the
         * append funnel's own refusal classes (APPEND_REFUSED), or a
         * test level that decided nothing (DECLINED_BY_HOOK). */
        break;
    }
    return outcome;
}

static void processAppendEntriesOk(kraftState *state, kraftRpc *rpc) {
    /* rpc->previousIndex is the HIGHEST index on rpc->src resulting from the
     * most recent AppendEntries RPC it received. */
    LEADER_LOG(
        "recv OK leader=%" PRIu64 " src=%" PRIu64 " rpc->term=%" PRIu64
        " self_term=%" PRIu64 " prevIdx=%" PRIu64 " src->matchIdx=%" PRIu64
        " src->nextIdx=%" PRIu64 " self_currentIdx=%" PRIu64
        " commitIdx=%" PRIu64,
        (uint64_t)state->self->nodeId,
        rpc->src ? (uint64_t)rpc->src->nodeId : 0, (uint64_t)rpc->term,
        (uint64_t)kraftNodeTermRelaxed(state->self),
        (uint64_t)rpc->previousIndex,
        rpc->src ? (uint64_t)rpc->src->consensus.leaderData.matchIndex : 0,
        rpc->src ? (uint64_t)rpc->src->consensus.leaderData.nextIndex : 0,
        (uint64_t)kraftNodeCurrentIndexRelaxed(state->self),
        (uint64_t)kraftStateCommitIndexRelaxed(state));

    /* THE TERM EXIT (leaderReplyTermIsCurrent_): a reply of an earlier
     * stint must never move matchIndex — a stale match could let this
     * leader commit an entry no majority of THIS term replicated. */
    if (!leaderReplyTermIsCurrent_(state, rpc)) {
        return;
    }

    /* THE PER-PEER RECORD BOUND, checked on the record this handler is
     * about to act on.
     *
     * `matchIndex <= currentIndex` and `nextIndex <= currentIndex + 1`
     * hold for THIS state by construction: both fields are written only
     * from replies to sends this state made, and this state never sent
     * an index it does not hold.  A record outside the bound was
     * therefore written by a DIFFERENT state through an aliased node
     * object (an embedder running one raft per shard whose receive demux
     * credited a per-group reply to the singleton's object for that
     * sender).  The term guard above cannot catch it — the aliasing
     * states run the same term.
     *
     * What it costs while it stands: the send path reads `nextIndex`,
     * finds it past this log's end, and ships that peer empty heartbeats
     * for the life of the leadership while the peer is starved of every
     * entry.
     *
     * CLAMP to the reply's OWN facts.  The reply names the highest index
     * this peer confirmed against THIS state, so `previousIndex` is a
     * position this state can vouch for; adopting it makes the poison
     * transient (the next reply heals the record) instead of permanent.
     * The normal handling below then runs on a record inside the bound —
     * including the leaderMaxIndex cap and the same-chain proof, which
     * decide what is actually credited. */
    /* ACQUIRE, and ONE load for the whole clamp.  This reply handler and
     * the mint that moves this level are both acts of the state's owner,
     * so the load reads this thread's own write; the acquire is the form
     * every off-owner reader of the level uses, and one load states the
     * clamp against one frontier. */
    const kraftRpcUniqueIndex selfCurrentIndex =
        kraftNodeCurrentIndexAcquire(state->self);
    if (rpc->src &&
        (rpc->src->consensus.leaderData.matchIndex > selfCurrentIndex ||
         rpc->src->consensus.leaderData.nextIndex > selfCurrentIndex + 1)) {
        kraftNotePeerRecordOutOfRange();
        LEADER_LOG("PEER RECORD OUT OF RANGE src=%" PRIu64 " matchIdx=%" PRIu64
                   " nextIdx=%" PRIu64 " self_currentIdx=%" PRIu64
                   " — written by another state; clamping to "
                   "prevIdx=%" PRIu64,
                   (uint64_t)rpc->src->nodeId,
                   (uint64_t)rpc->src->consensus.leaderData.matchIndex,
                   (uint64_t)rpc->src->consensus.leaderData.nextIndex,
                   (uint64_t)selfCurrentIndex, (uint64_t)rpc->previousIndex);
        rpc->src->consensus.leaderData.matchIndex = rpc->previousIndex;
        rpc->src->consensus.leaderData.nextIndex = rpc->previousIndex + 1;
    }

    /* AN OK NAMING INDEX 0 WHILE THE RECORD STANDS ABOVE 0 — COUNTED,
     * AND BELIEVED (corrected after the rail read 22 on a healthy 5-node
     * drain).
     *
     * WHAT THE FIELD CARRIES.  An AE-OK's `previousIndex` is the MATCH
     * POINT the follower confirmed, never its own log end: for an
     * entry-bearing frame it is the last index it appended, and for a
     * heartbeat it is THE LEADER'S OWN SENT prevIdx echoed back
     * (`rpcFollower.c`'s reply arm takes `matchIndex =
     * rpc->previousIndex`, and `kraftRpcReplyAppendEntriesOK` puts that
     * in `reply.previousIndex`).  A zero therefore says "the frame I
     * answered asserted no prefix" — a fact about the FRAME, not about
     * the follower's log.
     *
     * WHY IT IS NOT THE TRUNCATION SIGNATURE, proved rather than
     * assumed.  A truncated follower does not answer OK at all: its
     * §5.3 gate rejects every prev>0 frame with IDX_TERM_MISMATCH.  This
     * leader emits prev=0 only from the heartbeat arm when
     * `nextIndex <= 1` (rpc.c's empty-AE customisation; a `kvidxReadPrev`
     * miss above 1 DROPS the frame rather than zeroing it) or from a
     * catch-up whose first entry is index 1 — which carries ENTRIES and
     * is answered with the last appended index, never 0 — and never
     * from an empty batch, which is now refused outright.  Meanwhile the
     * MISMATCH walk-back lowers `nextIndex` and `matchIndex` TOGETHER,
     * so by the time `nextIndex` reaches 1 the record is already 0.
     * Hence at the instant a prev=0 frame is SENT the record is 0, and
     * the only way it stands above 0 when the REPLY lands is that a
     * later ack advanced it in between — an in-flight heartbeat OK from
     * a stint that legitimately began at matchIndex 0, which every
     * churning group produces.  The rest of the population is the
     * follower's own defensive `(0, 0)` fallbacks in `rpcFollower.c`,
     * which report a storage anomaly ON THE FOLLOWER.
     *
     * SO THE ECHO STAMP IS NOT WITHHELD, and withholding it was this
     * change's own regression: a prev=0 heartbeat OK is a real
     * current-term AppendEntries this peer really processed, which is
     * the whole of what §6.4 confirmation needs — a read is served at
     * the leader's commitIndex, whose safety rests on CONTACT, not on
     * the answering peer's log position — so suppressing it starves
     * readIndex exactly while a stint is fresh, which is the very class
     * of liveness wedge this work exists to remove.
     *
     * INFORMATIONAL, therefore, not a rail.  It stays counted because
     * the number is worth seeing (a leader whose record and whose own
     * frames disagree at a high rate is a leader whose peers are
     * churning), and because a SOUND rail for the follower-anomaly
     * class would need per-peer memory of the last prev=0 send stamp —
     * a different rail for a different class, not added on
     * speculation. */
    const bool ackPrevZeroBelowRecord =
        rpc->src && rpc->previousIndex == 0 &&
        atomic_load_explicit(&rpc->src->consensus.leaderData.matchIndex,
                             memory_order_relaxed) > 0;
    if (ackPrevZeroBelowRecord) {
        kraftNoteAckPrevZeroBelowRecord();
        LEADER_LOG("ack prev=0 with the record above 0 src=%" PRIu64
                   " matchIdx=%" PRIu64
                   " — an in-flight OK answering a frame sent while the "
                   "record was 0; counted and believed",
                   (uint64_t)rpc->src->nodeId,
                   (uint64_t)rpc->src->consensus.leaderData.matchIndex);
    }

    /* ReadIndex freshness accounting: this AE-OK survived the stale-term
     * guard, so rpc->term == our term — the peer recognises THIS leader at
     * THIS term.  Count it as a per-peer acknowledgement; a readIndex round
     * confirms only once this peer's appendAckTotal outruns its arm-time
     * appendSendTotal snapshot (kraftReadIndexProcess), which cannot happen
     * for a partitioned/superseded leader that receives no such acks. */
    if (rpc->src) {
        rpc->src->consensus.leaderData.appendAckTotal++;
        /* Send-identity echo: the OK reply carries the request AE's
         * send stamp in its timestamp field.  Record the highest —
         * this is the readIndex freshness truth (peer processed the
         * identified send), immune to lost-send drift.  Guarded
         * behind the stale-term check above, so only current-term
         * acknowledgements advance it.
         *
         * EVERY current-term OK advances it, the prev=0 class included:
         * confirmation is a statement about CONTACT at this term — the
         * peer processed the AppendEntries this stamp identifies — and
         * the index that frame asserted has nothing to do with it.  The
         * counted class above is judged, never suppressed; the argument
         * is stated there. */
        if (rpc->timestamp >
            rpc->src->consensus.leaderData.lastEchoedSendStamp) {
            rpc->src->consensus.leaderData.lastEchoedSendStamp = rpc->timestamp;
        }
    }

    /* ── INV-CATCHUP-BOUNDED-REPAIR: RETIRE THE OUTSTANDING BATCH ───
     *
     * HERE — before the same-chain proof, before the cap, before the
     * advance guard — because retirement asks a DIFFERENT question from
     * any of them.  Theirs is "may this leader BELIEVE what the peer
     * reports"; this one is "has the peer ANSWERED the batch", and a
     * reply this leader declines to believe is an answer all the same:
     * one round trip has completed and the next bounded batch is owed.
     *
     * THE ECHO IS THE TEST (leaderCatchupReplyAnswersBatch_; the contract
     * is at `catchupInFlightSinceMs` in kraft.h).  An OK echoing the
     * batch's own send stamp is the batch's answer, whatever position it
     * names: above From an advance, at From a decline, below From the
     * follower's defensive (0, 0) report, which retires with no hold.  An
     * OK echoing a LATER stamp answers a frame queued behind the batch on
     * the one FIFO link, so the batch or its answer was LOST: it is
     * retired and the drive held for one frame of cadence
     * (`catchupLostAtMs`), never re-admitted by a reply — a peer that
     * loses its batches' answers still answers every read round's
     * broadcast.  An OK echoing an EARLIER stamp answers a frame queued
     * AHEAD of the batch (the heartbeat a beat broadcasts before its
     * drain ships names the batch's own From) and retires nothing.
     *
     * A DECLINE IS ANSWERED, AND DOES NOT RE-RAISE THE DRIVE.  The batch's
     * own answer at exactly its From took nothing; re-raising the drive
     * on it would ship the same prefix again on the next act — per write
     * once every write's broadcast drives the peers it skips.  It stamps
     * the resume beat instead (`catchupResumeBeat`, kraft.h), and raises
     * no flag below.  Not for a reply announcing the apply window full:
     * that arm has its own exact resume edge, the frame that clears the
     * announcement.  The RAW `rpc->previousIndex` is compared, never the
     * capped one: the cap is about what may be believed. */
    bool declinedBatch = false;
    if (leaderCatchupReplyAnswersBatch_(rpc)) {
        kraftNode *const src = rpc->src;
        const uint64_t batchStamp =
            src->consensus.leaderData.catchupInFlightSendStamp;
        const uint64_t from = src->consensus.leaderData.catchupInFlightFrom;
        const bool own = (uint64_t)rpc->timestamp == batchStamp;
        declinedBatch = own && (uint64_t)rpc->previousIndex == from &&
                        !leaderPeerWithholdsAppends_(src);
        leaderCatchupRetireInFlight_(src);
        if (declinedBatch) {
            src->consensus.leaderData.catchupResumeBeat =
                state->cadenceBeats + 1;
            /* A DECLINED BATCH RE-ANCHORS THE RECORD AT ITS START
             * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): a batch
             * that reached the frontier moved the record to its end
             * when it shipped; the peer took none of it, so the frames
             * sent behind it are anchored above what the peer holds and
             * the record returns to From + 1 — one walk the next frame's
             * refusal would otherwise perform. */
            if ((kraftRpcUniqueIndex)(from + 1) <
                src->consensus.leaderData.nextIndex) {
                src->consensus.leaderData.nextIndex =
                    (kraftRpcUniqueIndex)(from + 1);
            }
        } else if (!own) {
            src->consensus.leaderData.catchupLostAtMs =
                kraftStateStampMs(state);
            src->consensus.leaderData.catchupLostBeat = state->cadenceBeats;
            LEADER_LOG("batch lost on its link src=%" PRIu64 " from=%" PRIu64
                       " batch_stamp=%" PRIu64 " echoed=%" PRIu64
                       " — a later frame was answered first; held one frame "
                       "of cadence",
                       (uint64_t)src->nodeId, from, batchStamp,
                       (uint64_t)rpc->timestamp);
        }
    }
    /* THE PEER'S NEXT REPLY RELEASES THE DECLINE'S HOLD, and only that
     * one (a LOST hold is released by the cadence alone).  Any OK that is
     * not itself a decline — advancing or not — is the peer answering
     * after it judged its log again, so it re-admits ONE drive: the flag
     * raise below fires for a peer still behind, and the next drive
     * ships.  A second decline holds again.  Never a beat alone: every
     * heartbeat pass, an inline one included, re-arms the heartbeat
     * timer, so an act that beats faster than the interval (a transfer's
     * re-drive) would hold a beat-released peer for as long as it runs. */
    if (rpc->src && !declinedBatch &&
        rpc->src->consensus.leaderData.catchupResumeBeat != 0) {
        rpc->src->consensus.leaderData.catchupResumeBeat = 0;
    }

    /* CRITICAL FIX: matchIndex can NEVER exceed the leader's log length.
     * A follower may report entries from a PREVIOUS leader. We can only count
     * entries that THIS leader has in its log. If a follower reports
     * previousIndex=51 but the leader only has 10 entries, we cannot trust
     * that those entries match - they came from a different leader.
     *
     * This bug caused Leader Completeness violations: a newly elected leader
     * would accept high matchIndex values from followers who had entries from
     * previous leaders, then incorrectly commit entries it never replicated. */
    /* ACQUIRE: THE Leader Completeness cap, read on the owner (the reply
     * arms run in its frame run) against the level's RELEASE restatement. */
    kraftRpcUniqueIndex leaderMaxIndex =
        kraftNodeCurrentIndexAcquire(state->self);
    kraftRpcUniqueIndex effectivePreviousIndex = rpc->previousIndex;
    if (effectivePreviousIndex > leaderMaxIndex) {
        D("Capping follower's reported index: follower has %" PRIu64
          " but leader only has %" PRIu64,
          effectivePreviousIndex, leaderMaxIndex);
        effectivePreviousIndex = leaderMaxIndex;
    }

    /* SAME-CHAIN PROOF (position binding).  The reply's (matchIndex,
     * matchTerm, digest) — carried in previousIndex / previousTerm /
     * previousDigest — names the exact POSITION the follower confirmed.
     * Counting the INDEX alone lets a follower sitting on a DIFFERENT
     * chain of equal length register as "replicated my entry": the cap
     * above even converts a foreign longer chain into a full-length
     * match.  A false matchIndex feeds the majority walk and commits
     * entries that exist on no quorum of THIS chain — measured as acked
     * writes surviving only in a killed partition's logs while the
     * survivors' chain holds different entries at the same indexes.  An
     * equal pair AND an equal chain digest is an identical prefix (the
     * digest folds every entry below the index, whatever premise broke),
     * so an ack counts only when OUR log holds the reported position
     * (kraftLogPositionLocked, PD-4): the pair alone is not enough, since
     * two leaders of one term leave one pair over two prefixes and the
     * false ack can be the vote that commits an index on no majority of
     * its true holders.  Anything unverifiable (capped follower-ahead
     * replies, a position below this log's own CUT bound, where it holds
     * no digest) is treated as BEHIND — the ordinary logMatch-reject +
     * catchup machinery then repairs the follower instead of the leader
     * trusting it. */
    bool sameChain = false;
    kraftLogPositionVerdict position = KRAFT_LOG_POSITION_NOT_HELD;
    if (effectivePreviousIndex == 0) {
        sameChain = true; /* empty prefix trivially matches */
    } else if (effectivePreviousIndex == rpc->previousIndex) {
        /* The body, or this log's CUT bound: a follower whose own cut
         * stands at this leader's bound reports exactly that position. */
        pthread_mutex_lock(&state->logReadLock);
        position =
            kraftLogPositionLocked(state, effectivePreviousIndex,
                                   rpc->previousTerm, rpc->previousDigest);
        pthread_mutex_unlock(&state->logReadLock);
        /* PAIR_ONLY (a digest unstated on either side) credits by the pair
         * alone, the reading this ack had before the verdict split. */
        sameChain = position == KRAFT_LOG_POSITION_HELD ||
                    position == KRAFT_LOG_POSITION_PAIR_ONLY;
    }
    if (position == KRAFT_LOG_POSITION_UNREAD) {
        /* This log's own position could not be read: the ack is neither
         * verified nor refuted, so it is declined with no state change —
         * no credit, no re-anchor, no not-same-chain count.  The peer's
         * next answer is judged afresh. */
        return;
    }
    if (position == KRAFT_LOG_POSITION_DIGEST_DIFFERS && rpc->src) {
        /* A POSITION THIS LOG STATES BY ITS PAIR, OVER ANOTHER PREFIX:
         * absorbed like every unverifiable ack, and the peer
         * RE-ANCHORED there — nextIndex = reported + 1, matchIndex unmoved
         * — so this leader's next frame to it names exactly that index as
         * its previous position, which the follower's gate compares by
         * digest (its CUT arm when the index is its bound) and HOLDS on.
         * Absorbing with the next index unmoved would let the next beat
         * anchor at the same lower prev, draw the same OK, and idle the
         * group in a silent livelock over the other lineage's bytes.
         * Unreachable on a healthy group (PD-2). */
        kraftNoteAckRejectedNotSameChain();
        rpc->src->consensus.leaderData.nextIndex = effectivePreviousIndex + 1;
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": an OK from node %" PRIu64 " names (%" PRIu64 ",%" PRIu64
                     ") with chain digest %016" PRIx64
                     " where this log's is another — the two prefixes "
                     "differ at or below it; the peer is re-anchored there "
                     "(nextIndex %" PRIu64 "), its match point unmoved\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)rpc->src->nodeId,
                     (uint64_t)effectivePreviousIndex,
                     (uint64_t)rpc->previousTerm, rpc->previousDigest,
                     (uint64_t)(effectivePreviousIndex + 1));
        return;
    }
    if (!sameChain) {
        /* An AppendEntries OK ABSORBED: a real response from a real peer,
         * discarded in full.  That is correct — an ack we cannot verify
         * against our own log must never feed the commit majority walk —
         * but its only trace was a compile-time-gated debug line, so a
         * follower stuck on a foreign chain could ack forever while the
         * leader silently ignored every ack and the group merely looked
         * slow.  Counted: unbounded growth here means the catchup
         * machinery is not repairing that follower. */
        kraftNoteAckRejectedNotSameChain();
        LEADER_LOG("ack NOT same-chain: follower reports (%" PRIu64 ", %" PRIu64
                   ") — treating as behind, no "
                   "matchIndex/nextIndex advance",
                   (uint64_t)rpc->previousIndex, (uint64_t)rpc->previousTerm);
        return;
    }

    /* THE STORE-VISIBLE RECORD, credited HERE — past the stale-term
     * guard and the same-chain proof, which license believing this
     * peer about the prefix through `effectivePreviousIndex`, and
     * BEFORE the nextIndex-forward test below, which an OK repeating an
     * already-known match point fails: a heartbeat OK that moved no
     * index is exactly how a follower reports that an entry it logged
     * long ago has now reached its store.  Bounded by the match point
     * (a peer cannot have visible what it has not confirmed logging on
     * THIS chain) and monotone per peer; reset with the record by every
     * seed of it (kraftLeaderPeerRecordSeed). */
    if (rpc->src) {
        kraftRpcUniqueIndex visible = rpc->visibleIndex;
        if (visible > effectivePreviousIndex) {
            visible = effectivePreviousIndex;
        }
        if (visible >
            atomic_load_explicit(&rpc->src->consensus.leaderData.visibleIndex,
                                 memory_order_relaxed)) {
            atomic_store_explicit(&rpc->src->consensus.leaderData.visibleIndex,
                                  visible, memory_order_release);
            if (state->internals.data.notify_visible_advanced) {
                state->internals.data.notify_visible_advanced(
                    state, rpc->src->nodeId, visible);
            }
        }
    }

    /* CRITICAL FIX: Only update nextIndex if moving forward.
     * Prevents stale replies from overwriting catchup adjustments.
     * When catchup sets nextIndex back to retry earlier entries, we must not
     * let delayed successful replies advance it incorrectly. */

    /* `rpc->src`'s LIFETIME, stated here because this block is where it
     * is at its longest.  Everything below WRITES through that pointer
     * — the two leaderData indexes — and then reads `->nodeId` again
     * for the match-advanced notify.  The node it names may be a voter,
     * a learner or a joint-NEW joiner, and a member a round removes is
     * released by another thread while this runs.
     *
     * What makes every one of those accesses legal is NOT a lock held
     * here.  It is that the embedder brackets the WHOLE
     * inbound-frame handler in the resolved state's node-reader gate
     * (kraftStateNodeReadersEnter/Exit), so the release funnel parks
     * the node instead of freeing it and the drain cannot free it
     * while this frame is in flight —
     * INV-KRAFT-NODE-RELEASE-FOLLOWS-ITS-READERS, contract at
     * kraftStateDrainNodeGraveyard in kraft.h.
     *
     * A FUTURE CALLER OF THIS MIRROR FROM OUTSIDE THAT HANDLER OWES
     * THE GATE.  The coverage below is deliberate, not incidental. */
    /* THE LAGGING VOTER's evidence, taken where its match point moves: a
     * peer whose entries reached it AFTER the commit that covers them
     * (a catch-up batch shipped with an older `leaderCommit`) learns
     * that commit from nothing it has received.  Read again below, after
     * this reply's own commit decision. */
    bool matchAdvanced = false;
    kraftRpcUniqueIndex matchFrom = 0;
    kraftRpcUniqueIndex commitAtMatch = 0;
    /* THE MATCH ADVANCES ON THE POSITION PROOF ALONE
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): a same-chain-proven
     * OK at p proves the peer holds this chain through p whatever frame
     * carried it and wherever the send-side record stands — the record
     * rides ahead of the acknowledgements by every frame in flight, so
     * most OKs of a stream name a position below it.  Monotone: an OK
     * never retreats the match.  This advance was nested under the
     * next-index test, from before the position proof existed; the proof
     * is what makes an OK believable.  An OK judged after a restart reset
     * is the successor's own answer (kraftLeaderPeerRecordSeed states the
     * transport order that makes it so), so it is believed the same way. */
    if (effectivePreviousIndex > rpc->src->consensus.leaderData.matchIndex) {
        matchAdvanced = true;
        matchFrom = rpc->src->consensus.leaderData.matchIndex;
        commitAtMatch = kraftStateCommitIndexRelaxed(state);
        rpc->src->consensus.leaderData.matchIndex = effectivePreviousIndex;
        D("Updated matchIndex for node %p to: %" PRIu64, (void *)rpc->src,
          effectivePreviousIndex);
        /* Wake edge for embedder waiters parked on "every voter has
         * replicated through N".  Fired AFTER the advance is
         * written, so a waiter woken here re-reads a voter set that
         * already includes it; embedders that install nothing pay
         * one predictable branch. */
        if (state->internals.data.notify_match_advanced) {
            state->internals.data.notify_match_advanced(state, rpc->src->nodeId,
                                                        effectivePreviousIndex);
        }
    }
    /* THE RECORD: forward on an OK above it (a batch's answer, a
     * reconnect's first OK); RE-ANCHORED to max(match, reported) + 1 by a
     * FLAGGED non-advancing OK — a peer that announces its apply window
     * full or its participation PAUSED answered a frame it will not take
     * with the position it holds, so the first frame after it is
     * anchored where the peer is: never above (the refusal burst a stale
     * record would draw) and never at or below the proven match (a
     * stream-switch reorder cannot pull it there).  After the re-anchor and
     * not-same-chain exits above. */
    const kraftRpcUniqueIndex newNextIndex = effectivePreviousIndex + 1;
    const bool flaggedWithhold =
        (rpc->flags & (KRAFT_RPC_FLAG_APPLY_WINDOW_FULL |
                       KRAFT_RPC_FLAG_PARTICIPATION_PAUSED)) != 0;
    if (newNextIndex > rpc->src->consensus.leaderData.nextIndex) {
        rpc->src->consensus.leaderData.nextIndex = newNextIndex;
        D("Updated nextIndex for node %p to: %" PRIu64 " (was %" PRIu64 ")",
          (void *)rpc->src, newNextIndex, effectivePreviousIndex);
    } else if (flaggedWithhold && !matchAdvanced) {
        const kraftRpcUniqueIndex match =
            rpc->src->consensus.leaderData.matchIndex;
        const kraftRpcUniqueIndex anchor =
            (match > effectivePreviousIndex ? match : effectivePreviousIndex) +
            1;
        if (anchor < rpc->src->consensus.leaderData.nextIndex) {
            rpc->src->consensus.leaderData.nextIndex = anchor;
        }
    } else if (!matchAdvanced) {
        /* AN OK THAT MOVED NEITHER: a position at or below the match under
         * a record at or above it — two cases: a heartbeat restating a
         * known match point, or a duplicate answer of a pipelined frame.
         * Counted so the send/ack ratio stays readable: a peer whose
         * `append_send_total` outruns its `append_ack_total` is either
         * losing frames or landing them all here, and those are different
         * defects.  Informational. */
        kraftNoteAckIgnoredStale();
        D("OK moved neither for node %p: reported=%" PRIu64 " match=%" PRIu64
          " next=%" PRIu64,
          (void *)rpc->src, (uint64_t)effectivePreviousIndex,
          (uint64_t)rpc->src->consensus.leaderData.matchIndex,
          (uint64_t)rpc->src->consensus.leaderData.nextIndex);
    }

    /* AN ARMED INSTALL'S LOSS, judged on this OK (leaderInstallLostOnLink_),
     * AFTER the record moved and before the commit verdict, so the drive
     * reads the advanced record: an OK naming a position this log holds at
     * or past its bound (a landed install whose INSTALL_OK was lost
     * answers exactly that) leaves the peer entries-fed, and the drive
     * ships no install.  An OK naming no floor, so the drive is this arm's
     * own.  The exits above (stale term, re-anchor, not same chain) judge
     * nothing; the next reply does. */
    if (leaderInstallLostOnLink_(state, rpc)) {
        leaderInstallDriveNow_(state, rpc->src);
    }
    /* A SHIP IN THE SLOT reads this reply's extent: what the peer holds,
     * and, on a reply stamped after the last range, what it lost. */
    leaderShipJudgeReply_(state, rpc);

    /* THE DRIVE'S FLAG, RAISED ONLY FOR ENTRIES NEVER SENT
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES).  The record rides
     * the sends, so after this reply's own record update `nextIndex`
     * names the first entry this peer was NOT sent; a peer whose record
     * stands at the frontier + 1 has every entry in flight or proven and
     * is owed nothing.  Under writers that is every pipelined peer after
     * every write — and a flag raised on the match alone, as this arm
     * did, shipped each of them a duplicate of its in-flight window at
     * every drive (the beat, every readIndex round, every transfer
     * re-drive).  The record names unsent entries after a stopped-short
     * batch's advance, after a window's or a pause's clearing frame
     * re-anchored it, for an empty follower answering prev 0 (record 1),
     * and after a walk; the LOST release and the resume beat are the
     * drive's own evidence.  Two classes this flag no longer reaches,
     * named: the follower's defensive (0, 0) answer while the record
     * stands at the tail + 1 (it passes the log-match gate and is never
     * refused, so no rule repairs it — a frozen match, counted on
     * kraft_ack_prev_zero_below_record_total once the match is above 0),
     * and a peer whose frames were lost in a quiet period while the
     * leader's own prev-lookup miss dropped its heartbeat
     * (kraft_heartbeat_prev_lookup_miss_total) — repaired by the next
     * write's refusal.
     *
     * This MUST run BEFORE the commit-advance early-return below: a
     * reply naming index 0 bails out of the commit math, and the flag an
     * empty follower earns would be gated out with it.
     *
     * A PEER THAT WITHHOLDS APPENDS (its apply window full or its
     * participation PAUSED, leaderPeerWithholdsAppends_) is owed no
     * batch: it would withhold it.  Its first frame that clears the
     * announcement re-raises the drive here, so resumption rides that
     * frame — no clock.  A reply that DECLINED the outstanding batch
     * raises nothing either (the retirement above stamped its resume
     * beat).  ACQUIRE on the record: the write path advances it release
     * on every send. */
    if (rpc->src && !declinedBatch && !leaderPeerWithholdsAppends_(rpc->src) &&
        atomic_load_explicit(&rpc->src->consensus.leaderData.nextIndex,
                             memory_order_acquire) <=
            kraftNodeCurrentIndexAcquire(state->self)) {
        /* FLAG, never encode here: a reply handler that encoded a batch
         * held the thread that receives frames long enough to starve the
         * higher-term RPCs that depose a stale leader.  The next drive
         * ships it — the broadcast of the next write that skips this
         * peer, or the heartbeat's drain — one bounded batch, one
         * outstanding. */
        atomic_store_explicit(&rpc->src->consensus.leaderData.catchupPending,
                              true, memory_order_release);
    }

    /* CHECK:
     * "If there exists an N such that
     *   N > commitIndex,
     *   a majority of matchIndex[i] ≥ N, and
     *   log[N].term == currentTerm:
     * set commitIndex = N (§5.3, §5.4)." */
    kraftRpcUniqueIndex N = effectivePreviousIndex;

    /* An OK whose effective match is index 0 — the stranded follower
     * reporting an empty log — names NO ENTRY: there is nothing here to
     * take a commit verdict on, and the catch-up backstop above has
     * already acted on the one thing this reply does say.  (Ending here
     * rather than falling through is the behaviour this function has
     * always had for an unreadable index; index 0 is the only such
     * index reachable, because the same-chain proof above verified the
     * reported entry exists in OUR log for every N > 0 it admits.) */
    if (N == 0) {
        D("WARNING: Could not retrieve term for index %" PRIu64, N);
        return;
    }

    D("Our commit index: %" PRIu64 "; against N: %" PRIu64 "",
      kraftStateCommitIndexRelaxed(state), N);
    if (N > kraftStateCommitIndexRelaxed(state)) {
        /* "The leader decides when it is safe to apply a log entry to
         * the state machines; such an entry is called committed.
         * Raft guarantees committed entries are durable and will
         * eventually be executed by all of the available state machines.
         * A log entry is committed once the leader that created the entry
         * has replicated it on a majority of the servers
         * This also commits all preceding entries in the leader’s log,
         * including entries created by previous leaders."
         *
         * The §5.4.2 test that used to be written out here — read
         * log[N].term (never the term the FOLLOWER reported) and
         * compare it to ours — now lives inside the guarded advance,
         * which every commit driver in this file shares.  The read
         * happens once, there. */
        { /* scope for the verdict */
            const kraftCommitVerdict verdict =
                commitAdvanceGuarded(state, N, /*apply_inline*/ true);
            if (verdict == KRAFT_COMMIT_VERDICT_ENTRY_UNREADABLE) {
                /* Our own log lost the entry the same-chain proof just
                 * matched (a suffix truncated underneath us).  Nothing
                 * below this point is about anything else. */
                D("WARNING: Could not retrieve term for index %" PRIu64, N);
                return;
            }
            bool committed = verdict == KRAFT_COMMIT_VERDICT_COMMITTABLE;

            /* "Once C{old,new} has been committed ... it is now safe for the
             * leader to create a log entry describing Cnew and replicate it
             * to the cluster." */
            LEADER_LOG(
                "post-commit N=%" PRIu64 " commitIndex=%" PRIu64
                " ouOldNew=%d ouNew=%d startIdx=%" PRIu64 " endIdx=%" PRIu64,
                (uint64_t)N, (uint64_t)kraftStateCommitIndexRelaxed(state),
                kraftOperatingUnderJointConsensusOldNew(state),
                kraftOperatingUnderJointConsensusNew(state),
                (uint64_t)state->jointConsensusStartIndex,
                (uint64_t)state->jointConsensusEndIndex);
            /* TEMP: dump per-node matchIndex when stuck in joint
             * consensus, so we can see WHY the join quorum isn't
             * advancing.  Fires on EVERY AE response while joint. */
            if (kraftOperatingUnderJointConsensusOldNew(state)) {
                KRAFT_MEMBERSHIP_HOLD(jHold, state);
                kraftQuorumViewRun jRuns[2];
                const uint32_t jRunCount =
                    kraftQuorumViewSets(jHold.view, jRuns);
                LEADER_LOG("  runs=%" PRIu32 " OLD count=%" PRIu32
                           " NEW count=%" PRIu32,
                           jRunCount, jRuns[0].count, jRuns[1].count);
                for (uint32_t s = 0; s < jRunCount; s++) {
                    for (uint32_t i = 0; i < jRuns[s].count; i++) {
                        const kraftMembershipMember *row = &jRuns[s].rows[i];
                        const kraftNode *nn =
                            kraftMembershipRowNode(&jHold, row);
                        LEADER_LOG(
                            "  %s[%" PRIu32 "]: nodeId=%" PRIu64
                            " mIdx=%" PRIu64 " self=%d live=%d",
                            s == 0 ? "OLD" : "NEW", i, (uint64_t)row->nodeId,
                            nn ? (uint64_t)nn->consensus.leaderData.matchIndex
                               : (uint64_t)0,
                            row->isSelf, nn != NULL);
                        (void)nn; /* the log macro compiles out with
                                   * KRAFT_LEADER_DEBUG off */
                    }
                }
            }
            /* THE COMMIT-ADVANCE DRIVER of the ONE joint-END producer.
             * What stands here is a HINT and nothing more — it keeps a
             * commit advance that has nothing to do with membership out
             * of the drive.  The decision (is a round open, is its
             * START committed, does the log already hold its END) is
             * made inside kraftLeaderJointEndDrive, in the act that
             * appends, because a gate read here and acted on
             * there is exactly how a SECOND END used to be appended for
             * a round the maintenance tick had already closed.  The END's
             * broadcast drives every peer it skips as behind
             * (INV-BEHIND-REPAIRED-BY-ITS-ACT), so this reply arm can ship
             * one slot-gated batch per such peer through it; the arm
             * itself still only flags. */
            if (committed && kraftOperatingUnderJointConsensusOldNew(state)) {
                LEADER_LOG("driving JOINT_CONSENSUS_END from the commit "
                           "advance");
                (void)kraftLeaderJointEndDrive(
                    state, KRAFT_JOINT_END_DRIVER_COMMIT_ADVANCE, NULL);
            }
            /* NO second arm for the END's own commit.  The OLD<-NEW swap
             * and the round's irrevocable effects ride the COMMIT FUNNEL
             * — kraftUpdateCommitIndex -> kraftRpcConfigUndoDiscard-
             * Committed — which the guarded advance above has already
             * driven by the time control reaches here, and which every
             * role shares (a follower learns the same commit through
             * leaderCommit).  A role-local finalize here would be a
             * second authority for one transition. */
        }
    }

    /* THE LAGGING MEMBER'S NOTICE.  This reply lifted the peer's match
     * point from below a commit this leader had already taken, so the
     * frames that carried those entries predate that commit and the peer
     * holds entries it does not know are committed.  When this reply's
     * own commit decision advanced, the fan-out already reached the peer
     * (its match point, just recorded, exceeds the commit before that
     * advance); otherwise this peer alone is owed the notice, anchored at
     * the match point it just proved and carrying no commit above it.  A
     * voter or a learner, at every level. */
    if (matchAdvanced && matchFrom < commitAtMatch &&
        kraftStateCommitIndexRelaxed(state) == commitAtMatch) {
        (void)kraftRpcLeaderSendCommitNotice(state, rpc->src);
    }

    /* ReadIndex protocol (Raft thesis §6.4): every AE-OK from a
     * follower is a leadership confirmation.  Process pending
     * ReadIndex requests so reads waiting for quorum acknowledgment
     * can advance to CONFIRMED state and be served. */
    if (state->config.enableReadIndex) {
        kraftReadIndexProcess(state);
        /* Flush any forwarded readIndex requests whose index just confirmed
         * (Raft §6.4 follower-forwarded reads): reply the committed index to
         * the original requester. */
        kraftReadIndexForwardDrain(state);
        /* THE ANSWER OPENS THE NEXT BATCH: an OK that completed the
         * confirming broadcast's majority lets the rounds armed meanwhile
         * take the next stamp and broadcast now, for every embedder. */
        (void)kraftReadIndexConfirmArmed(state);
    }
}

/* INSTALL_OK(covered): the peer's store and log now start at `covered`
 * (its CUT bound), so this leader credits matchIndex = covered and
 * nextIndex = covered + 1, retires the install's slot and flags the drive
 * to feed entries from there.
 *
 * SAFE TO CREDIT: `covered` is a committed index — every install is cut
 * at a leader's store floor, which is at or below that leader's commit,
 * and this leader holds every committed entry (Leader Completeness) — so
 * the credit can carry no commit decision this leader has not already
 * taken.  The POSITION must still be THIS log's (kraftLogPositionLocked):
 * held in the body or at the CUT bound with an equal chain digest, or
 * covered by the bound (below it, where every index is committed and this
 * log holds no digest — a credit there is at or below this leader's
 * commit, so it moves no commit decision, and the next install the peer
 * needs is judged by the receiver's own position check).  A pair this log
 * contradicts is absorbed and counted, like an AE-OK on a foreign chain;
 * a pair it holds over ANOTHER prefix (the digests differ) is absorbed
 * and RE-ANCHORS the peer at the index named (as on the AE-OK path).  A
 * reply of another term takes the AE-OK path's term exit
 * (leaderReplyTermIsCurrent_). */
static void processInstallOk_(kraftState *state, kraftRpc *rpc) {
    if (!leaderReplyTermIsCurrent_(state, rpc)) {
        return;
    }
    kraftNode *const node = rpc->src;
    if (!node) {
        return;
    }
    const kraftRpcUniqueIndex covered = rpc->previousIndex;
    const kraftTerm coveredTerm = rpc->previousTerm;
    if (covered == 0 || covered > kraftNodeCurrentIndexAcquire(state->self)) {
        kraftNoteAckRejectedNotSameChain();
        return;
    }
    pthread_mutex_lock(&state->logReadLock);
    const kraftLogPositionVerdict position = kraftLogPositionLocked(
        state, covered, coveredTerm, rpc->previousDigest);
    pthread_mutex_unlock(&state->logReadLock);
    if (position == KRAFT_LOG_POSITION_UNREAD) {
        /* This log's own position at the covered index could not be read:
         * the credit is neither verified nor refuted, so the answer is
         * declined with no state change and no not-same-chain count. */
        LEADER_LOG("INSTALL_OK (%" PRIu64 ", %" PRIu64
                   ") not judged: this log's position read failed",
                   (uint64_t)covered, (uint64_t)coveredTerm);
        return;
    }
    if (position == KRAFT_LOG_POSITION_DIGEST_DIFFERS) {
        kraftNoteAckRejectedNotSameChain();
        node->consensus.leaderData.nextIndex = covered + 1;
        kraftLogLine("[KRAFT-INTEGRITY] group=%" PRIu64 " node=%" PRIu64
                     ": INSTALL_OK from node %" PRIu64 " names (%" PRIu64
                     ",%" PRIu64 ") with chain digest %016" PRIx64
                     " where this log's is another — the two prefixes "
                     "differ at or below it; the peer is re-anchored there "
                     "(nextIndex %" PRIu64 "), its match point unmoved\n",
                     (uint64_t)(uintptr_t)state->userData,
                     (uint64_t)state->self->nodeId, (uint64_t)node->nodeId,
                     (uint64_t)covered, (uint64_t)coveredTerm,
                     rpc->previousDigest, (uint64_t)(covered + 1));
        return;
    }
    if (position != KRAFT_LOG_POSITION_HELD &&
        position != KRAFT_LOG_POSITION_PAIR_ONLY &&
        position != KRAFT_LOG_POSITION_COVERED) {
        kraftNoteAckRejectedNotSameChain();
        LEADER_LOG("INSTALL_OK (%" PRIu64 ", %" PRIu64
                   ") is not on this log — absorbed",
                   (uint64_t)covered, (uint64_t)coveredTerm);
        return;
    }

    leaderInstallRetire_(state, node);
    leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_FRESH);
    if ((uint64_t)covered >= node->consensus.leaderData.installFloor) {
        node->consensus.leaderData.installFloor = 0;
    }
    if (covered + 1 > node->consensus.leaderData.nextIndex) {
        node->consensus.leaderData.nextIndex = covered + 1;
    }
    if (covered > node->consensus.leaderData.matchIndex) {
        node->consensus.leaderData.matchIndex = covered;
        if (state->internals.data.notify_match_advanced) {
            state->internals.data.notify_match_advanced(state, node->nodeId,
                                                        covered);
        }
    }
    kraftRpcUniqueIndex visible = rpc->visibleIndex;
    if (visible > covered) {
        visible = covered;
    }
    if (visible > atomic_load_explicit(&node->consensus.leaderData.visibleIndex,
                                       memory_order_relaxed)) {
        atomic_store_explicit(&node->consensus.leaderData.visibleIndex, visible,
                              memory_order_release);
        if (state->internals.data.notify_visible_advanced) {
            state->internals.data.notify_visible_advanced(state, node->nodeId,
                                                          visible);
        }
    }
    node->consensus.leaderData.catchupResumeBeat = 0;
    node->consensus.leaderData.catchupLostAtMs = 0;
    atomic_store_explicit(&node->consensus.leaderData.catchupPending, true,
                          memory_order_release);
    LEADER_LOG("INSTALL_OK from %" PRIu64 ": installed through %" PRIu64
               " — fed from %" PRIu64,
               (uint64_t)node->nodeId, (uint64_t)covered,
               (uint64_t)(covered + 1));
}

/* A REFUSED INSTALL'S ONE ANSWER (rpc.c, rpcInstallReplyRefused_): its own
 * command, INSTALL_SNAPSHOT_REPLY_REFUSED, echoing the install's covered
 * PAIR, whatever its term, with its floor.
 *
 * IT RETIRES AT MOST ONE ARMED INSTALL: the one in the slot, when that
 * install asked no more than the pair the answer names (`installMinCovered`
 * at or below it).  The answer carries the term of the install it answers:
 * the follower sends it only while its own term is still the install
 * frame's (rpc.c, rpcInstallReplyRefused_), so an install of an earlier
 * stint is answered at that stint's term, and the dispatch's term exit
 * (leaderReplyTermIsCurrent_) drops it before it reaches here.  Within one
 * stint two installs can name one pair, so a late answer can retire the
 * install's successor; that is SAFE — a refusal credits no match, no
 * commit and no floor beyond its own monotone maximum — and LIVE, because
 * the retired install's own answer still arrives and is read here in
 * turn, or the predicate retires the successor on the next post-arm answer
 * (leaderInstallLostOnLink_).  A RESERVED slot is never retired by an
 * answer: its producer owes its own.
 *
 * WHAT THE REPAIR WAITS ON NEXT is the answer's floor:
 *   0 — the peer RE-HOSTS: an install now would meet the store being
 *     dropped, so the peer's install await is PEER, released by its
 *     re-hosted seat's floor (the seat's announcement, or its refusal of
 *     any later frame);
 *   above the pair — a floor this leader did not know: recorded, and the
 *     peer driven at once;
 *   otherwise — the receiver refused for a reason of its own (a store
 *     read, a configuration that does not name it, an allocation): the
 *     transient class, BEAT, re-asked by the drain. */
static void leaderInstallRefused_(kraftState *state, kraftRpc *rpc) {
    kraftNode *const node = rpc->src;
    const uint64_t covered = (uint64_t)rpc->previousIndex;
    const uint64_t floor = (uint64_t)rpc->leaderCommit;
    const uint64_t out = node->consensus.leaderData.installMinCovered;
    /* A refusal echoing the covered pair answers the install whose ONE
     * frame reached the peer: its whole payload was assembled there, so
     * the slot is ARMED, or still SHIPPING when the extent reply that
     * would have armed it was lost and the refusal overtook nothing. */
    const kraftLeaderSlotState held = leaderSlotStateOf_(node);
    if (out != 0 && out <= covered &&
        (held == KRAFT_LEADER_SLOT_ARMED ||
         held == KRAFT_LEADER_SLOT_SHIPPING)) {
        leaderInstallRetire_(state, node);
    }
    leaderInstallFloorRecord_(node, floor);
    LEADER_LOG("INSTALL REFUSED by %" PRIu64 " at (%" PRIu64 ", %" PRIu64
               ") floor=%" PRIu64,
               (uint64_t)node->nodeId, covered, (uint64_t)rpc->previousTerm,
               floor);
    if (floor == 0) {
        leaderInstallAwaitSet_(state, node, KRAFT_INSTALL_AWAIT_PEER, 0);
        return;
    }
    if (floor > covered) {
        leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_PEER_FLOOR);
        leaderInstallDriveNow_(state, node);
        return;
    }
    leaderInstallAwaitSet_(state, node, KRAFT_INSTALL_AWAIT_BEAT, 0);
}

/* As a Leader, all our incoming Raft traffic will be RPC replies
 * from previous RPCs we originated to followers (assuming
 * no prior failovers and all other nodes are up to date on
 * what they should be sending to whom).
 * Here we process two things:
 *   - update our per-node tracking information
 *   - If running fully sync:
 *     - when a majority of nodes have responded to an RPC, we
 *       commit the entry ourselves then signal we can reply back
 *       to the original client. */
/* THE REFUSAL ARM of the leader's reply processor: an AppendEntries
 * IDX_TERM_MISMATCH from a peer.  Its own function, beside the OK arm
 * (processAppendEntriesOk) and the install arm (processInstallOk_), so
 * the processor is a dispatch and each arm is read whole.  Always
 * answers true: a refusal is processed or deliberately ignored, never
 * refused back. */
static bool leaderProcessMismatch_(kraftState *state, kraftRpc *rpc) {
    /* SPEC: decrement nextIndex by one, then send previous index. */
    /* Actual: Send ~2 MB of previous entries at once. */

    /* With concurrent RPCs, we may receive stale mismatch responses.
     * Only ignore responses that are STRICTLY older than the latest
     * send — a response whose previousIndex matches the value we
     * most recently sent (currentNextIndex - 1) is the in-flight
     * reply and must be processed.
     *
     * Bug history: the original check `retryFromIndex+1 < currentNextIndex`
     * ALSO ignored the latest reply (since echoed previousIndex
     * == currentNextIndex - 1 → retryFromIndex+1 == currentNextIndex - 1
     * which is < currentNextIndex), so leader-failover restart
     * catch-up never converged: the new leader's view of the
     * restarted node retained its pre-death matchIndex/nextIndex,
     * every heartbeat reject was ignored as "stale", and the
     * restarted node's log stayed empty forever.
     *
     * Pipelined catchup still gets the intended stale-rejection:
     * after one reply moves nextIndex down by N, replies for
     * older prevIdx values (currentNextIndex - 2 and lower) are
     * STRICTLY older and correctly ignored.
     *
     * Example: nextIndex=50, sent batch with prevIdx=49. Reject
     * comes back: prevIdx=49 (echo), retryFrom=48. Check:
     * 48+1=49 < 50-1=49 → false → PROCESS, set nextIndex=49.
     * Then heartbeat sends prevIdx=48. Reject: prevIdx=48,
     * retryFrom=47. Check: 47+1=48 < 49-1=48 → false → PROCESS.
     * Older pipelined reply for prevIdx=47 (still in flight from
     * before the first decrement): retryFrom=46. Check:
     * 46+1=47 < 49-1=48 → true → STALE → IGNORE.  Correct.
     *
     * SUPERSEDED (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): the
     * record now rides ahead of the peer by every frame in flight,
     * so the first honest refusal of a pipeline names a position far
     * below it and the walk DESCENDS to it in one step
     * (kraftLeaderMismatchWalkOf); the only refusal read as stale is
     * one sent before an outstanding batch (the stamp gate below). */
    if (!rpc->src) {
        return true;
    }
    /* THE TERM EXIT (leaderReplyTermIsCurrent_), the OK arm's own: a
     * refusal of an earlier stint walks nothing, retires no batch or
     * install, records no floor and clears no await — the stint's seed
     * already re-based the record, and the live follower answers the
     * current frames.  Below it every reply carries this leader's term. */
    if (!leaderReplyTermIsCurrent_(state, rpc)) {
        return true;
    }
    /* CONTACT, BY A REFUSAL OF THIS TERM: a readIndex round confirms
     * on contact with this leader at a post-arm instant, never on the
     * peer's log position (readIndex.c), and a current-term refusal
     * echoing a frame's stamp proves exactly that contact — a peer in
     * repair (walking) keeps confirming reads.  Recorded at the head,
     * before the arms below return.  A refusal judged after a restart
     * reset is the successor's own (kraftLeaderPeerRecordSeed states the
     * transport order that makes it so), so every arm below believes it
     * as it believes any refusal. */
    if (rpc->timestamp != 0 &&
        (uint64_t)rpc->timestamp >
            rpc->src->consensus.leaderData.lastEchoedSendStamp) {
        rpc->src->consensus.leaderData.lastEchoedSendStamp =
            (uint64_t)rpc->timestamp;
    }
    /* ── INV-CATCHUP-BOUNDED-REPAIR: RETIRE FIRST, judge after ───
     *
     * A rejection at this term echoing the outstanding batch's send
     * stamp or a later one ANSWERS the batch — the follower refused
     * it, or answered a frame queued behind it — and it is an answer
     * WHETHER OR NOT the stale gate below admits it for walk-back
     * purposes.  Those are two different questions: the gate asks
     * "does this reply name the probe I most recently sent", which is
     * about where the WALK may move; retirement asks "did this peer
     * answer the batch", and a discarded reply answers that just as
     * well.  Retiring only on the ADMITTED ones left a far-behind
     * follower — whose first MISMATCH after a fresh election names a
     * retry point far below `nextIndex - 1` and is therefore always
     * discarded — with a standing stamp and no drive at all, which is
     * the convergence failure this arm exists to prevent.  A refusal
     * echoing an EARLIER stamp answers a frame queued ahead of the
     * batch and retires nothing.  No refusal stamps a LOST hold: one
     * echoing a later frame names `nextIndex - 1`, and its walk below
     * is the one admitted for that probe.
     *
     * It must also come BEFORE the flag raise at the end of the
     * arm, or that flag would be drained straight into a decline
     * and the probe the walk has just earned would wait for the
     * peer's next answer. */

    /* A REFUSED INSTALL'S ANSWER IS NOT THIS ARM'S: it has its own
     * command (kraftRpcProcessLeader), so a refusal here, whatever pair
     * it echoes, answers a frame, never an install. */

    /* AN ARMED INSTALL'S LOSS, judged on this refusal
     * (leaderInstallLostOnLink_): an installing follower answers a
     * heartbeat sent after the install with exactly this frame, so its
     * echoed stamp above the arm proves the install's answer lost.
     * Here it only RETIRES: a refusal naming a floor goes on to the
     * floor arm below, which records the floor, clears a PEER await and
     * drives once on the slot this just emptied — a drive taken first
     * would ask below that floor, and the floor arm would then retire
     * the fresh reservation and ask again, two producers for one peer.
     * A floor-less refusal is driven here, once, and walks nothing: the
     * record must not be walked back under a drive just taken. */
    if (leaderInstallLostOnLink_(state, rpc) && rpc->leaderCommit == 0) {
        leaderInstallDriveNow_(state, rpc->src);
        return true;
    }
    /* A SHIP IN THE SLOT reads this refusal's extent, as the OK arm does:
     * a peer mid-assembly refuses the heartbeats queued behind its chunks. */
    leaderShipJudgeReply_(state, rpc);

    /* A REFUSAL NAMING AN INSTALL FLOOR (`leaderCommit`, set
     * explicitly by the refusing arm, kraftErrorReplyFloor): a SEAT's
     * bound — the peer holds no entry and takes none — or a COMMITTED
     * CONFLICT's floor 1 — the peer applied a ghost no entry can replace
     * and takes an install of any position this leader can state
     * (rpcFollower.c).  The two read alike here: nothing to walk back,
     * the repair is ONE install covering at least the floor, and while
     * the floor stands the peer needs an install
     * (kraftSnapshotNodeNeedsSnapshot), so no entries batch ships to
     * it.  The producer covers the least index at or above the floor
     * its store can state, never above this log's applied-through
     * index; a conflict's floor 1 is met by any image at or above this
     * log's bound, so a majority that refuses its frames cannot park
     * this leader.  RETIRE FIRST, as the head of this arm states
     * for every rejection, and UNCONDITIONALLY: a floor is an answer,
     * whatever frame it names, and while it stands no batch can land
     * (the helper leaves an install in the slot alone).  Then the
     * floor is recorded (monotone); an install already out BELOW the
     * floor is answered by this refusal and retired; a PEER await —
     * a re-hosting peer, whose seat this floor announces — is
     * released; and the peer is DRIVEN AT ONCE, which asks the
     * install when the slot is empty and no await stands, and
     * declines in O(1) otherwise (a seat refuses every frame with its
     * floor, so this arm runs once per heartbeat to it). */
    const uint64_t installFloor = (uint64_t)rpc->leaderCommit;
    if (installFloor != 0) {
        leaderCatchupRetireInFlight_(rpc->src);
        leaderInstallFloorRecord_(rpc->src, installFloor);
        const uint64_t out = rpc->src->consensus.leaderData.installMinCovered;
        if (out != 0 && installFloor > out) {
            leaderInstallRetire_(state, rpc->src);
        }
        if (rpc->src->consensus.leaderData.installAwait.kind ==
            KRAFT_INSTALL_AWAIT_PEER) {
            leaderInstallAwaitRelease_(rpc->src,
                                       KRAFT_INSTALL_DRIVE_PEER_FLOOR);
        }
        leaderInstallDriveNow_(state, rpc->src);
        return true;
    }

    /* AN INSTALL IS OUT TO THIS PEER: its refusals are answers to the
     * heartbeats an installing follower keeps receiving, not to the
     * install, and they must not walk the record back under it (one
     * that proved the install lost was retired and driven above). */
    if (rpc->src->consensus.leaderData.installMinCovered != 0) {
        return true;
    }
    if (leaderCatchupReplyAnswersBatch_(rpc)) {
        leaderCatchupRetireInFlight_(rpc->src);
    }
    /* A REFUSAL OLDER THAN THE OUTSTANDING BATCH WALKS NOTHING
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): while the slot
     * still holds a BATCH, a refusal echoing a stamp below the
     * batch's answers a frame sent BEFORE it — a heartbeat queued
     * ahead, anchored at the record the batch has since left — and
     * says nothing the batch's own answer will not say better; the
     * same earlier-stamp rule the OK arm applies to retirement.
     * Counted on the stale-walk counter (its meaning, kept). */
    if (leaderSlotStateOf_(rpc->src) == KRAFT_LEADER_SLOT_BATCH &&
        (uint64_t)rpc->timestamp <
            rpc->src->consensus.leaderData.catchupInFlightSendStamp) {
        kraftNoteMismatchIgnoredStale();
        return true;
    }

    kraftRpcUniqueIndex currentNextIndex =
        rpc->src->consensus.leaderData.nextIndex;

    /* THE WALK DESCENDS TO THE NAMED POSITION AND NEVER RISES
     * (kraftLeaderMismatchWalkOf, rpc.h): a refusal naming a position
     * below the record walks the record there in one step — the record
     * rides ahead of the peer by every frame in flight
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES), so the first
     * honest refusal of a pipeline names a position far below it — and
     * a refusal of a probe at or above the record moves nothing: it
     * answers a frame sent before the record stepped down, and raising
     * the record on it undid a catch-up batch's descent to this log's
     * start (one step per heartbeat from the tail to the bound).
     * The non-walking arm is counted, as is the pre-batch refusal the
     * stamp gate above dropped: each is a refusal the record already
     * states. */
    uint64_t walkedNext = 0;
    if (!kraftLeaderMismatchWalkOf((uint64_t)currentNextIndex,
                                   (uint64_t)rpc->previousIndex, &walkedNext)) {
        /* Counted so the WALKBACK rail's zero is readable.  Without
         * this, "the follower never rejected" and "every rejection
         * was discarded by the pipelined-stale gate" are the same
         * reading — and they are different facts about the repair:
         * the first says the probe is landing, the second says the
         * gate is eating the evidence.  Informational. */
        kraftNoteMismatchIgnoredStale();
        LEADER_LOG("MISMATCH NOT WALKED group=%" PRIu64 " peer=%" PRIu64
                   " previousIndex=%" PRIu64 " nextIndex=%" PRIu64
                   " stamp=%" PRIu64,
                   (uint64_t)(uintptr_t)state->userData,
                   (uint64_t)rpc->src->nodeId, (uint64_t)rpc->previousIndex,
                   (uint64_t)currentNextIndex, (uint64_t)rpc->timestamp);
        return true;
    }
    const kraftRpcUniqueIndex retryFromIndex =
        (kraftRpcUniqueIndex)(walkedNext - 1);

    LEADER_LOG(
        "MISMATCH WALKED group=%" PRIu64 " peer=%" PRIu64 " term=%" PRIu64
        " nextIndex=%" PRIu64 "->%" PRIu64 " stamp=%" PRIu64 " newest=%" PRIu64
        " slot=%s await=%u flagged=%d beats=%" PRIu64 " ms=%" PRIu64,
        (uint64_t)(uintptr_t)state->userData, (uint64_t)rpc->src->nodeId,
        (uint64_t)rpc->term, (uint64_t)currentNextIndex, walkedNext,
        (uint64_t)rpc->timestamp, (uint64_t)state->readIndex.sendStampSeq,
        kraftLeaderSlotStateName(leaderSlotStateOf_(rpc->src)),
        (unsigned)rpc->src->consensus.leaderData.installAwait.kind,
        (int)atomic_load_explicit(
            &rpc->src->consensus.leaderData.catchupPending,
            memory_order_relaxed),
        (uint64_t)state->cadenceBeats, kraftStateNowMs(state));

    /* WALK THE RECORD BACK — the whole point of the reply, and for
     * a long time the one thing this arm did not do.
     *
     * WHY IT CONVERGES.  The stale test above admits exactly the
     * replies that name the probe this record most recently sent,
     * so each admitted MISMATCH sets `nextIndex` strictly below
     * where it stood, and the sequence is bounded below by 1 —
     * where `previousIndex == 0` makes the follower's log-match
     * gate accept unconditionally.  The probe therefore reaches a
     * real prefix start in at most as many heartbeat intervals as
     * the gap is wide, and F3's restart-edge reset makes the common
     * case one round trip.
     *
     * WHY RETREATING matchIndex IS SAFE.  `matchIndex` is monotone
     * only while a follower never LOSES a durable entry; a power
     * loss on a lying fsync breaks that premise, and a matchIndex
     * that outlives the follower's log is both an unrepairable
     * catch-up start (it is exactly what the drain reads as
     * `behindFrom`) and a false input to the commit majority walk.
     * Retreating is the CONSERVATIVE direction for every consumer:
     * `runLoggedCount_`'s walk counts fewer replicas, so no entry
     * can be committed that was not committable before, and the
     * advance block's own monotonicity guard
     * (`effectivePreviousIndex > matchIndex`) keeps a stale OK from
     * re-inflating the record behind this walk-back.
     *
     * The frontier memory goes with it: a suppression hint naming a
     * prefix this peer has just told us it does not hold would stop
     * the very batch that repairs it. */
    atomic_store_explicit(&rpc->src->consensus.leaderData.nextIndex,
                          retryFromIndex + 1, memory_order_relaxed);
    kraftNoteMismatchNextIndexWalkback();
    if (atomic_load_explicit(&rpc->src->consensus.leaderData.matchIndex,
                             memory_order_relaxed) > retryFromIndex) {
        atomic_store_explicit(&rpc->src->consensus.leaderData.matchIndex,
                              retryFromIndex, memory_order_relaxed);
        rpc->src->consensus.leaderData.lastCatchupThroughIndex = 0;
        kraftNoteMatchIndexRetreatedOnMismatch();
        LEADER_LOG("MISMATCH RETREAT src=%" PRIu64 " matchIdx -> %" PRIu64
                   " nextIdx -> %" PRIu64
                   " — the follower's log shrank under this leader",
                   (uint64_t)rpc->src->nodeId, (uint64_t)retryFromIndex,
                   (uint64_t)(retryFromIndex + 1));
    }

    /* DEFER, never encode inline (same rule as the OK backstop):
     * a stale leader looping MISMATCH->inline-encode on the recv
     * thread starves the frames that would depose it — the wedge
     * regenerates its own cause.  The next drive — the broadcast of
     * the next write that skips this peer, or the heartbeat's drain —
     * ships from the matchIndex this arm has just made honest, which
     * is a prefix start the follower can accept.  Not for a peer that
     * withholds appends (its apply window full or its participation
     * PAUSED, leaderPeerWithholdsAppends_): it would withhold the
     * batch, and its first frame that clears the announcement re-raises
     * the drive.  The walk earned its probe, so neither a decline the
     * peer gave before nor a batch lost before holds it. */
    rpc->src->consensus.leaderData.catchupResumeBeat = 0;
    rpc->src->consensus.leaderData.catchupLostAtMs = 0;
    if (!leaderPeerWithholdsAppends_(rpc->src)) {
        atomic_store_explicit(&rpc->src->consensus.leaderData.catchupPending,
                              true, memory_order_release);
    }
    return true;
}

bool kraftRpcProcessLeader(kraftState *state, kraftRpc *rpc,
                           kraftRpcStatus *status) {
    *status = KRAFT_RPC_STATUS_OK;

    D("LEADER REPLY PROCESSING: %s", kraftRpcCmdName((uint64_t)rpc->cmd));

    /* TODO: Fix these cases against errors. */
    if ((uint64_t)rpc->cmd == (uint64_t)KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT) {
        /* A receiver's answer to one chunk: what it holds of the install
         * this leader ships it. */
        if (leaderReplyTermIsCurrent_(state, rpc) && rpc->src) {
            leaderShipNoteExtent_(state, rpc);
        }
        return true;
    }
    if ((uint64_t)rpc->cmd ==
        (uint64_t)KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_REFUSED) {
        /* A refused install's answer, read by its command whatever pair
         * it echoes (leaderInstallRefused_).  One of a gone stint moves
         * nothing and is counted on the stale-term rail
         * (leaderReplyTermIsCurrent_). */
        if (leaderReplyTermIsCurrent_(state, rpc) && rpc->src) {
            leaderInstallRefused_(state, rpc);
        }
        return true;
    }
    switch (rpc->cmd) {
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_IDX_TERM_MISMATCH:
        return leaderProcessMismatch_(state, rpc);
    case KRAFT_RPC_APPEND_ENTRIES_REPLY_OK:
        /* Mark this node's nextIndex to one position after it's max reported
         * index. */
        D("Processing OK REPLY for APPEND ENTREIS!");
        processAppendEntriesOk(state, rpc);
        return true;
    case KRAFT_RPC_INSTALL_SNAPSHOT_REPLY_OK:
        processInstallOk_(state, rpc);
        return true;
    default:
        D("ERROR!  Received %s while LEADER!",
          kraftRpcCmdName((uint64_t)rpc->cmd));
        return false;
    }
}

/* THE CHECK-QUORUM STEP-DOWN HOLD's setter — the stale-leader
 * inducer, contract at `config.testCheckQuorumHoldUntilMs`.
 *
 * A ZERO BUDGET IS REFUSED rather than armed: a deadline in the past
 * reads ARMED to the embedder's verb and holds nothing, which is the
 * one state a fixture cannot tell from a hook that never landed.  The
 * callback is installed BEFORE the deadline and removed AFTER it, so a
 * gate pass that observes the level always observes a callback to
 * fire, and a DISARM never leaves one installed over a released
 * level. */
bool kraftLeaderCheckQuorumHoldSet(kraftState *state, bool armed,
                                   uint64_t budgetMs,
                                   void (*fired)(kraftState *state)) {
    if (!state) {
        return false;
    }
    if (armed && budgetMs == 0) {
        return false;
    }
    if (armed) {
        atomic_store_explicit(&state->config.testCheckQuorumHoldFired, fired,
                              memory_order_relaxed);
        atomic_store_explicit(&state->config.testCheckQuorumHoldUntilMs,
                              kraftStateNowMs(state) + budgetMs,
                              memory_order_relaxed);
        return true;
    }
    atomic_store_explicit(&state->config.testCheckQuorumHoldUntilMs, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&state->config.testCheckQuorumHoldFired, NULL,
                          memory_order_relaxed);
    return true;
}

/* True while the check-quorum step-down hold is armed AND still within
 * its mandatory expiry.  Read on the tick thread ONCE PER VERDICT —
 * inside the majority-lost arm, never above the survey — so an
 * unarmed node pays nothing at all on a healthy beat, and the 0
 * default short-circuits before the clock call when it does look. */
static bool leaderCheckQuorumHoldActive_(const kraftState *state) {
    const uint64_t until = atomic_load_explicit(
        &state->config.testCheckQuorumHoldUntilMs, memory_order_relaxed);
    return until != 0 && kraftStateNowMs(state) < until;
}

/* THE HEARTBEAT PASS RE-ARMS THE SLOT IT WAS FIRED FROM — on every exit
 * at which this state still leads, whatever the pass decided, and
 * nowhere else.  Entry traffic never moves the slot: no send path
 * re-arms it, so the cadence is a property of this pass, not of the
 * shape of whatever frame a send path was handed.
 *
 * THE HEARTBEAT CADENCE IS FIXED, NEVER PUSHED BY ENTRY TRAFFIC.  The
 * slot was once re-armed on EVERY leader broadcast ("reset our idle
 * heartbeat timer"), on the reasoning that an entry-carrying
 * AppendEntries is as good as a heartbeat.  It is not, for the one
 * class of peer that needs the heartbeat most: the entry broadcast
 * SKIPS every peer whose nextIndex is not at the tail
 * (eventLoopSendOneNode's skip-behind arm, which drives that peer's
 * catch-up but puts nothing on the wire for it while a batch is out or
 * its last answer took nothing), and two of the things such a peer
 * needs live only in the heartbeat pass: the entry-less per-node frame
 * that keeps its contact and elicits its OK / MISMATCH reply (the reply
 * that releases a peer whose last answer took nothing), and the drain
 * that resumes such a peer when it answers nothing at all.  Under a
 * sustained submit rate whose inter-arrival gap is shorter than the
 * heartbeat interval, the deadline was pushed forward on every append
 * and the pass NEVER RAN: a peer that lost a single ack race (its OK
 * for index k still in flight when index k+1 was broadcast) received
 * no entries, no heartbeat and no catch-up for the whole duration of
 * the load, timed out into pre-candidacy, and — because its own
 * forwarded proposals were what fed the load — the starvation was
 * self-sustaining.  A forensics bundle read exactly that: one follower
 * frozen at index 5 while its leader ran to 3 876 at a 20 ms gap
 * against a 200 ms heartbeat, a 72 s heartbeat RTT maximum on the
 * leader, and the follower in pre_candidate with 165 refused pre-votes.
 *
 * Raft's liveness premise (broadcastTime << electionTimeout) is a
 * promise to EVERY peer, and the entry broadcast does not reach every
 * peer.  Only this pass re-arms the slot, so it fires at its configured
 * cadence regardless of write load; an at-tail peer receives one
 * redundant entry-less frame per interval under load, which is the
 * price of the promise.  See kraftBroadcastSkippedBehindTotal /
 * kraftHeartbeatStarvedTotal.
 *
 * EVERY LEADING EXIT, the withheld verdict's included.  The embedder's
 * slot may be one-shot (the fire consumes it), so an exit that leads
 * and does not re-arm leaves a leader with no next beat: nothing reads
 * a released hold again, by DISARM or by expiry.  The exits that leave
 * a non-leader need nothing here — the step-down funnel has STOPped
 * the slot, and the role gate's state holds no lease to beat — and the
 * role is re-read here so a pass can never arm a slot it no longer
 * owns.
 *
 * A state with no heartbeat timer (a STANDALONE state leaves every
 * timer slot unwired, and so does a fixture) has nothing to re-arm:
 * the same guard the step-down funnel (kraftStepDownToFollower) and
 * the configuration END's step-down read before they touch the slot.
 * This pass also runs inline in its caller's program order (a
 * transfer's Begin), so a bare state reaches this
 * re-arm too, and it must never be a call through a NULL callback. */
static void leaderHeartbeatSlotRearm_(kraftState *state) {
    if (IS_LEADER(state->self) && state->internals.timer.heartbeatTimer) {
        state->internals.timer.heartbeatTimer(state, KRAFT_TIMER_AGAIN);
    }
}

/* ====================================================================
 * Callback for heartbeat timer to send heartbeats
 * ==================================================================== */
void kraftRpcSendHeartbeat(kraftState *state) {
    /* Process leadership transfer if in progress and enabled.  Runs
     * FIRST and unguarded, exactly as before: its !IS_LEADER arm is a
     * transfer-marker cancel, and skipping it on a deposed node would
     * strand a marker the driver alone retires.
     *
     * THE DRIVER IS ONE STEP OF THE OWNER'S BEAT.  This pass is the
     * transfer DRIVER, on the owner's heartbeat cadence, in the owner's
     * program order with every mint, so it takes no lock and runs its
     * whole pass on every beat (kraftTransferLeadershipProcess answers
     * true).  The deadline is enforced in the submit gate as well, so
     * a beat that has not yet come cannot extend a freeze.
     *
     * SAFETY — the ONE externally visible act this pass can perform is
     * a TimeoutNow, and every emitter sits inside the driver's decision
     * region, below its stint test: the CATCHING_UP -> READY gate's
     * first send and the READY re-send. */
    if (state->config.enableLeadershipTransfer) {
        (void)kraftTransferLeadershipProcess(state);
    }

    /* ROLE GATE ON THE BROADCAST, unconditional.  The only thing that
     * kept a NON-leader from reaching the send below was the early
     * return nested inside the transfer branch above — i.e. a node
     * deposed while its one-shot heartbeat slot was still armed stayed
     * quiet *because an unrelated config flag happened to be on*.  With
     * transfers disabled, that same schedule broadcasts an
     * AppendEntries FROM A FOLLOWER at the current term, and every peer
     * accepts it as leader authority: it resets their election timers,
     * stamps their §9.6 contact clocks, and installs a `state->leader`
     * pointing at a node that does not lead.  The ROLE, not the flag,
     * decides who may claim authority. */
    if (!IS_LEADER(state->self)) {
        return;
    }

    /* CHECK-QUORUM (Ongaro thesis §6.2), evaluated BEFORE this tick
     * asserts any authority: a leader that has lost majority contact
     * must stop claiming the seat in the tick that discovers it, not
     * one tick later.  On a step-down the tick returns without
     * broadcasting.
     *
     * WHAT IT CLOSES.  Raft's Figure 2 gives a leader no way to notice
     * that nothing is answering it.  Under an asymmetric fault — a
     * one-way firewall rule, an asymmetric routing fault, a frame-level
     * inbound drop that leaves the sockets established — this node
     * keeps broadcasting, so no follower ever times out and no higher
     * term is ever raised, while it commits nothing because no
     * acknowledgement reaches it.  Nothing bounds that state: it lasts
     * until the fault heals, and every leader-keyed consumer above
     * consensus defers to a leader that can commit nothing.
     *
     * WHY THIS CANNOT DEPOSE A MERELY BUSY LEADER.  The contact datum
     * is stamped in kraftRpcProcess ABOVE role dispatch and above every
     * filter, so a follower that is far behind, mid-catch-up, or having
     * its replies classified stale still counts as ALIVE — "lagging but
     * talking" is contact.  A peer that HAS stopped hearing this leader
     * campaigns, and its campaign frames are contact too.  The heartbeat
     * cadence is fixed (neither entry traffic nor read rounds push it),
     * so a live peer produces at least one inbound frame per heartbeat
     * interval regardless of submit or read rate, and the window below
     * is many intervals of them.  A BUSY EMBEDDER cannot age it either:
     * the datum is the frame's INTAKE instant (kraftRpc.intakeUs), and
     * the survey reads silence on this state's intake clock
     * (clock.intakeUs: every frame taken in for this state before it has
     * run), so a reply of this state's still waiting behind other work
     * in the embedder's queue is contact — a queue can delay this
     * verdict, never produce it.  And the test is a MAJORITY: one
     * starved peer can never trip it.
     *
     * THE WINDOW is one election timeout — the same quantity a follower
     * waits before concluding the leader is gone.  Shorter would depose
     * over a hiccup that would not have produced an election anyway;
     * longer is unavailability nothing else will end.  At the embedder's
     * [1500, 3000] ms window against a 200 ms heartbeat that is fifteen
     * consecutive silent rounds from a majority.
     *
     * SAFETY.  Stepping down changes no term, appends nothing and
     * commits nothing; it only reduces the number of nodes claiming
     * term T from one to zero, so no Raft safety property can be
     * affected — this is a liveness mechanism with no safety
     * obligation.  A wrong verdict costs one election: the funnel arms
     * this node's election timer, and pre-vote keeps a stepped-down
     * leader from disturbing a live term (peers in contact with a live
     * leader refuse its pre-votes) or inflating its own term when no
     * majority is reachable (pre-vote never increments a term).
     *
     * NOT ON THE TERM'S FIRST BROADCAST.  A stint that has drawn no
     * replies has no silence to measure.  The cadence stamps identify
     * that broadcast exactly: a term's first broadcast (the
     * promotion's immediate authority heartbeat) has not stamped this
     * term yet. */
    /* Counted on every heartbeat, including the ones the cadence gate
     * below declines.  WHICH thread decides is the owner's entry check's
     * question (kraftRpcHeartbeatTimerFired and every other caller of
     * this send are checked entries), never a second census here. */
    kraftNoteCheckQuorumEvaluated();

    if (state->lastHeartbeatBroadcastMonoMs != 0 &&
        state->lastHeartbeatBroadcastTerm ==
            kraftNodeTermAcquire(state->self)) {
        const uint64_t checkQuorumWindowMs = kraftElectionTimeoutMaxMs(state);
        kraftQuorumContactSurvey survey;
        /* A voter this leader never heard from is no contact
         * (kraftQuorumSurveyContact).  A live voter answers the term's
         * first broadcast, which takes no verdict, one beat before the
         * first verdict. */
        kraftQuorumSurveyContact(state, checkQuorumWindowMs, &survey);
        if (survey.maxSilentMs > 0) {
            kraftNoteCheckQuorumContactLostMs(survey.maxSilentMs);
        }
        if (!survey.majorityInEverySet) {
            const uint64_t groupId = (uint64_t)(uintptr_t)state->userData;
            const uint64_t term = (uint64_t)kraftNodeTermRelaxed(state->self);
            /* THE STEP-DOWN HOLD (the stale-leader inducer, contract at
             * config.testCheckQuorumHoldUntilMs).  Read HERE — after
             * the verdict, before the rail that records it — so that a
             * marker hit is proof of BOTH halves of the premise: the
             * majority contact was genuinely lost, and the step-down
             * was genuinely withheld.  Above the survey the same read
             * would fire on every beat of a healthy leader and prove
             * nothing.
             *
             * The contact-age gauge above and the evaluation census
             * further up are deliberately left to run: the silence the
             * survey measured is a true measurement, and which thread
             * ran the gate is a fact about the call rather than about
             * its verdict.
             *
             * Returns on the turn it entered, after re-arming the
             * heartbeat slot this beat consumed — no thread and no lock
             * is held, which is what makes it legal on the tick that
             * beats every group's heartbeat and every election timer,
             * and the re-arm is what keeps a held leader's cadence: each
             * interval while the level stands is one more verdict, so
             * the first beat after a DISARM or the expiry reads the
             * release. */
            if (leaderCheckQuorumHoldActive_(state)) {
                /* One load, then the call through the local: the
                 * embedder's handler swaps the pointer from another
                 * thread on DISARM. */
                void (*const heldFired)(struct kraftState *) =
                    atomic_load_explicit(
                        &state->config.testCheckQuorumHoldFired,
                        memory_order_relaxed);
                if (heldFired) {
                    heldFired(state);
                }
                kraftNoteCheckQuorumStepDownWithheld();
                kraftLogLine("[KRAFT] CHECK-QUORUM step down WITHHELD by level "
                             "group=%" PRIu64 " term=%" PRIu64
                             " silent_voters=%" PRIu32 "/%" PRIu32
                             " unknown_voters=%" PRIu32 " window_ms=%" PRIu64
                             "\n",
                             groupId, term, survey.silentVoters, survey.voters,
                             survey.unknownVoters, checkQuorumWindowMs);
                leaderHeartbeatSlotRearm_(state);
                return;
            }
            kraftNoteCheckQuorumStepDown();
            /* THE VERDICT'S INTAKE LAG, an instant: how far this state's
             * intake clock stood behind now at the verdict.  Read intake
             * first and now second, so the difference is never negative;
             * at most 1 (two millisecond reads microseconds apart) says
             * no frame of this state waited in the embedder's queue. */
            const uint64_t verdictIntakeMs = kraftStateIntakeMs(state);
            const uint64_t verdictNowMs = kraftStateNowMs(state);
            const uint64_t intakeLagMs =
                kraftElapsed(verdictNowMs, verdictIntakeMs);
            kraftLogLine(
                "[KRAFT] CHECK-QUORUM step down group=%" PRIu64 " term=%" PRIu64
                " silent_voters=%" PRIu32 "/%" PRIu32 " unknown_voters=%" PRIu32
                " window_ms=%" PRIu64 " intake_lag_ms=%" PRIu64 "\n",
                groupId, term, survey.silentVoters, survey.voters,
                survey.unknownVoters, checkQuorumWindowMs, intakeLagMs);
            /* THE EXISTING step-down path, the one the embedder already
             * hooks for its data-plane-stall abdication:
             * kraftStepDownIfLeader (kraft.c) NULLs the leader pointer
             * (a deposed leader must stop reporting itself to readIndex
             * forwarding and STATS) and funnels through
             * kraftStepDownToFollower (rpc.c), which owns the role, the
             * transfer marker and BOTH timers.
             *
             * THE FUNNEL ACQUIRES NOTHING, which is what makes it legal
             * on this thread.  This is TICK — the cadence that beats
             * every group's heartbeat and every election timer — and it
             * may not park.  The transfer marker is retired by REQUEST:
             * kraftStepDownToFollower calls
             * kraftTransferLeadershipCancelDeferred, one plain store
             * to transfer.cancelPending, and the request is applied by
             * kraftTransferLeadershipCancelDrain on the owner's next
             * draining pass — after a check-quorum
             * step-down that is the transport loop's next receive pass
             * (kraftRpcProcess), because the funnel two lines below has
             * STOPPED the heartbeat timer that beats this driver.  See
             * the cancelPending contract in kraft.h. */
            (void)kraftStepDownIfLeader(state);
            return;
        }
    }

    /* TOTALISE THE CONTACT CLOCK ACROSS THE LEADER ROLE.
     *
     * `lastLeaderContactMs` answers exactly one question — "how long
     * since this state had evidence that a current-term leader is
     * alive" — and its only writer was the follower-side AppendEntries
     * arm, guarded by `!IS_LEADER`.  The field therefore went stale for
     * the whole duration of a leadership stint, and every consumer that
     * read it while we led read a lie about the one node with
     * first-hand knowledge.  rpc.c's §9.6 gate now refuses on the
     * LEADER role directly, so this stamp is no longer load-bearing for
     * that decision — but a field whose invariant holds on three of
     * four roles is a trap the next consumer walks into, and it also
     * gets the step-down case right on its own terms: a leader deposed
     * a moment ago genuinely DID hear from a current-term leader
     * (itself) within a heartbeat interval, so as a fresh follower it
     * correctly declines to endorse an immediate re-election.
     *
     * MONOTONIC, matching the compare site in rpc.c's §9.6 gate. */
    atomic_store_explicit(&state->lastLeaderContactMs, kraftStateStampMs(state),
                          memory_order_relaxed);

    kraftRpc authority = {0};
    kraftRpcPopulate(state, &authority);
    authority.cmd = KRAFT_RPC_APPEND_ENTRIES;
    /* Entry-less, and ANCHORED PER PEER by the broadcast: the shared
     * frame leaves previousIndex/previousTerm 0, and the fan-out writes
     * each peer's copy with the entry before that peer's nextIndex, or
     * this log's CUT bound when the peer's next lies at or below it
     * (eventLoopSendOneNode, rpc.c).  So each heartbeat is a §5.3 probe
     * the follower's gate judges, and on a match the follower's
     * match-proof commit arm advances its commit to the anchor
     * (rpcFollower.c).  The F(term) frontier stamp once written here is
     * RETIRED (the note in rpc.c): one shared pair for every peer, it
     * licensed zero advances over 184,944 stamps. */
    /* EVERY BEAT CONFIRMS THE ROUNDS ARMED BEFORE IT: a round still
     * unstamped (its confirming broadcast owed, or another in flight —
     * kraftReadIndexConfirmArmed) takes its baseline in this broadcast's
     * own act, so a read waits at most one beat however its own
     * confirming broadcast fared. */
    const uint32_t stampedByBeat = kraftReadIndexArmPendingStamps(state);
    if (stampedByBeat > 0) {
        kraftNoteReadIndexRoundConfirmInline();
    }
    kraftRpcSendBroadcast(state, &authority);
    leaderHeartbeatSlotRearm_(state);
    if (stampedByBeat > 0) {
        /* A sole voter's majority is its own membership: the rounds this
         * beat stamped confirm here, as kraftReadIndexConfirmArmed's do,
         * or its next confirm reads them as in flight for ever. */
        kraftReadIndexProcess(state);
    }

    /* CADENCE WITNESS.  Two consecutive heartbeat broadcasts of one
     * leadership term further apart than the election-timeout upper
     * bound is a gap in which a peer the entry broadcast does not reach
     * (any peer not at the tail) can have timed out — the exact shape
     * the fixed cadence exists to rule out.  Counted, never acted on:
     * the tick that finally ran is already the repair.  The term guard
     * keeps a re-election from reading a deposed stint's last stamp as
     * a gap; an unset bound (test harness, embedder without one)
     * disables the compare rather than inventing a number. */
    {
        const kraftTimestamp nowMonoMs = (kraftTimestamp)kraftStateNowMs(state);
        const kraftTerm term = kraftNodeTermRelaxed(state->self);
        const uint32_t bound = state->config.electionTimeoutMaxMs;
        if (bound != 0 && state->lastHeartbeatBroadcastMonoMs != 0 &&
            state->lastHeartbeatBroadcastTerm == term &&
            nowMonoMs > state->lastHeartbeatBroadcastMonoMs &&
            (uint64_t)(nowMonoMs - state->lastHeartbeatBroadcastMonoMs) >
                (uint64_t)bound) {
            kraftNoteHeartbeatStarved();
        }
        state->lastHeartbeatBroadcastMonoMs = nowMonoMs;
        state->lastHeartbeatBroadcastTerm = term;
        kraftNoteHeartbeatBroadcast();
    }

    kraftRpcLeaderDrainDeferredCatchup(state);
}

/* THE HEARTBEAT TIMER'S EXPIRY — the ONE entry point an embedder's
 * heartbeat timer may call, and the SOLE writer of `cadenceBeats`.
 *
 * WHY IT IS A SEPARATE FUNCTION.  `kraftRpcSendHeartbeat` above is
 * reached from three places: this one, a leadership transfer's authority
 * beat, and the promotion's first heartbeat (a readIndex round's
 * confirming broadcast is kraftReadIndexConfirmArmed, which is no
 * heartbeat).  Only THIS one means "a cadence period
 * elapsed"; the others mean "something wanted a broadcast now".  The
 * PEER install await's beat measure and the catch-up LOST hold's beat
 * unit count PERIODS, so it must be incremented here and nowhere else —
 * counting broadcasts instead advanced a measure at whatever rate the
 * embedder's other producers run at (the measurement is at
 * `cadenceBeats`, kraft.h).
 *
 * UNCONDITIONAL, and before the role gate inside the broadcast: the
 * beat is a fact about the TIMER, not about what the broadcast decided
 * to do with it, and a state that is no longer leading holds no wait
 * for the count to be compared against anyway (the promotion walk and
 * the peer-record reset both clear the marks). */
void kraftRpcHeartbeatTimerFired(kraftState *state) {
    if (!state) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftRpcHeartbeatTimerFired");
    state->cadenceBeats += 1;
    kraftRpcSendHeartbeat(state);
    /* THE OWN-TERM NO-OP'S DRIVER.  A control append is one attempt, so
     * a promotion no-op refused by the log (a foreign bracket, a mint
     * collision) is re-driven here, once per beat, until an entry of
     * this term commits.  The F(term) latch is read first, two atomic
     * loads and no lock: a set latch means an entry of this term is
     * committed, so the tail already holds one and the guard would
     * answer NOT_OWED — a beat of a settled leader reads no log.  A beat
     * that stepped this state down reads the latch as not owed too. */
    if (kraftLeaderLacksCurrentTermEntry(state)) {
        kraftRpcLeaderOwnTermNoopDrive(state);
    }
}

/* THE HEARTBEAT INTERVAL this state actually runs at, in ms — the
 * embedder's resolved value when it supplied one, else the interval the
 * Raft liveness margin IMPLIES (election lower bound /
 * KRAFT_ELECTION_MIN_HEARTBEAT_MARGIN).  It IS the apply-pass budget's
 * interval (rpc.c reads this function), so the cadences can never
 * disagree about what one interval is.  Never zero.  Exported (kraft.h)
 * so a harness reads the one number the LOST hold uses. */
uint64_t kraftLeaderHeartbeatIntervalMs(const kraftState *state) {
    /* NULL-safe like kraftElectionTimeoutMinMs below it, so both
     * budgets answer the paper fallback rather than fault: a caller
     * asking a state that does not exist gets the library's own
     * default cadence, never a dereference. */
    const uint64_t electionMin = kraftElectionTimeoutMinMs(state);
    const uint64_t derived =
        (state && state->config.applyPassBudgetMs)
            ? (uint64_t)state->config.applyPassBudgetMs
            : electionMin / (uint64_t)KRAFT_ELECTION_MIN_HEARTBEAT_MARGIN;
    return derived ? derived : 1;
}

/* THE IN-FLIGHT BACKSTOP'S BUDGET — THE FOLLOWERS' ELECTION LOWER
 * BOUND, one heartbeat at the least.
 *
 * WHAT IT BOUNDS.  A re-hosting peer's PEER install await (the re-host's
 * no-seat exits, kraftInstallAwait in kraft.h): the one wait no frame
 * ends, because the seat whose floor would end it may never be
 * published.  It is a REPAIR deadline — the wait it ends re-asks once —
 * and never a verdict that a peer is gone; nothing in this system reads
 * it as one.  Check-quorum is a majority test over any inbound frame in
 * a window of the election UPPER bound, and a follower resets its own
 * election timer when it STARTS handling a frame, not when it answers.
 * An ARMED install has no clock: its loss is answered on its own link
 * (leaderInstallLostOnLink_).  Nor has a catch-up batch: its loss is
 * answered on its own link by the next answered frame
 * (leaderCatchupReplyAnswersBatch_).  The batch once read this budget
 * too, OR'd with as many beats, and a live follower slower than it — a
 * 2 MiB batch's durable commit under a per-entry fsync, an owner's queue
 * of other groups' frames — had the batch re-shipped with nothing lost.
 *
 * WHY NOT LESS.  The first form of this budget was four heartbeat
 * intervals (800 ms at a 200 ms heartbeat), and it declared twelve
 * batches lost under ordinary sanitizer load with nothing withheld.  The
 * form before this one took the bound as a CAP on a quarter of itself —
 * the same two knobs read twice and the tighter reading winning for no
 * stated reason.
 *
 * FLOOR: one heartbeat.  The drain is driven at that cadence, so a
 * budget below it expires before the pass that would end the wait has
 * come round even once — not a budget, "no suppression".  Only
 * reachable when an embedder configured a heartbeat at or above its own
 * election lower bound, a violation of the liveness premise its config
 * resolver clamps (`electionMin >= KRAFT_ELECTION_MIN_HEARTBEAT_MARGIN x
 * heartbeat`, so for every clamped configuration the `max` below is
 * `electionMin`). */
uint64_t kraftLeaderCatchupInFlightBudgetMs(const kraftState *state) {
    if (!state) {
        return 0;
    }
    const uint64_t electionMin = kraftElectionTimeoutMinMs(state);
    const uint64_t heartbeat = kraftLeaderHeartbeatIntervalMs(state);
    return (electionMin > heartbeat) ? electionMin : heartbeat;
}

/* THE SAME BUDGET, COUNTED IN CADENCE BEATS — the number of heartbeat
 * PERIODS that fit in the bound above, derived from the same two knobs
 * so the PEER await's two measures are ONE quantity read two ways and
 * can never drift.  A period is one expiry of the heartbeat timer's
 * deadline (`kraftRpcHeartbeatTimerFired`, which is the sole writer of
 * `state->cadenceBeats`), so N beats IS N intervals whether the
 * embedder's cadence runs on a real clock or a simulated one.  Floored
 * at one: a threshold of zero would expire every await on the pass
 * that set it.
 *
 * Exported so a harness can drive EXACTLY the derived number of beats
 * rather than re-deriving it from the two knobs at a second site. */
uint64_t kraftLeaderCatchupInFlightBeatsBudget(const kraftState *state) {
    const uint64_t beats = kraftLeaderCatchupInFlightBudgetMs(state) /
                           kraftLeaderHeartbeatIntervalMs(state);
    return beats ? beats : 1;
}

/* THE EXPIRY PREDICATE of the one wait the in-flight backstop catches, a
 * re-hosting peer's PEER install await — the budget read two ways
 * (milliseconds since `sinceMs`, cadence beats since `beatMark`), one
 * frame.  Neither an outstanding batch nor an ARMED install is judged
 * here: each is answered on its own link.  The age, the beats and the
 * budget are handed back for the line. */
typedef struct leaderInFlightReading_ {
    uint64_t age;
    uint64_t beatsSince;
    uint64_t budgetMs;
    uint64_t beatsBudget;
} leaderInFlightReading_;

static bool leaderInFlightExpired_(const kraftState *state,
                                   const uint64_t nowMs, const uint64_t sinceMs,
                                   const uint64_t beatMark,
                                   leaderInFlightReading_ *out) {
    const uint64_t beats = state->cadenceBeats;
    out->age = (nowMs > sinceMs) ? (nowMs - sinceMs) : 0;
    out->beatsSince = (beats > beatMark) ? (beats - beatMark) : 0;
    out->budgetMs = kraftLeaderCatchupInFlightBudgetMs(state);
    out->beatsBudget = kraftLeaderCatchupInFlightBeatsBudget(state);
    return out->age >= out->budgetMs || out->beatsSince >= out->beatsBudget;
}

/* THE BACKSTOP FIRED: counted on the one counter and announced on the one
 * line, the group named (a multi-raft embedder runs one state per shard,
 * and `state->userData` is the group id every other [KRAFT...] line of
 * this unit prints) with the peer, the index the wait was for, how late
 * it is and the budget it was judged by.  Printed only for the PEER
 * await's no-seat exits; an install's loss has its own line
 * (leaderInstallLostOnLink_), and a batch's loss is uncounted (a
 * LEADER_LOG line in the reply arm).  `what` names the wait. */
static void leaderInFlightBackstopFired_(kraftState *state,
                                         const kraftNode *node,
                                         const uint64_t through,
                                         const leaderInFlightReading_ *r,
                                         const char *what) {
    kraftNoteCatchupInFlightBudgetExpired();
    kraftLogLine("[KRAFT-CATCHUP] in-flight backstop fired group=%" PRIu64
                 " peer=%" PRIu64 " through=%" PRIu64 " age_ms=%" PRIu64
                 " budget_ms=%" PRIu64 " beats_since=%" PRIu64
                 " beats_budget=%" PRIu64 " — %s; one repair drive "
                 "re-admitted\n",
                 (uint64_t)(uintptr_t)state->userData, (uint64_t)node->nodeId,
                 through, r->age, r->budgetMs, r->beatsSince, r->beatsBudget,
                 what);
}

/* ONE PEER'S CATCH-UP ADMISSION — INV-CATCHUP-BOUNDED-REPAIR's decision
 * point, shared by every pool the drain walks so no two can drift.
 *
 * THE DEFECT IT CLOSES.  The frontier memory below
 * suppresses the APPEND driver alone.  `catchupPending` is raised on
 * EVERY AE-OK from a peer whose matchIndex trails this leader's
 * frontier, so a peer that is behind under sustained writes re-arms the
 * flag as fast as this pass clears it, and the flagged arm ships
 * unconditionally: every tick pass AND every submit's append post
 * encodes a fresh bounded batch whether or not the previous one is
 * still on the wire.  The bounds that existed bound ONE BATCH and not
 * the RATE, so the repair's cost GREW with the lag — the opposite of
 * what a repair must do — until the two nodes doing it to each other
 * were spending the very thread budget their own advance depends on.
 *
 * SO THE DRIVE IS GATED ON THE OUTSTANDING BATCH, not on the flag.
 * `catchupPending` keeps its honest meaning — "a reply said this peer
 * is behind", which is information — rather than "ship again now",
 * which is a command the reply is in no position to give.  A declined
 * drive RE-RAISES the flag it consumed: the evidence outlives the
 * refusal, so the pass that follows the batch's retirement ships at
 * once instead of waiting for the next reply to re-teach it.
 *
 * TWO ACTS RUN IT, both the state's owner's: the skip arm of an entry
 * broadcast, for the one peer it skips (kraftRpcLeaderDriveCatchupOne,
 * INV-BEHIND-REPAIRED-BY-ITS-ACT), and the heartbeat's drain, for every
 * peer — and an install peer's three edges run it for that peer: a
 * refusal naming a floor, a refused install's answer naming a higher one,
 * and this leader's apply passing an INDEX await (leaderInstallDriveNow_).
 * Under a write stream the first runs once per write per behind
 * peer, so every arm that ships nothing is O(1) and writes no line: a
 * decline under a stream is the normal answer — one batch outstanding is
 * the invariant itself — and is COUNTED, never logged per decline. */
static void leaderCatchupDriveOne_(kraftState *state, kraftNode *node) {
    /* exchange, not load+store: a re-flag landing between the two would
     * be lost for a full interval.  It also makes a second drive of one
     * peer in one act idempotent (a broadcast's skip arm and the drain
     * that follows it both reach a behind peer). */
    const bool flagged =
        atomic_exchange_explicit(&node->consensus.leaderData.catchupPending,
                                 false, memory_order_acq_rel);
    const kraftRpcUniqueIndex frontier =
        kraftNodeCurrentIndexAcquire(state->self);

    /* MONOTONE, like the heartbeat-starvation check one function up: a
     * wall-clock step would make a wait look over (or eternally young).
     * Zero is the "nothing outstanding" sentinel, so a stamp taken at
     * monotonic zero is written as 1, never a silent disarm. */
    const uint64_t nowMs = kraftStateNowMs(state);
    const uint64_t beats = state->cadenceBeats;
    /* THE ADMISSION (kraftLeaderCatchupAdmissionOf, rpc.h), over the slot
     * and the peer's need, read once here.
     *
     * A RESERVED INSTALL HOLDS THE SLOT WITH NOTHING ON THE WIRE: the
     * embedder took the request and owes its answer (sent or declined,
     * kraftLeaderInstallAnswered).  No second request and no batch while
     * it stands, and no clock either — nothing was sent, so no reply is
     * late; the answer is an event, never a timeout.
     *
     * AN ENTRIES BATCH TO A PEER THAT NEEDS AN INSTALL CANNOT LAND: its
     * next index is at or below this log's bound (so the batch's anchor is
     * a pair the peer does not hold) or it reported an install floor (a
     * SEAT refuses every frame).  Declining until its refusal returns only
     * delays the install by a round trip per decline; the drive retires the
     * batch and takes the install now.
     *
     * A DECLINE IS COUNTED, NOT LOGGED.  The peer, its slot and its match
     * point are the STATS peer row's; the install producer's lines name
     * the install episode.  A line per decline was a formatted write on the
     * owner per behind peer per drive — per write, once the broadcast
     * drives the peers it skips. */
    /* A PEER ANNOUNCING IT WITHHOLDS APPENDS (its apply window full, a
     * held prefix, an install applying, or a re-host owed at its next
     * boot: KRAFT_RPC_FLAG_APPLY_WINDOW_FULL)
     * is shipped nothing — no batch and no install — and the drive is NOT
     * re-flagged: the peer's first frame that clears the announcement
     * re-raises it in the reply arm (processAppendEntriesOk), so the drive
     * resumes on that frame and never re-declines on a clock.  EVERY such
     * decline is counted —
     * the leader's half of the window rule, the drive it declined — and
     * the unflagged drive (a broadcast that skips the peer) declines
     * silently: only a flag the reply arms raised before the announcement
     * is a decline to name, once per episode.
     *
     * BEFORE THE SLOT'S ARMS, by design: an install whose hook is still
     * running is announced the same way (the flag's contract,
     * kraftRpcPopulate), and its flagged frames are never judged by the
     * install-loss predicate either (leaderInstallLostOnLink_). */
    if (kraftNodeApplyWindowFullAcquire(node)) {
        kraftNoteCatchupDeclinedPeerWindowFull();
        if (flagged) {
            kraftLogLine("[KRAFT-CATCHUP] drive declined group=%" PRIu64
                         " peer=%" PRIu64 " match=%" PRIu64
                         " — the peer withholds appends (apply window full, "
                         "a held prefix, an install applying, or a re-host "
                         "owed); its next frame that clears the "
                         "announcement resumes the drive\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)node->nodeId,
                         (uint64_t)atomic_load_explicit(
                             &node->consensus.leaderData.matchIndex,
                             memory_order_relaxed));
        }
        return;
    }
    const kraftLeaderSlotState slot = leaderSlotStateOf_(node);
    const bool needsSnapshot = kraftSnapshotNodeNeedsSnapshot(state, node);
    const kraftLeaderCatchupAdmission admission =
        kraftLeaderCatchupAdmissionOf(slot, needsSnapshot);
    if (admission == KRAFT_LEADER_CATCHUP_RETIRE_AND_INSTALL) {
        kraftLogLine(
            "[KRAFT-CATCHUP] batch retired group=%" PRIu64 " peer=%" PRIu64
            " slot=%s through=%" PRIu64 " next=%" PRIu64
            " — the peer needs an install (its next "
            "index is at or below this log's bound, or it reported "
            "an install floor), so the batch cannot land; the "
            "install is taken now\n",
            (uint64_t)(uintptr_t)state->userData, (uint64_t)node->nodeId,
            kraftLeaderSlotStateName(slot),
            node->consensus.leaderData.catchupInFlightThrough,
            (uint64_t)atomic_load_explicit(
                &node->consensus.leaderData.nextIndex, memory_order_relaxed));
        leaderCatchupRetireInFlight_(node);
    } else if (admission == KRAFT_LEADER_CATCHUP_DECLINE) {
        /* THE SLOT HOLDS SOMETHING THE PEER OWES AN ANSWER TO, and the
         * answer retires it — never a clock.  An install: RESERVED, its
         * producer owes the answer; ARMED, its frames are queued and the
         * peer owes the answer, or the peer's unflagged answer to a later
         * frame proves that answer lost (leaderInstallLostOnLink_).  A
         * BATCH: the peer's answer to it or to any frame sent after it on
         * the same link retires it (leaderCatchupReplyAnswersBatch_).  No
         * second request and no second batch while either stands, one
         * outstanding per peer.  A peer that answers nothing is never
         * re-shipped: a re-ship would draw the same silence, and the peer
         * returns by its replies, by an install it comes to need, or by
         * its record's reset.  Counted, not logged. */
        kraftNoteCatchupDeclinedInFlight();
        /* A SHIP IN THE SLOT IS DRIVEN HERE: the next range is asked when
         * none is out (leaderShipDrive_), and nothing else is shipped. */
        if (slot == KRAFT_LEADER_SLOT_SHIPPING) {
            leaderShipDrive_(state, node);
        }
        if (flagged) {
            atomic_store_explicit(&node->consensus.leaderData.catchupPending,
                                  true, memory_order_release);
        }
        return;
    }
    /* [L] A PEER THIS LOG CANNOT FEED BY ENTRIES IS INSTALLED, NEVER
     * STRANDED AND NEVER RESET.  Its next index lies at or below this
     * log's bound (the entries it needs are gone from here), or it
     * reported an install floor (a SEAT, which entries never make a
     * member).  ONE install, covering at least the larger of the two,
     * occupies the slot: RESERVED from the take (no batch, no second
     * request), SHIPPING once the embedder answers READY, ARMED only when
     * the peer holds the whole payload, and
     * freed by its answer — the peer's reply, the embedder's decline, or
     * the peer's answer to a later frame, which proves the install's own
     * answer lost (leaderInstallLostOnLink_).
     *
     * THE RESERVATION COMES BEFORE THE HOOK.  The hook hands the request
     * to the embedder's worker, whose answer reaches the owner through
     * the embedder's own queue; reserving after the hook would let that
     * answer arrive first, find no reservation, be dropped — and leave a
     * reservation no answer will ever come for.  Reserved first, the
     * post orders the worker after it and the answer's queue orders the
     * owner after the worker.  A hook that does not take the request
     * withdraws it at once (no job exists, so no answer is owed) and
     * re-raises the drive's evidence and leaves a BEAT await, so the
     * drain asks again and a write stream does not.  The need is the one
     * read the admission above judged on.
     *
     * AN INSTALL AWAIT DECLINES THE REQUEST, checked here — after the
     * slot's arms above — so the slot's emptiness alone never re-asks: a
     * declined production waits on this leader's apply (INDEX), a
     * re-hosting peer on its seat's floor (PEER), the transient class on
     * the drain (BEAT); each release drives the peer itself
     * (kraftInstallAwait, kraft.h).  A PEER await whose seat never
     * answers ends by the one-frame budget
     * (kraftLeaderCatchupInFlightBudgetMs), counted on the in-flight
     * counter beside the install's loss: a re-host that ended with NO SEAT is
     * the one wait no frame ends.  Its classes, by the embedder's re-host
     * exits: the old state PUT BACK live — by a swap that failed (a fault), or
     * by a refused bound capture that cancelled the run (a latched member, a
     * log already stating the refused install's statement, a tail with no
     * statement to fall back on; no fault) — which answers plain
     * mismatches or OKs, and whose committed-conflict disposition is
     * silent to this leader's term (rpcFollower.c), so this backstop
     * re-asks, and a later term's leader draws the floor; a log, store or
     * seat job that failed (no live state on the peer, the run re-posted,
     * every frame dropped unanswered); and a seat job that returned no
     * seat or a publication that was refused (the group has no seat on
     * the peer, which names both on its own diagnostic lines).  Every
     * exit that publishes a seat announces its floor, or its SEAT gate
     * names it to the next frame, so none of those reaches here. */
    if (needsSnapshot && node->consensus.leaderData.installAwait.kind !=
                             KRAFT_INSTALL_AWAIT_NONE) {
        const kraftInstallAwait *const aw =
            &node->consensus.leaderData.installAwait;
        leaderInFlightReading_ peerReading = {0};
        const bool peerExpired =
            aw->kind == KRAFT_INSTALL_AWAIT_PEER &&
            leaderInFlightExpired_(state, nowMs, aw->sinceMs, aw->beatMark,
                                   &peerReading);
        if (!peerExpired) {
            kraftNoteCatchupDeclinedInFlight();
            return;
        }
        leaderInFlightBackstopFired_(
            state, node, node->consensus.leaderData.installFloor, &peerReading,
            "the peer refused an install to re-host and no seat of it "
            "answered for the followers' election lower bound");
        leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_BACKSTOP);
    }
    if (needsSnapshot) {
        kraftRpcUniqueIndex bound = 0;
        kraftStateSnapshotBoundRead(state, &bound, NULL, NULL);
        const uint64_t floor = node->consensus.leaderData.installFloor;
        const kraftRpcUniqueIndex minCovered =
            (uint64_t)bound > floor ? bound : (kraftRpcUniqueIndex)floor;
        bool (*const ship)(struct kraftState *, kraftNodeId,
                           kraftRpcUniqueIndex, uint64_t) =
            state->internals.snapshot.ship_install;
        state->installRequestSeq += 1;
        const uint64_t request = state->installRequestSeq;
        /* THE TAKE IS COUNTED BY THE RELEASE THAT ADMITTED IT, before the
         * hook (a refused hook counts a withdrawn request), and the cause
         * resets to FRESH (kraftInstallDriveCause). */
        const uint8_t cause = node->consensus.leaderData.installDriveCause <
                                      (uint8_t)KRAFT_INSTALL_DRIVE__COUNT
                                  ? node->consensus.leaderData.installDriveCause
                                  : (uint8_t)KRAFT_INSTALL_DRIVE_FRESH;
        node->consensus.leaderData.installDriveCause =
            (uint8_t)KRAFT_INSTALL_DRIVE_FRESH;
        leaderCountOne_(&node->consensus.leaderData.installRequestTotal[cause]);
        node->consensus.leaderData.installRequest = request;
        node->consensus.leaderData.installMinCovered = (uint64_t)minCovered;
        node->consensus.leaderData.installArmStamp =
            0; /* RESERVED: none sent */
        if (!ship || !ship(state, node->nodeId, minCovered, request)) {
            leaderInstallRetire_(state, node);
            leaderInstallAwaitSet_(state, node, KRAFT_INSTALL_AWAIT_BEAT, 0);
            D("INSTALL owed to node %" PRIu64 " at >= %" PRIu64
              " and not taken (%s) — re-driven by the drain",
              (uint64_t)node->nodeId, (uint64_t)minCovered,
              ship ? "the producer refused the request"
                   : "no ship_install hook");
            if (flagged) {
                atomic_store_explicit(
                    &node->consensus.leaderData.catchupPending, true,
                    memory_order_release);
            }
            return;
        }
        LEADER_LOG("INSTALL request %" PRIu64 " to node %" PRIu64
                   " covering >= %" PRIu64 " taken — RESERVED until the "
                   "producer answers",
                   request, (uint64_t)node->nodeId, (uint64_t)minCovered);
        return;
    }

    /* A PEER WHOSE LAST ANSWER TOOK NOTHING is shipped nothing until it
     * answers again (`catchupResumeBeat`, kraft.h): the reply that declined
     * the batch stamped the mark and raised no flag, and the peer's next
     * reply clears it in the reply arm, so every drive meanwhile — a
     * broadcast that skips the peer, a read round's or a transfer
     * re-drive's drain — reads one compare here and returns.  The beat
     * releases a peer that answers nothing after declining: at or past it
     * the mark is consumed and the drive ships as on a flag.  A beat may
     * never come while inline heartbeat passes keep re-arming the timer,
     * which is why the reply, not the beat, is the release.
     *
     * A PEER WHOSE BATCH WAS LOST ON ITS LINK is shipped nothing for one
     * frame of cadence (`catchupLostAtMs`, kraft.h), and no reply releases
     * it: such a peer still answers every read round's and transfer
     * re-drive's broadcast, so a re-ship per answer would ship at their
     * rate.  One heartbeat interval on the monotone clock, or one timer
     * beat, whichever comes first — the millisecond unit releases under
     * beat suppression, the beat unit where the cadence runs on a clock
     * this library cannot read.  A rate limiter: it retires nothing. */
    /* A PEER THAT ANNOUNCED ITS PARTICIPATION PAUSED is owed no entry
     * batch (leaderPeerWithholdsAppends_): it withholds appends exactly
     * as a full window does, and a batch shipped to it is answered at
     * its start and shipped again at the next drive.  AFTER the install
     * arms, by design: a paused peer below the bound is still installed
     * (its install path reads no participation).  Counted per drive on
     * the withholds-appends rail, as the window's decline is at the
     * head.  Its clearing frame — the first OK it sends ACTIVE, below
     * the frontier — raises the flag and the next drive ships. */
    if (kraftNodeParticipationAcquire(node) == KRAFT_PARTICIPATION_PAUSED) {
        kraftNoteCatchupDeclinedPeerWindowFull();
        if (flagged) {
            kraftLogLine("[KRAFT-CATCHUP] drive declined group=%" PRIu64
                         " peer=%" PRIu64 " match=%" PRIu64
                         " — the peer announced its participation PAUSED "
                         "and withholds appends; its first frame sent "
                         "ACTIVE resumes the drive\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)node->nodeId,
                         (uint64_t)atomic_load_explicit(
                             &node->consensus.leaderData.matchIndex,
                             memory_order_relaxed));
        }
        return;
    }
    bool evidence = flagged;
    const uint64_t resumeBeat = node->consensus.leaderData.catchupResumeBeat;
    if (resumeBeat != 0) {
        if (beats < resumeBeat) {
            return;
        }
        node->consensus.leaderData.catchupResumeBeat = 0;
        evidence = true;
    }
    const uint64_t lostAt = node->consensus.leaderData.catchupLostAtMs;
    if (lostAt != 0) {
        const uint64_t lostAge = nowMs > lostAt ? nowMs - lostAt : 0;
        if (lostAge < kraftLeaderHeartbeatIntervalMs(state) &&
            beats <= node->consensus.leaderData.catchupLostBeat) {
            return;
        }
        node->consensus.leaderData.catchupLostAtMs = 0;
        node->consensus.leaderData.catchupLostBeat = 0;
        evidence = true;
    }

    /* THE UNFLAGGED ARM SHIPS ONLY WHAT WAS NEVER SENT
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES): the record
     * (`nextIndex`) rides the sends, so `nextIndex <= frontier` names an
     * entry this peer was not sent — after a walk whose flagged drive
     * shipped nothing, after a declined batch's re-anchor — while the
     * match alone names only what the peer has not yet PROVEN, which
     * under pipelining is one round trip of every peer's frames, and a
     * drive on the match re-shipped that window to every peer at every
     * beat.  The frontier memory (`lastCatchupThroughIndex`) stays: a
     * drive that shipped toward this frontier is not repeated until the
     * frontier moves.  A flag, a resume beat or a LOST release is
     * evidence and ships regardless; with the in-flight gate above
     * standing in front of both arms, no arm can drive an unbounded
     * rate.  The ship still anchors at the MATCH: the builder re-bases
     * the record to match + 1 and encodes from there. */
    const kraftRpcUniqueIndex match = atomic_load_explicit(
        &node->consensus.leaderData.matchIndex, memory_order_relaxed);
    const kraftRpcUniqueIndex record = atomic_load_explicit(
        &node->consensus.leaderData.nextIndex, memory_order_acquire);
    const uint64_t lastThrough =
        node->consensus.leaderData.lastCatchupThroughIndex;
    if (!evidence &&
        !(record <= frontier && (uint64_t)frontier > lastThrough)) {
        return;
    }

    node->consensus.leaderData.lastCatchupThroughIndex = (uint64_t)frontier;
    const kraftCatchupShipVerdict shipped = kraftRpcLeaderCatchupShip(
        state, node, match, KRAFT_CATCHUP_MAX_BYTES_PER_BATCH);
    if (shipped == KRAFT_CATCHUP_READ_FAILED) {
        /* A READ FAILED and nothing went out: this drive consumed neither
         * the flag nor the frontier, since a peer whose repair a failed
         * read stopped is still owed it.  The frontier memory goes back
         * and the flag is raised again, so the next deferred drain drives
         * the same batch. */
        node->consensus.leaderData.lastCatchupThroughIndex = lastThrough;
        atomic_store_explicit(&node->consensus.leaderData.catchupPending, true,
                              memory_order_release);
        return;
    }
    if (shipped != KRAFT_CATCHUP_SHIPPED) {
        /* NOTHING WENT OUT — the builder encoded no entry (the benign
         * caught-up-since-the-flag class, a truncation, or a refusal),
         * so there is no outstanding batch and no reply is coming.
         * Stamping one here would silence this peer's repair until its
         * next answer on the strength of a frame that does not exist. */
        return;
    }
    /* THE BATCH'S IDENTITY, for the retirement test on the reply path,
     * is the SEND STAMP its frame carried: kraftRpcSendSingle minted it
     * and recorded it in the per-peer send record just now, so it is read
     * from there, never from the state's sequence (which may name a later
     * frame, or for an unstamped frame an earlier one).  This drive is
     * reached only from the replication sets' walks — a broadcast's skip
     * arm and the drain — so the peer is a member and the frame is
     * stamped; the departing member's last catch-up bypasses this drive
     * and writes no slot.
     *
     * `From` IS THE PREFIX THE BATCH ASSERTED (kraft.h), which is not
     * always the match point: the builder clamps a start below this log's
     * CUT bound up to the bound and records the start it used as
     * `nextIndex = prefix + 1` before it returns (a peer whose record
     * names match 0 under a new leadership is anchored at the bound).
     * Read back from that write, so the batch's own answer at the
     * anchored pair reads as the decline it is. */
    /* From is the BUILDER'S OWN ANCHOR (catchupBuilderFrom), never the
     * record read back: a batch that reached the frontier has already
     * moved the record to its last encoded index + 1
     * (INV-FOLLOWER-LEG-PACED-BY-ACKS-NOT-BY-BATCHES), and the slot must
     * still read the batch's own answer at its start as the decline it
     * is. */
    node->consensus.leaderData.catchupInFlightFrom =
        node->consensus.leaderData.catchupBuilderFrom;
    node->consensus.leaderData.catchupInFlightThrough = (uint64_t)frontier;
    node->consensus.leaderData.catchupInFlightSendStamp =
        node->consensus.leaderData.lastRealAppendSendStamp;
    node->consensus.leaderData.catchupInFlightSinceMs = nowMs ? nowMs : 1;
    LEADER_LOG(
        "CATCHUP SHIPPED group=%" PRIu64 " peer=%" PRIu64 " from=%" PRIu64
        " through=%" PRIu64 " stamp=%" PRIu64 " beats=%" PRIu64 " ms=%" PRIu64,
        (uint64_t)(uintptr_t)state->userData, (uint64_t)node->nodeId,
        node->consensus.leaderData.catchupInFlightFrom,
        node->consensus.leaderData.catchupInFlightThrough,
        node->consensus.leaderData.catchupInFlightSendStamp, beats, nowMs);
}

/* THE DEFERRED-CATCHUP DRAIN — the owner-side act behind the heartbeat
 * above, at cadence, draining the flags the reply handlers raised: a
 * reply handler only FLAGS, because encoding a batch inside the
 * handler starved inbound frames (the self-sustaining stale-leader
 * wedge).  A submit's own entries need no drain: the mint, the append
 * and the broadcast are one owner act (kraftRpcSendBroadcast inside
 * the mint), and the broadcast drives every peer it skips as behind
 * through the same per-peer drive (kraftRpcLeaderDriveCatchupOne).  What
 * is left to the beat is the peer no write reaches: an idle leader's
 * flagged peers, and the peer whose last answer took nothing.
 *
 * BEHIND IS BEHIND, however it was learned.  A peer whose matchIndex
 * trails this leader's frontier is shipped one bounded batch from its
 * OWN matchIndex whether a reply flagged it or a submit's broadcast just
 * skipped it: "this peer does not have the tail" is the same predicate
 * the reply-driven backstop already uses, so no new wire shape enters
 * the system.  At most ONE bounded batch per peer per call (byte +
 * entry-count caps in the builder), shipping from matchIndex, which is
 * always a safe prefix start; the follower's next reply re-drives it
 * if it is still behind, so repair converges batch by batch.
 *
 * AND AT MOST ONE OUTSTANDING, which is the part this comment used to
 * get wrong.  It read: "under a write burst faster than one round trip,
 * consecutive drains can re-ship an unacked prefix — the same
 * redundancy the reply-driven backstop has always had, bounded by the
 * same caps."  The caps do NOT bound it: they bound one batch, while
 * the number of batches was one per tick pass plus one per submit, and
 * the redundancy therefore GREW with the lag.  Measured on a three-node
 * cluster, two peers exchanged over a gigabyte to carry ~9,000 entries
 * — 117x and 150x the honest payload — while the third voter of the
 * same two groups, on the same host, exchanged 13 MB and stayed
 * current.  INV-CATCHUP-BOUNDED-REPAIR is the correction and
 * leaderCatchupDriveOne_ enforces it on every pass. */
static void leaderDrainVisit_(kraftState *state, kraftNode *node, bool inOld,
                              bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    (void)ctx;
    if (node->isOurself) {
        return;
    }
    /* THE DRAIN IS THE TRANSIENT CLASS'S RELEASE, by name: an install
     * repair that failed for a reason no event of this group ends is
     * re-asked here and nowhere else (kraftInstallAwait, kraft.h).  The
     * STORE class is not the drain's: no beat changes a store, and its
     * release is the store edge (kraftLeaderInstallStoreEdge). */
    if (node->consensus.leaderData.installAwait.kind ==
        KRAFT_INSTALL_AWAIT_BEAT) {
        leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_DRAIN);
    }
    /* The admission — the flag exchange, the in-flight gate, the
     * declined-batch hold, the frontier memory and the ship — is
     * leaderCatchupDriveOne_'s, one function for every member of either
     * run, a learner included. */
    leaderCatchupDriveOne_(state, node);
}

void kraftRpcLeaderDrainDeferredCatchup(kraftState *state) {
    if (!state || !IS_LEADER(state->self)) {
        return;
    }
    /* The REPLICATION sets, each peer once (kraftReplicationForEachNode):
     * catch-up follows the same fan-out as the heartbeat, so a member an
     * in-flight round removes keeps being repaired until that round's END
     * commits.  The drain is reached from the timer, a leadership
     * transfer and the promotion, so the walk holds the node readers
     * itself. */
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderDrainVisit_, NULL);
}

/* ONE PEER'S DRIVE, for the act that has just learned it is behind —
 * contract in rpc.h (INV-BEHIND-REPAIRED-BY-ITS-ACT).  The same
 * function the drain runs per peer, so the two acts cannot drift.  A
 * peer that needs an install is driven here too: its slot holds at most
 * one request, and a declined request's install await declines every
 * later drive in O(1) until its own release re-drives it, so a write
 * stream re-asks nothing. */
void kraftRpcLeaderDriveCatchupOne(kraftState *state, kraftNode *node) {
    if (!state || !node || node->isOurself || !IS_LEADER(state->self)) {
        return;
    }
    leaderCatchupDriveOne_(state, node);
}

/* THE MEMBER FENCE — contract in rpc.h.  One walk of the drain's sets;
 * in the LIVE mode the silence is read once per peer from its own stamp
 * (an aliased peer is one object in both runs, so the walk's node IS the
 * peer a by-id resolve would find) against one `now` taken before the
 * walk, and is not asked of a peer whose install is ARMED; the
 * ALL_MEMBERS mode counts every voter of a run that names it, heard or
 * not, and a learner once this leader has heard from it. */
typedef struct leaderCutFenceWalk_ {
    uint64_t nowMs;
    uint64_t liveWithinMs;
    uint64_t fence;
    bool allMembers;
    kraftNodeId holder; /* the peer the fence is read at, 0 with none */
} leaderCutFenceWalk_;

static void leaderCutFenceVisit_(kraftState *state, kraftNode *node, bool inOld,
                                 bool inNew, void *ctx) {
    leaderCutFenceWalk_ *const walk = (leaderCutFenceWalk_ *)ctx;
    if (node->isOurself) {
        return;
    }
    const uint64_t contact = (uint64_t)kraftNodeLastContactAcquire(node);
    /* THE SLOT, read once, BEFORE the silence test (contract in rpc.h):
     * an ARMED install is held heard or not. */
    const kraftLeaderSlotState slot = leaderSlotStateOf_(node);
    if (walk->allMembers) {
        /* A LEARNER NEVER HEARD FROM HOLDS NO FENCE: this leader fed it
         * nothing; when it first answers it is installed if its control
         * state is empty, or owes a re-host at its next boot.  A VOTER
         * holds at its match heard or not: it was fed to be promoted, or
         * seated by genesis, so it may hold entries this leader's record
         * cannot see, and it is fed on return. */
        const bool voter = (inOld && kraftNodeIsVoterIn(node, KRAFT_RUN_OLD)) ||
                           (inNew && kraftNodeIsVoterIn(node, KRAFT_RUN_NEW));
        if (contact == 0 && !voter) {
            return;
        }
    } else if (slot != KRAFT_LEADER_SLOT_ARMED &&
               slot != KRAFT_LEADER_SLOT_SHIPPING &&
               (contact == 0 ||
                (walk->nowMs > contact ? walk->nowMs - contact : 0) >=
                    walk->liveWithinMs)) {
        /* Not live: the cut follows the rule without it.  AN ARMED OR
         * SHIPPING INSTALL IS NOT JUDGED BY SILENCE: its payload is on the
         * link, and a peer answers no frame while the chunks of a long transfer
         * drain ahead of the heartbeats queued behind them, so its silence
         * there says nothing about the peer.  It is held until its own
         * answer, its loss on the link or its record's reset retires the
         * slot, or the replication sets drop the peer. */
        return;
    }
    /* AN INSTALL IN THE SLOT IS FENCED AT THE COVERED FLOOR ITS REQUEST
     * ASKED, RESERVED or ARMED: the producer covers at least that floor,
     * so a cut at or below it keeps every entry the installed member is
     * fed next.  A RESERVED one is held too: a cut between the
     * production's read and its READY answer would pass the covered index,
     * and the INSTALL_OK would owe the member another install.  The
     * ALL_MEMBERS walk EXCLUDES a RESERVED install: an embedder may raise
     * from that walk the very floor a parked production waits on. */
    uint64_t need = 0;
    switch (slot) {
    case KRAFT_LEADER_SLOT_RESERVED:
        if (walk->allMembers) {
            return;
        }
        need = node->consensus.leaderData.installMinCovered;
        break;
    case KRAFT_LEADER_SLOT_SHIPPING:
    case KRAFT_LEADER_SLOT_ARMED:
        need = node->consensus.leaderData.installMinCovered;
        break;
    case KRAFT_LEADER_SLOT_EMPTY:
    case KRAFT_LEADER_SLOT_BATCH:
    case KRAFT_LEADER_SLOT__COUNT:
        if (kraftSnapshotNodeNeedsSnapshot(state, node)) {
            return; /* owed an install: entries cannot feed it */
        }
        need = (uint64_t)atomic_load_explicit(
            &node->consensus.leaderData.matchIndex, memory_order_acquire);
        break;
    }
    if (need < walk->fence) {
        walk->fence = need;
        walk->holder = node->nodeId;
    }
}

uint64_t kraftLeaderCutFenceIndex(kraftState *state,
                                  kraftLeaderCutFenceMode mode,
                                  kraftNodeId *out_holder) {
    if (out_holder) {
        *out_holder = 0;
    }
    if (!state || !state->self) {
        return KRAFT_LEADER_CUT_FENCE_NONE;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftLeaderCutFenceIndex");
    if (!IS_LEADER(state->self)) {
        return KRAFT_LEADER_CUT_FENCE_NONE;
    }
    leaderCutFenceWalk_ walk = {
        /* The LIVE walk's silence, on the intake clock: a peer whose
         * reply waits in the embedder's queue is not dropped from it. */
        .nowMs = kraftStateIntakeMs(state),
        .liveWithinMs = kraftElectionTimeoutMinMs(state),
        .fence = KRAFT_LEADER_CUT_FENCE_NONE,
        .allMembers = mode == KRAFT_LEADER_CUT_FENCE_ALL_MEMBERS,
    };
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderCutFenceVisit_, &walk);
    if (out_holder) {
        *out_holder = walk.holder;
    }
    return walk.fence;
}

/* THE EMBEDDER'S ANSWER TO A RESERVED INSTALL — contract in rpc.h.
 *
 * WHY ON THE OWNER.  An install at the leader's tail is answered by the
 * peer within milliseconds of the frame, and its reply is processed by
 * the state's owner (the reply arms above).  The answer is an owner act
 * too, so the answer and the reply are serialized by the owner's
 * program order: answer first, the slot is armed and the reply retires
 * it; reply first, the record no longer holds the request and the
 * answer is dropped.  Arming from anywhere else would leave a window
 * between "the record holds this request" and the stamp in which the
 * reply retires the slot — and the stamp would then re-arm a slot
 * nothing will ever answer (a caught-up peer's heartbeat OKs advance
 * nothing), so a reply that came would be counted lost.  The
 * catch-up drain never writes the in-flight stamp while the reservation
 * stands (it ships no batch then), so the reservation partitions the
 * stamp's writers. */
bool kraftLeaderInstallAnswered(kraftState *state, kraftNodeId peer,
                                uint64_t request,
                                const kraftInstallAnswer *answer) {
    if (!state || !state->self || request == 0 || !answer) {
        return false;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftLeaderInstallAnswered");
    if (!IS_LEADER(state->self)) {
        LEADER_LOG("install answer for request %" PRIu64
                   " dropped: this state no longer leads",
                   request);
        return false;
    }
    kraftNode *const node = kraftStateResolvePeer(state, peer);
    if (!node || node->isOurself) {
        return false;
    }
    const kraftLeaderSlotState slot = leaderSlotStateOf_(node);
    /* EACH ANSWER NAMES THE STATE IT ANSWERS: READY a RESERVED request,
     * RANGE a SHIPPING one with a range asked, DECLINED either — a
     * production that produced nothing, or a range the embedder can no
     * longer send from the payload it holds (the payload is lost to it),
     * which ends the ship: a slot is never left asking for a range no
     * retry can send.  Any other is an answer to a slot that moved on —
     * retired by a reply, a seed or a step-down — and is dropped. */
    const bool rangeOwed = slot == KRAFT_LEADER_SLOT_SHIPPING &&
                           node->consensus.leaderData.shipRangeAsked;
    const bool answers = node->consensus.leaderData.installRequest == request &&
                         (answer->kind == KRAFT_INSTALL_ANSWER_RANGE ? rangeOwed
                          : answer->kind == KRAFT_INSTALL_ANSWER_DECLINED
                              ? rangeOwed || slot == KRAFT_LEADER_SLOT_RESERVED
                              : slot == KRAFT_LEADER_SLOT_RESERVED);
    if (!answers) {
        LEADER_LOG("install answer for request %" PRIu64 " to node %" PRIu64
                   " dropped: the record no longer holds that request in "
                   "the state the answer names",
                   request, (uint64_t)peer);
        return false;
    }
    if (answer->kind == KRAFT_INSTALL_ANSWER_RANGE) {
        /* RANGE: the range's chunks are enqueued through `through`, and
         * the RANGE STAMP is the send-stamp sequence now: every
         * AppendEntries this state mints after it queues behind those
         * chunks (`shipRangeStamp`, kraft.h; leaderShipJudgeReply_).  A
         * range that enqueued nothing leaves sent where it stood; the next
         * drive asks again. */
        const uint64_t size = node->consensus.leaderData.shipSize;
        const uint64_t through =
            answer->through > size ? size : answer->through;
        node->consensus.leaderData.shipRangeAsked = false;
        if (through > node->consensus.leaderData.shipSentThrough) {
            node->consensus.leaderData.shipSentThrough = through;
        }
        node->consensus.leaderData.shipRangeStamp =
            state->readIndex.sendStampSeq;
        return true;
    }
    const bool ready = answer->kind == KRAFT_INSTALL_ANSWER_READY &&
                       answer->shipId != 0 && answer->sizeBytes != 0 &&
                       answer->chunkBytes != 0;
    if (!ready) {
        /* DECLINED (a READY naming no payload is one of the transient
         * class): nothing was produced, or the payload a ship was asked a
         * range of can no longer be sent.  The slot is retired — a ship's
         * end is called with it — the
         * request's evidence stays, and what the repair now waits on is
         * recorded (kraftInstallAwait): the index this leader must apply
         * through, the store's next completed pass, or the transient
         * class.  An index this leader has ALREADY applied through — its
         * apply passed it between the production's read and this answer,
         * both acts of this owner — drives the peer now, so no apply edge
         * is lost to the order of the two. */
        const bool declined = answer->kind == KRAFT_INSTALL_ANSWER_DECLINED;
        const uint64_t awaitIndex = declined ? answer->awaitIndex : 0;
        leaderInstallRetire_(state, node);
        atomic_store_explicit(&node->consensus.leaderData.catchupPending, true,
                              memory_order_release);
        if (awaitIndex == 0) {
            leaderInstallAwaitSet_(state, node,
                                   declined && answer->store
                                       ? KRAFT_INSTALL_AWAIT_STORE
                                       : KRAFT_INSTALL_AWAIT_BEAT,
                                   0);
        } else if (awaitIndex <= leaderAppliedThrough_(state)) {
            leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_APPLY);
            leaderInstallDriveNow_(state, node);
        } else {
            leaderInstallAwaitSet_(state, node, KRAFT_INSTALL_AWAIT_INDEX,
                                   awaitIndex);
        }
        LEADER_LOG("install request %" PRIu64 " to node %" PRIu64
                   " declined by the producer — awaiting %" PRIu64,
                   request, (uint64_t)peer, awaitIndex);
        return declined;
    }
    /* READY: the payload is produced and held by the embedder.  Nothing is
     * on the wire and nothing is stamped: the slot is SHIPPING, and the
     * first range is asked now.  The ship is counted here, once per
     * payload produced, whatever becomes of its chunks. */
    node->consensus.leaderData.shipId = answer->shipId;
    node->consensus.leaderData.shipSize = answer->sizeBytes;
    node->consensus.leaderData.shipChunk = answer->chunkBytes;
    node->consensus.leaderData.shipSentThrough = 0;
    node->consensus.leaderData.shipAckedThrough = 0;
    node->consensus.leaderData.shipRangeStamp = 0;
    node->consensus.leaderData.shipRangeAsked = false;
    kraftNoteInstallShipped();
    leaderCountOne_(&node->consensus.leaderData.installShippedRecord);
    LEADER_LOG("install request %" PRIu64 " to node %" PRIu64
               " covering >= %" PRIu64 " READY: ship %" PRIu64 ", %" PRIu64
               " bytes in chunks of %" PRIu32 " — the slot is shipping",
               request, (uint64_t)peer,
               node->consensus.leaderData.installMinCovered, answer->shipId,
               answer->sizeBytes, answer->chunkBytes);
    leaderShipDrive_(state, node);
    return true;
}

/* THE STORE EDGE — contract in rpc.h.  One walk of the replication sets:
 * every STORE await is released under its own cause and its peer driven. */
static void leaderStoreEdgeVisit_(kraftState *state, kraftNode *node,
                                  bool inOld, bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    (void)ctx;
    if (node->isOurself || node->consensus.leaderData.installAwait.kind !=
                               KRAFT_INSTALL_AWAIT_STORE) {
        return;
    }
    leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_STORE);
    leaderInstallDriveNow_(state, node);
}

void kraftLeaderInstallStoreEdge(kraftState *state) {
    if (!state || !state->self) {
        return;
    }
    (void)kraftStateOwnerNoteEntry(state, "kraftLeaderInstallStoreEdge");
    if (!IS_LEADER(state->self)) {
        return;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderStoreEdgeVisit_, NULL);
}

/* THE INSTALL'S END outside a reply — contract in rpc.h.  The slot that
 * holds an install is retired whole, in any of its states: a ship's
 * payload is released (ship_end), and a RESERVED request's later answer
 * finds a record that no longer holds it and is dropped, which the
 * embedder reads as a payload nobody took.  A slot with nothing behind it
 * can ship nothing, and the record is seeded before it is read again (the
 * next promotion, a re-seat, or never for a parked member). */
void kraftLeaderShipEndNode(kraftState *state, kraftNode *node) {
    if (!state || !node ||
        (node->consensus.leaderData.shipId == 0 &&
         node->consensus.leaderData.installRequest == 0 &&
         node->consensus.leaderData.installMinCovered == 0)) {
        return;
    }
    leaderInstallRetire_(state, node);
}

static void leaderShipsEndVisit_(kraftState *state, kraftNode *node, bool inOld,
                                 bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    (void)ctx;
    if (!node->isOurself) {
        kraftLeaderShipEndNode(state, node);
    }
}

void kraftLeaderShipsEndAll(kraftState *state) {
    if (!state || !state->self) {
        return;
    }
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderShipsEndVisit_, NULL);
}

/* THE APPLY EDGE — contract in rpc.h.  Two walks over the replication
 * sets, only when the state's minimum says some INDEX await may be due:
 * the first releases and drives every due peer, the second recomputes
 * the minimum over the awaits still standing (a drive may itself leave a
 * new INDEX await, which the second walk then counts).  Each walk visits
 * every peer once (kraftReplicationForEachNode); the two stay two, since
 * the minimum must read every await AFTER every release-and-drive. */
static void leaderApplyEdgeReleaseVisit_(kraftState *state, kraftNode *node,
                                         bool inOld, bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    const uint64_t ceiling = *(const uint64_t *)ctx;
    if (node->isOurself) {
        return;
    }
    const kraftInstallAwait *const aw =
        &node->consensus.leaderData.installAwait;
    if (aw->kind == KRAFT_INSTALL_AWAIT_INDEX && aw->index <= ceiling) {
        leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_APPLY);
        leaderInstallDriveNow_(state, node);
    }
}

static void leaderApplyEdgeLeastVisit_(kraftState *state, kraftNode *node,
                                       bool inOld, bool inNew, void *ctx) {
    (void)state;
    (void)inOld;
    (void)inNew;
    uint64_t *const least = (uint64_t *)ctx;
    if (node->isOurself) {
        return;
    }
    const kraftInstallAwait *const aw =
        &node->consensus.leaderData.installAwait;
    if (aw->kind == KRAFT_INSTALL_AWAIT_INDEX &&
        (*least == 0 || aw->index < *least)) {
        *least = aw->index;
    }
}

void kraftLeaderInstallAwaitApplyEdge(kraftState *state) {
    if (!state || state->installAwaitIndexMin == 0 || !state->self ||
        !IS_LEADER(state->self)) {
        return;
    }
    uint64_t ceiling = leaderAppliedThrough_(state);
    if (ceiling < state->installAwaitIndexMin) {
        return;
    }
    /* Reached from kraftApplyCommitted, which its re-drive also runs outside
     * any inbound frame's reader bracket: the walks hold the node readers. */
    KRAFT_NODE_READERS_HOLD(state);
    kraftReplicationForEachNode(state, leaderApplyEdgeReleaseVisit_, &ceiling);
    uint64_t least = 0;
    kraftReplicationForEachNode(state, leaderApplyEdgeLeastVisit_, &least);
    state->installAwaitIndexMin = least;
}

/* THE RECORD'S FIELDS, written in ONE place for every edge that seeds a
 * peer's record (rpcLeader.h, kraftLeaderPeerRecordSeed): the restart
 * edge, promotion, the first-contact seed and an embedder's re-seat of a
 * member out of the known-peers table.  Every edge writes the same
 * fields.  `catchupBuilderFrom` is cleared too — the builder overwrites
 * it before every read, so the clear is for one reading of the record,
 * never load-bearing.  Every consumer of a record is written from this
 * function, or the next field added to the record is the one that gets
 * forgotten.
 *
 * NO STAMP FLOOR GUARDS THE RESTART EDGE, because no answer of the
 * superseded process reaches this owner after the reset.  The embedder's
 * handshake claims the new incarnation in its peer registry, which
 * condemns every leg of the older one (the registry's supersede, pinned
 * by its self-test), BEFORE
 * it posts this reset, all in program order on the one transport loop
 * thread; its read pump closes a condemned stream before it decodes a
 * byte; and a frame decoded before the claim was posted to this owner's
 * FIFO before the reset and ran before it (groupOwner.h).  So every reply
 * judged after the reset was produced by the successor against its own
 * log: an OK passed the successor's own prev check and carries the
 * same-chain proof, a refusal names the successor's own position, and
 * the reply arms believe both as they believe any reply.  A re-seat out
 * of the known-peers table is covered by the same order: every frame of
 * the older incarnation was posted before the reset that condemned its
 * leg, so it ran before a later re-seat, and a reset posted after the
 * re-seat reaches the seated object. */
void kraftLeaderPeerRecordSeed(kraftState *state, kraftNode *node,
                               kraftRpcUniqueIndex frontier) {
    /* A SHIP THE PAST PRODUCED ENDS WITH ITS RECORD: its payload is
     * released before the fields that name it go. */
    leaderShipEnd_(state, node);
    atomic_store_explicit(&node->consensus.leaderData.matchIndex, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&node->consensus.leaderData.nextIndex, frontier + 1,
                          memory_order_relaxed);
    /* THE VISIBLE FRONTIER RESETS WITH THE MATCH: a peer that
     * returns with a shorter store must not keep a store-visible record
     * above what it holds — the every-voter-visible check reads it. */
    atomic_store_explicit(&node->consensus.leaderData.visibleIndex, 0,
                          memory_order_release);
    /* A NEW STINT REMEMBERS NOTHING ABOUT SENDS IT DID NOT MAKE: the
     * frontier memory and the drive's flag go with the record. */
    node->consensus.leaderData.lastCatchupThroughIndex = 0;
    atomic_store_explicit(&node->consensus.leaderData.catchupPending, false,
                          memory_order_release);
    /* THE ECHO STAMP, cleared so the record reads as this edge's own; no
     * confirmation rests on the clear.  Stamps are monotone per state, so
     * a readIndex round armed after this edge has its arm stamp above
     * every echo recorded before it, and only an echo above a round's arm
     * stamp confirms it. */
    node->consensus.leaderData.lastEchoedSendStamp = 0;
    /* THE OUTSTANDING BATCH AND ITS HOLDS: a batch this edge's past put
     * on the wire is answered to nobody this edge knows — its reply names
     * a term that is gone or an incarnation that is — and a stamp
     * carried across would suppress the first repair drive for as long
     * as the peer is silent. */
    node->consensus.leaderData.catchupInFlightSinceMs = 0;
    node->consensus.leaderData.catchupInFlightThrough = 0;
    node->consensus.leaderData.catchupInFlightFrom = 0;
    node->consensus.leaderData.catchupInFlightSendStamp = 0;
    node->consensus.leaderData.catchupBuilderFrom = 0;
    node->consensus.leaderData.catchupResumeBeat = 0;
    node->consensus.leaderData.catchupLostAtMs = 0;
    node->consensus.leaderData.catchupLostBeat = 0;
    /* THE INSTALL: an install the past shipped is answered to nobody this
     * edge knows (its answer is dropped by its request number and refused
     * by its term anyway); the peer re-reports any floor on its first
     * refusal; the await goes with it. */
    node->consensus.leaderData.installMinCovered = 0;
    node->consensus.leaderData.installArmStamp = 0;
    node->consensus.leaderData.installRequest = 0;
    node->consensus.leaderData.installFloor = 0;
    leaderInstallAwaitRelease_(node, KRAFT_INSTALL_DRIVE_FRESH);
    /* A NEW STINT: the installs shipped to the record count from 0, and
     * the record carries a fresh stint, so no owner take recorded before
     * this edge is copied onto the member's row (kraftMemberPeerColumns).
     * The object's request and loss counts are monotone and stand. */
    atomic_store_explicit(&node->consensus.leaderData.installShippedRecord, 0,
                          memory_order_release);
    atomic_store_explicit(&node->consensus.leaderData.stint,
                          kraftPeerStintMint(), memory_order_release);
    LEADER_LOG("peer record seeded node=%" PRIu64 " next=%" PRIu64,
               (uint64_t)node->nodeId, (uint64_t)(frontier + 1));
}

/* ── THE OBSERVED-RESTART RESET ─────────────────────────────────────
 *
 * ONE PEER'S replication record, re-initialised exactly as a promotion
 * re-initialises EVERY peer's — because the fact the embedder just
 * learned has the same consequence for this one peer that a fresh
 * leadership stint has for all of them: nothing this leader believes
 * about that peer's log survives the peer's restart.
 *
 * WHY IT IS NEEDED AT ALL.  The promotion walk (its seed of every record
 * through kraftLeaderPeerRecordSeed) is the ONLY other writer of a zeroed
 * matchIndex, and a leader that KEEPS its term across a follower's
 * restart never runs it again.  Under a power loss on a lying fsync the
 * returning peer's log is SHORTER than the record, so without this the leader
 * probes it back one heartbeat interval at a time — correct, but linear in the
 * gap.  With it the repair is one round trip after the handshake, which is the
 * arm that matters when several groups cross one restart with their leadership
 * intact.
 *
 * `lastEchoedSendStamp` is cleared with the record; the seed states why no
 * readIndex confirmation rests on that clear.
 *
 * A TRANSFER AIMED AT THE PEER ENDS HERE.  A transfer at READY had its
 * gate met by the target's match and its invitation's re-send arm reads
 * that record; at CATCHING_UP it waits on the same record.  The seed has
 * just zeroed it, so the episode's premise is gone: it is cancelled in
 * this act through the one terminal every transfer reaches
 * (kraftTransferLeadershipCancelLocked), which stamps its verdict and
 * lifts a READY freeze.  A transfer aimed at another peer is untouched.
 *
 * THREAD DISCIPLINE.  The embedder observes the restart on its
 * transport (the HELLO handshake) and posts this reset to the state's
 * owner, the writer of `leaderData`.  matchIndex and nextIndex are
 * `_Atomic` and written RELAXED; every other field here is a plain
 * owner field (kraft.h, at each declaration).  Each field is a per-peer
 * scalar whose consumers re-judge it
 * on their own next pass, and the repair that follows is driven by the
 * `catchupPending` level rather than by any ordering established here.
 * The record writes take no lock and need none — this writes no log, no
 * membership and no configuration.  The transfer cancel inside the reset
 * is the one exception, and it is the promotion path's own, taken from
 * the same owner thread: its verdict stamp nests the node-readers gate to
 * resolve the target (leadershipTransfer.c, transferStampLastLocked),
 * and when it lifts a READY freeze it publishes the log-transaction
 * terminal, which takes no lock and calls the embedder's kick
 * (kraftLogTxnWakePublish).
 *
 * Applies to a VOTER, a joint-round joiner or a LEARNER, since all
 * three carry the same record and all three can restart.  Returns true
 * iff a record was found and reset, so the embedder can count resets
 * against the incarnation changes that produced them. */
typedef struct leaderPeerRecordResetCtx_ {
    kraftNodeId nodeId;
    kraftRpcUniqueIndex frontier;
    bool reset;
} leaderPeerRecordResetCtx_;

/* One visit per peer: a peer aliased into both sets is reset once and
 * reported once (`reset` names the PEER, not the slot). */
static void leaderPeerRecordResetVisit_(kraftState *state, kraftNode *node,
                                        bool inOld, bool inNew, void *ctx) {
    (void)inOld;
    (void)inNew;
    leaderPeerRecordResetCtx_ *const c = (leaderPeerRecordResetCtx_ *)ctx;
    if (node->isOurself || node->nodeId != c->nodeId) {
        return;
    }
    kraftLeaderPeerRecordSeed(state, node, c->frontier);
    c->reset = true;
}

bool kraftLeaderPeerRecordResetOnRestart(kraftState *state,
                                         kraftNodeId nodeId) {
    /* NO ZERO REFUSAL HERE, and its absence is deliberate.
     * `kraftNodeId` 0 is kraft's sentinel for "no identity was decoded"
     * only where the id arrives ON THE WIRE — which is why
     * rpcNodesNameRequester guards its COMPARISONS with
     * `rpc->nodeId != 0`.  Here the id is the CALLER'S, naming a peer it
     * has just completed a handshake with, and the match below is
     * exact.  An id space legitimately starts at 0 (kraft's own cluster
     * harness numbers its nodes 0..n-1 and stores that as `nodeId`), so
     * a zero refusal here answers "no such record" about the perfectly
     * ordinary node 0.  The "nothing was decoded" refusal belongs at the
     * EMBEDDER boundary, where that is what a zero means, and
     * the embedder's peer-restart hook carries it. */
    if (!state || !state->self) {
        return false;
    }

    /* The leader's frontier, read the way every other consumer reads
     * it: one acquire load of the published index. */
    const kraftRpcUniqueIndex frontier =
        kraftNodeCurrentIndexAcquire(state->self);

    /* Runs on the state's owner from the posted HELLO reset, OUTSIDE an
     * inbound frame's reader bracket, and writes node fields: the walk
     * holds the gate — this one hold; the iterator takes
     * none of its own. */
    KRAFT_NODE_READERS_HOLD(state);

    /* WHY THE WALK IS TOTAL.  A leader's per-peer replication record is
     * a field of the `kraftNode` object, and a leader only ever holds
     * such an object in the REPLICATION sets — `NODES_OLD` always, plus
     * `NODES_NEW` while a joint round is open, which is exactly what
     * `kraftReplicationNodeSets` returns, learners included.  Those are
     * the same containers the heartbeat fan-out and the catch-up drain
     * iterate, so "a peer this leader replicates to" and
     * "a peer this walk reaches" are the same set by construction: a
     * record that exists is in one of them, and a peer in none of them
     * has no record for a restart to invalidate. */
    leaderPeerRecordResetCtx_ ctx = {
        .nodeId = nodeId, .frontier = frontier, .reset = false};
    kraftReplicationForEachNode(state, leaderPeerRecordResetVisit_, &ctx);
    const bool reset = ctx.reset;

    if (reset) {
        kraftNotePeerRecordResetOnRestart();
        LEADER_LOG("PEER RECORD RESET ON RESTART src=%" PRIu64
                   " matchIdx -> 0 nextIdx -> %" PRIu64
                   " — the peer's process restarted, so nothing this "
                   "leader believed about its log still stands",
                   (uint64_t)nodeId, (uint64_t)(frontier + 1));
        /* The transfer aimed at the restarted peer ends with its record
         * (the argument is at this section's head). */
        if (state->transfer.state != KRAFT_TRANSFER_NONE &&
            state->transfer.targetId == nodeId) {
            kraftLogLine("[KRAFT-TRANSFER] group=%" PRIu64
                         " the transfer to node %" PRIu64
                         " ends: the target's process restarted and its "
                         "record was reset\n",
                         (uint64_t)(uintptr_t)state->userData,
                         (uint64_t)nodeId);
            kraftTransferLeadershipCancelLocked(state);
        }
    }

    return reset;
}
