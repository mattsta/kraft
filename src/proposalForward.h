#ifndef KRAFT_PROPOSAL_FORWARD_H
#define KRAFT_PROPOSAL_FORWARD_H

#include "kraft.h"

/* ===================================================================
 * Forwarded write proposal (KRAFT_RPC_PROPOSAL_FORWARD / _RESP)
 *
 * A node holding only a follower replica of a group cannot append to
 * the replicated log.  Instead of refusing the write (or worse,
 * persisting it locally without consensus), it forwards the serialized
 * entry bytes it would have proposed to the group leader:
 *
 *   REQUESTER (follower)                  LEADER
 *   --------------------                  ------
 *   arm await(requestId)
 *   PROPOSAL_FORWARD{requestId, bytes} ->
 *                                         kraftRpcLeaderSendRpcCustomV2
 *                                           (append + broadcast, the
 *                                            SAME normal submit path,
 *                                            an act of the state's
 *                                            owner)
 *                            <- PROPOSAL_FORWARD_RESP{requestId,
 *                                                     first, last, ok,
 *                                                     term}
 *   resolve await -> requester then waits
 *   for its OWN local commit + apply of
 *   [first..last] before replying to the
 *   client (committed-consistent).
 *
 * The leader replies IMMEDIATELY after the append+broadcast — commit
 * is awaited on the requester via its local apply notification, so no
 * leader-side deferred tracking exists (unlike the forwarded
 * ReadIndex, whose confirmation is inherently leader-side).
 *
 * Structure mirrors the forwarded ReadIndex pair (readIndex.c) —
 * request/receive/resp-receive + an embedder hook
 * (internals.proposalForward.on_proposal_resp) for requester-side
 * correlation.
 * =================================================================== */

/* REQUESTER side: send a KRAFT_RPC_PROPOSAL_FORWARD to this group's
 * current leader carrying `requestId` + the serialized entry bytes
 * (the embedder's log-entry wire format — kraft treats it as opaque,
 * exactly like a kraftRpcLeaderSendRpcCustomV2 source entry).
 * Returns true if a request was sent (a leader is known and is not
 * ourself, and the payload is non-empty), false otherwise (caller
 * surfaces a bounded error / retries). */
bool kraftProposalForwardRequest(kraftState *state, uint64_t requestId,
                                 const void *bytes, size_t len);

/* LEADER side: handle an incoming KRAFT_RPC_PROPOSAL_FORWARD.  If we
 * are the group leader, append the carried entry bytes through the
 * normal custom-submit path and reply the assigned [first, last]
 * range; if not (or the payload fails to decode), reply success=false
 * immediately so the requester's await resolves instead of hanging.
 * kraft re-sends no forward and deduplicates none: a requester that
 * retries makes applying the entry idempotent itself. */
void kraftProposalForwardReceive(kraftState *state, kraftRpc *rpc);

/* REQUESTER side: handle an incoming KRAFT_RPC_PROPOSAL_FORWARD_RESP —
 * decode {requestId, first, last, success} and hand off to the
 * embedder hook (internals.proposalForward.on_proposal_resp) to
 * resolve the pending await. */
void kraftProposalForwardRespReceive(kraftState *state, kraftRpc *rpc);

#endif /* KRAFT_PROPOSAL_FORWARD_H */
