#include "proposalForward.h"
#include "rpc.h"
#include "rpcLeader.h"

/* Forwarded Write Proposal Implementation
 *
 * See proposalForward.h for the protocol contract.  Implementation
 * mirrors the forwarded ReadIndex (readIndex.c) byte-for-byte in
 * structure: request -> leader receive -> resp -> embedder hook.
 *
 * Decode discipline: read-then-advance (flexGetByType / flexGetUnsigned
 * then flexNext) — kraft's entry-coder convention.  Unknown / missing
 * trailing fields decode as zero/false rather than crashing, so an
 * older node receiving a newer frame degrades to a clean refusal. */

/* ===================================================================
 * Wire payloads (generic `entry` flex)
 *
 *   PROPOSAL_FORWARD:       [u64 requestId][bytes entryPayload]
 *   PROPOSAL_FORWARD_RESP:  [u64 requestId][u64 first][u64 last]
 *                           [u64 success(0|1)][u64 term]
 *
 * `term` is the term the leader minted [first, last] under.  The
 * requester needs it because durability is a property of the PAIR: it
 * will later ask whether the entry standing at its index is still the
 * one that was appended for it, and a range alone cannot answer that
 * after a leadership change (Raft Figure 8).  A frame that ends before
 * the field decodes 0, which every reader treats as "cannot prove"
 * rather than as a term.
 * =================================================================== */

/* Build + send a KRAFT_RPC_PROPOSAL_FORWARD_RESP back to the
 * requester.  Mirrors kraftReadIndexSendResp. */
static void kraftProposalForwardSendResp(kraftState *state,
                                         kraftNode *requester,
                                         uint64_t requestId,
                                         kraftRpcUniqueIndex first,
                                         kraftRpcUniqueIndex last,
                                         kraftTerm term, bool success) {
    if (!requester) {
        /* UNROUTABLE RESPONSE, and this one can hide a COMMITTED write:
         * the leader has already appended [first, last] through its
         * normal submit path by the time we get here, so a dropped
         * response leaves the requester awaiting a verdict for entries
         * that are on their way to commit.  kraft re-sends nothing and
         * deduplicates nothing: what the requester does about a missing
         * reply is its embedder's, and an embedder that retries must make
         * applying the entry idempotent, or a retry after this drop
         * appends it twice.  So the drop must not be invisible — a
         * proposal that vanishes between append and reply is otherwise
         * indistinguishable from one that never landed. */
        kraftNoteForwardRespUnroutable();
        kraftLogLine("[KRAFT-INTEGRITY] forwarded proposal response DROPPED: "
                     "requester is unresolvable (left the configuration, or "
                     "arrived without a source) — requestId=%" PRIu64
                     " range=[%" PRIu64 ", %" PRIu64 "] success=%d; those "
                     "entries may still commit while the requester waits\n",
                     (uint64_t)requestId, (uint64_t)first, (uint64_t)last,
                     (int)success);
        return;
    }
    kraftRpc reply = {0};
    kraftRpcPopulate(state, &reply);
    reply.cmd = KRAFT_RPC_PROPOSAL_FORWARD_RESP;
    reply.entry = flexNew();
    flexPushUnsigned(&reply.entry, requestId, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, (uint64_t)first, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, (uint64_t)last, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, success ? 1u : 0u, FLEX_ENDPOINT_TAIL);
    flexPushUnsigned(&reply.entry, (uint64_t)term, FLEX_ENDPOINT_TAIL);
    reply.len = flexBytes(reply.entry);
    kraftRpcSendSingle(state, &reply, requester);
    flexFree(reply.entry);
}

/* One-entry custom source for kraftRpcLeaderSendRpcCustomV2: the
 * forwarded payload IS the entry bytes, no per-entry iteration
 * state needed. */
typedef struct kraftProposalForwardOneEntry {
    const void *bytes;
    size_t len;
} kraftProposalForwardOneEntry;

static bool proposalForwardOneEntryGet(void *src_, size_t i, void **data,
                                       size_t *len) {
    kraftProposalForwardOneEntry *src = src_;
    if (!src || i != 0 || !data || !len) {
        return false;
    }
    *data = (void *)src->bytes;
    *len = src->len;
    return true;
}

bool kraftProposalForwardRequest(kraftState *state, uint64_t requestId,
                                 const void *bytes, size_t len) {
    if (!state) {
        return false;
    }
    /* No known leader, we ARE the leader (caller submits locally), or
     * nothing to ship.  Leader is snapshotted ONCE: this forward runs
     * on submit-path threads while the rpc-processing thread NULLs
     * state->leader on term adoption — re-loading at the send below
     * could hand kraftRpcSendSingle a NULL this check passed. */
    KRAFT_NODE_READERS_HOLD(state); /* snapshot and send, one hold */
    kraftNode *leader =
        kraftLeaderSnapshot(state, "kraftProposalForwardRequest");
    if (!leader || IS_LEADER(state->self) || !bytes || len == 0) {
        return false;
    }

    kraftRpc req = {0};
    kraftRpcPopulate(state, &req);
    req.cmd = KRAFT_RPC_PROPOSAL_FORWARD;
    req.entry = flexNew();
    flexPushUnsigned(&req.entry, requestId, FLEX_ENDPOINT_TAIL);
    flexPushBytes(&req.entry, bytes, len, FLEX_ENDPOINT_TAIL);
    req.len = flexBytes(req.entry);
    /* THE SEND OUTCOME IS THE ANSWER: a frame the transport refused never
     * left, so the caller's "nothing left this node" arm is TRUE for it
     * and answers at once rather than riding its await's budget. */
    const bool sent = kraftRpcSendSingle(state, &req, leader);
    flexFree(req.entry);
    D("ProposalForward %s: requestId=%" PRIu64 " bytes=%zu",
      sent ? "sent" : "REFUSED by the transport", requestId, len);
    return sent;
}

void kraftProposalForwardReceive(kraftState *state, kraftRpc *rpc) {
    uint64_t requestId = 0;
    const uint8_t *payload = NULL;
    size_t payloadLen = 0;

    if (rpc->entry) {
        flexEntry *cur = flexHead(rpc->entry);
        if (cur) {
            flexGetUnsigned(cur, &requestId);
            cur = flexNext(rpc->entry, cur);
        }
        if (cur) {
            databox box = {0};
            flexGetByType(cur, &box);
            if (box.type == DATABOX_BYTES ||
                box.type == DATABOX_BYTES_NEVER_FREE) {
                payload = box.data.bytes.start;
                payloadLen = (size_t)box.len;
            } else if (box.type == DATABOX_BYTES_EMBED) {
                payload = box.data.bytes.embed;
                payloadLen = (size_t)box.len;
            }
        }
    }

    /* Not the leader (or undecodable payload): reply failure
     * IMMEDIATELY so the requester's await resolves now rather than
     * hanging on a never-coming RESP; whether it re-routes is its
     * embedder's decision (kraft re-sends nothing). */
    if (!IS_LEADER(state->self) || !payload || payloadLen == 0) {
        D("ProposalForward refused: requestId=%" PRIu64
          " is_leader=%d payloadLen=%zu",
          requestId, (int)IS_LEADER(state->self), payloadLen);
        kraftProposalForwardSendResp(state, rpc->src, requestId, 0, 0,
                                     /*term=*/0, false);
        return;
    }

    /* Append through the NORMAL leader submit path.  CustomV2's mint +
     * append + broadcast is an act of the state's owner, and so is this
     * receive, so it is ordered against every other submit by the
     * owner's program order.
     * kraft copies the entry bytes during append — the rpc-owned
     * payload needs no lifetime extension past this call. */
    kraftProposalForwardOneEntry src = {.bytes = payload, .len = payloadLen};
    kraftRpcUniqueIndex first = 0;
    kraftRpcUniqueIndex last = 0;
    /* THE TERM THE APPEND WAS MINTED UNDER, taken from the append
     * itself rather than read back afterwards: this thread returns to
     * the recv loop and the leader's term can move, so a later read
     * would name the term the entries were OBSERVED under. */
    kraftTerm minted_term = 0;
    const bool ok = kraftRpcLeaderSendRpcCustomV2(
        state, &src, 1, proposalForwardOneEntryGet, NULL, &first, &last,
        &minted_term);

    D("ProposalForward appended: requestId=%" PRIu64 " ok=%d first=%" PRIu64
      " last=%" PRIu64,
      requestId, (int)ok, (uint64_t)first, (uint64_t)last);

    /* Reply immediately — commit is awaited on the REQUESTER (its own
     * local apply of [first..last] resolves the client reply), so the
     * leader holds no deferred per-forward state.  A refused append —
     * the embedder's admission (KRAFT_SUBMIT_REFUSAL_ADMISSION) among
     * them — leaves first = last = 0 and answers ok = false: the
     * not-appended response, after which the requester re-offers. */
    kraftProposalForwardSendResp(state, rpc->src, requestId, first, last,
                                 minted_term, ok);
}

void kraftProposalForwardRespReceive(kraftState *state, kraftRpc *rpc) {
    uint64_t requestId = 0;
    uint64_t firstU = 0;
    uint64_t lastU = 0;
    uint64_t successU = 0;
    uint64_t termU = 0;
    if (rpc->entry) {
        flexEntry *cur = flexHead(rpc->entry);
        if (cur) {
            flexGetUnsigned(cur, &requestId);
            cur = flexNext(rpc->entry, cur);
        }
        if (cur) {
            flexGetUnsigned(cur, &firstU);
            cur = flexNext(rpc->entry, cur);
        }
        if (cur) {
            flexGetUnsigned(cur, &lastU);
            cur = flexNext(rpc->entry, cur);
        }
        if (cur) {
            flexGetUnsigned(cur, &successU);
            cur = flexNext(rpc->entry, cur);
        }
        if (cur) {
            flexGetUnsigned(cur, &termU);
        }
    }

    if (state->internals.proposalForward.on_proposal_resp) {
        state->internals.proposalForward.on_proposal_resp(
            state, requestId, (kraftRpcUniqueIndex)firstU,
            (kraftRpcUniqueIndex)lastU, (kraftTerm)termU, successU != 0);
    } else {
        D("ProposalForward RESP (no embedder hook): requestId=%" PRIu64
          " first=%" PRIu64 " last=%" PRIu64 " term=%" PRIu64
          " success=%" PRIu64,
          requestId, firstU, lastU, termU, successU);
    }
}
