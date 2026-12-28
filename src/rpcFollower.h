#ifndef RPC_FOLLOWER_H
#define RPC_FOLLOWER_H

#include "rpc.h"

/* Internal API for event loop processing */
/* Internal API for Candidate to transition directly to Follower */
bool kraftRpcProcessFollower(kraftState *state, kraftRpc *rpc,
                             kraftRpcStatus *status);

/* THE ONE COMMITTED-CONFLICT DISPOSITION for a POSITION this log holds
 * by its pair whose chain digest the frame contradicts (rpcFollower.c,
 * followerCommittedConflict_): the frame names (d, s) with
 * `frameDigest`, this log holds (d, s) with `storedDigest`, so the two
 * prefixes through d differ at or below d while their terms there agree
 * — the same-term content divergence, whose verdict is HOLD (T == s).
 * The install arm's reach of it (rpc.c, rpcInstallReceive_), so a held
 * pair over another prefix is refused and held before the install hook
 * runs, never repaired onto the installer's lineage.  Refuses the frame;
 * returns false. */
bool kraftFollowerPositionConflict(kraftState *state, kraftRpc *rpc,
                                   kraftRpcStatus *status,
                                   kraftRpcUniqueIndex d, kraftTerm term,
                                   uint64_t storedDigest, uint64_t frameDigest);

#endif /* RPC_FOLLOWER_H */
