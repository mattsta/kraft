#include "serverKit.h"

#include "rpcLeader.h"

/* Connection control: telling a peer to go away.
 *
 * kraft sends a GOAWAY to a node a configuration change has left out
 * (after a departing member's farewell, and to the members of a new
 * configuration that is dropped).  It is ADVISORY: nothing in kraft acts
 * on receiving one beyond the generic stamps every frame gets, and no
 * embedder is required to.  A node learns its departure from committed
 * evidence (the farewell AppendEntries carrying the END, a NOT_A_MEMBER
 * refusal), never from this frame. */

void serverKitSendGoAway(kraftState *state, kraftNode *node) {
    D("Sending GOAWAY to node (%p).", (void *)node);
    kraftRpc finishHim = {0};
    kraftRpcPopulate(state, &finishHim);
    finishHim.cmd = KRAFT_RPC_GOAWAY;
    kraftRpcSendSingle(state, &finishHim, node);
}
