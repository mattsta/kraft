# Multi-Raft

A `kraftMultiRaft` is a registry of independent Raft groups hosted in one
process. Each group has its own `kraftState` (its own log, term, membership
and leader). The manager names the groups, looks them up by id, routes
submissions to the right state, and can rebalance leadership across them. It
does not move bytes between nodes and it does not drive any group's Raft
timers. Both of those stay with the embedder.

Source of truth: `src/multiRaft.h` (implementation in `src/multiRaft.c`).
For how to wire a `kraftState`'s hooks, see [Embedding kraft](../guides/embedding.md).

## How it works in kraft

- **The registry.** `kraftMultiRaftInit` allocates the group slot array once,
  sized to `config.maxGroups`, and never moves it afterwards. Creating a group
  past that capacity fails. A group, once inserted, is not moved or freed
  until `kraftMultiRaftFree`.
- **Group = descriptor + attached state.** `kraftMultiRaftCreateGroup`
  records the descriptor (`groupId`, replica ids) and
  leaves the group's `raft` slot `NULL`. The embedder allocates and
  initialises a `kraftState` (typically with `kraftStateInitRaft`), installs
  its `internals.*` hooks, and attaches it with `kraftMultiRaftSetGroupRaft`.
  kraft does not take ownership of the attached state.
- **Unhosting is a swap, not a removal.** To stop hosting a group, swap its
  state to `NULL` with `kraftMultiRaftSwapGroupRaft` and keep the registry
  entry. To host it again, attach a new state to the same entry.
- **Routing inbound frames is the embedder's job.** `kraftRpc` carries a
  `groupId` field (zero in single-group mode). kraft itself does not act on
  it. The embedder's receive path reads it, looks the group up with
  `kraftMultiRaftGetGroup`, and delivers the frame to that group's state on
  the state's owner (the thread named by `ownerId`, see `kraft.h`).
- **No manager tick.** The manager has no timer of its own. Each state's
  election and heartbeat timers are driven through that state's own timer
  hooks, and a rebalance pass runs only when the embedder calls
  `kraftMultiRaftRebalance`.

## Types

| Type                   | Meaning                                                                                                |
| ---------------------- | ------------------------------------------------------------------------------------------------------ |
| `kraftGroupId`         | `uint64_t` group identifier (a range or partition id).                                                 |
| `kraftReplicaId`       | `uint64_t` replica identifier within a group. 0 is a legal id.                                         |
| `kraftGroupState`      | `KRAFT_GROUP_CREATING` while being registered, then `KRAFT_GROUP_ACTIVE`.                              |
| `kraftGroupDescriptor` | `groupId`, `state`, `epoch` (1 at creation), `replicas`/`replicaCount`. The leader is not stored here. |
| `kraftGroup`           | `descriptor`, the `_Atomic` `raft` slot, `appData` (embedder-owned) and `active`.                      |
| `kraftMultiRaftConfig` | Capacity and load-balancing settings (see below).                                                      |
| `kraftMultiRaft`       | The manager. The embedder provides its storage and passes it to `kraftMultiRaftInit`.                  |

### Configuration

`kraftMultiRaftConfig kraftMultiRaftConfigDefault(void)` returns the defaults
below. Passing `NULL` to `kraftMultiRaftInit` uses them too.

| Field                  | Default macro                          | Value |
| ---------------------- | -------------------------------------- | ----- |
| `maxGroups`            | `KRAFT_MULTI_DEFAULT_MAX_GROUPS`       | 1024  |
| `initialCapacity`      | `KRAFT_MULTI_DEFAULT_INITIAL_CAPACITY` | 16    |
| `enableLoadBalancing`  |                                        | true  |
| `targetLeadersPerNode` |                                        | 0     |

`enableLoadBalancing` gates the rebalance pass. `targetLeadersPerNode` is
read only by the descriptor pass; a value of 0 means "derive an equal
share".

## API

### Lifecycle

```c
bool kraftMultiRaftInit(kraftMultiRaft *mr, const kraftMultiRaftConfig *config,
                        uint64_t localNodeId);
void kraftMultiRaftFree(kraftMultiRaft *mr);
```

`kraftMultiRaftFree` frees the descriptors and groups. It does not free
attached states. The embedder frees those with `kraftStateFree` after every
thread that could have loaded them has been joined.

### Groups

```c
kraftGroup *kraftMultiRaftCreateGroup(kraftMultiRaft *mr, kraftGroupId groupId,
                                      const kraftReplicaId *replicas,
                                      uint32_t replicaCount);
kraftGroup *kraftMultiRaftGetGroup(kraftMultiRaft *mr, kraftGroupId groupId);
```

Create returns `NULL` if the id already exists, if `replicaCount` is 0, or if
capacity is exhausted. There is no removal: a group stays registered until
`kraftMultiRaftFree`, and unhosting is a swap (below).

### Attaching states

```c
bool kraftMultiRaftSetGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                struct kraftState *raft);
bool kraftMultiRaftSwapGroupRaft(kraftMultiRaft *mr, kraftGroupId groupId,
                                 struct kraftState *next,
                                 struct kraftState **prev);
static inline struct kraftState *kraftGroupRaft(const kraftGroup *group);
```

- `SetGroupRaft` attaches once. It returns false for an unknown group or one
  that already has a state attached.
- `SwapGroupRaft` atomically exchanges the slot (sequentially consistent).
  `next` may be `NULL`, and the old state is written to `*prev`. It returns
  false for an unknown group.
- `kraftGroupRaft` is the only sanctioned read of `group->raft`: one acquire
  load, and it is `NULL`-safe on the group. Load once per use and keep the
  result in a local.

### Submitting commands

```c
bool kraftMultiRaftSubmitCommandV2(kraftMultiRaft *mr, kraftGroupId groupId,
                                   const void *command, size_t commandLen,
                                   struct kraftState **out_state,
                                   uint64_t *out_first_index,
                                   uint64_t *out_last_index);
bool kraftMultiRaftSubmitCommandV2Ex(
    kraftMultiRaft *mr, kraftGroupId groupId, const void *command,
    size_t commandLen, struct kraftState **out_state, uint64_t *out_first_index,
    uint64_t *out_last_index, uint64_t *out_minted_term, uint64_t expected_term,
    kraftSubmitRefusal *out_why);

typedef struct kraftMultiRaftCommand {
    const void *command;
    size_t commandLen;
} kraftMultiRaftCommand;
bool kraftMultiRaftSubmitCommands(
    kraftMultiRaft *mr, kraftGroupId groupId,
    const kraftMultiRaftCommand *commands, size_t count,
    struct kraftState **out_state, uint64_t *out_first_index,
    uint64_t *out_last_index, uint64_t *out_minted_term, uint64_t expected_term,
    kraftSubmitRefusal *out_why);
```

Every form appends through the group's own `kraftState` and succeeds only when
this node is that group's leader. They write their out-params only on
success. Any out-param may be `NULL`. `V2Ex` also reports the term the
entry was minted under and a `kraftSubmitRefusal` class
(`KRAFT_SUBMIT_REFUSAL_NOT_LEADER`, `KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED`,
`KRAFT_SUBMIT_REFUSAL_TERM_FENCED`, the storage classes, ...). A non-zero
`expected_term` fences the mint to that leader term.

`kraftMultiRaftSubmitCommands` mints `count` commands as one act: one log
transaction, one frame a peer, and the indices first to last in the array's
order. The range is minted whole or not at all, so one fence and one refusal
class stand for every command. No command, or a `NULL` or empty one among
them, refuses the range.

### Leadership

```c
bool kraftMultiRaftIsLeader(kraftMultiRaft *mr, kraftGroupId groupId);
kraftReplicaId kraftMultiRaftGetLeader(kraftMultiRaft *mr, kraftGroupId groupId);
kraftTransferStatus kraftMultiRaftTransferLeadership(
    kraftMultiRaft *mr, kraftGroupId groupId, kraftReplicaId targetReplica);
kraftTransferStatus kraftMultiRaftTransferLeadershipTry(
    kraftMultiRaft *mr, kraftGroupId groupId, kraftReplicaId targetReplica,
    kraftMultiRaftTransferHandle *out);
kraftTransferStatus kraftMultiRaftTransferLeadershipPoll(
    kraftMultiRaft *mr, kraftMultiRaftTransferHandle *h);
void kraftMultiRaftTransferLeadershipAbandon(kraftMultiRaftTransferHandle *h);
```

`GetLeader` returns the live leader's id, or 0 if unknown. The transfer calls
return a cause-specific `kraftTransferStatus`:

- `KRAFT_TRANSFER_STATUS_NO_GROUP`: the group is not hosted, or has no state attached.
- `KRAFT_TRANSFER_STATUS_TARGET_NOT_IN_GROUP`: the replica is not in the descriptor.
- `KRAFT_TRANSFER_STATUS_TARGET_UNRESOLVABLE`: the replica is in the descriptor but the state has no matching node.
- Any status passed through from `kraftTransferLeadershipBegin`.

`Try` also fills a `kraftMultiRaftTransferHandle` (the wrapped
`kraftTransferHandle`, `groupId`, `targetReplica`). The handle is active only
on `_OK` and `_REDRIVEN`. `Poll` re-resolves the group and answers
`_NO_GROUP` if the group's state was detached or replaced since the handle
was taken. `Abandon` is idempotent and frees nothing. For the transfer
protocol itself, see [Leadership Transfer](../features/leadership-transfer.md).

### Rebalancing

```c
void kraftMultiRaftRebalance(kraftMultiRaft *mr, kraftRebalanceVerdict *out_verdict);
void kraftMultiRaftSetLeadershipTargetHook(
    kraftMultiRaft *mr, kraftMultiRaftLeadershipTargetCb target,
    kraftMultiRaftLeadershipTargetResultCb result,
    kraftMultiRaftLeadershipBeginCb begin, void *ctx);
```

With no hook installed, the **descriptor pass** sheds leadership while this
node leads more than `targetPerNode + 1` groups, choosing targets from
`descriptor.replicas[]`. With a hook installed, the pass asks
`kraftMultiRaftLeadershipTargetCb` once for every group this node leads:

- If the hook returns true with `*out_target` set to this node's
  `localNodeId`, the group is placed and nothing moves.
- If it returns true with another replica, leadership moves there.
- If it returns false, nobody qualifies.

The optional `begin` leg receives each Begin so the embedder can run it on
the state's owner. It answers OK or `KRAFT_TRANSFER_STATUS_NOT_ASKED`. With
no `begin` leg, the pass calls `kraftMultiRaftTransferLeadershipTry` inline.
`result` reports each Begin's status back. Install the hook before creating
any group. A pass runs only when the embedder calls it; nothing rebalances on
a timer.

`kraftRebalanceVerdict` reports what the pass saw: `loadBalancingEnabled`,
`groupsExamined`, `groupsLed`, `transfersInitiated`, `groupsPlaced`,
`groupsNoTarget` and `groupsNotAsked`, plus `uniqueNodes` and `targetPerNode`
(set by the descriptor pass only). On the hook path with a `begin` leg,
`groupsPlaced + groupsNoTarget + transfersInitiated + groupsNotAsked ==
groupsLed`.

### Queries

```c
uint32_t kraftMultiRaftGroupCount(const kraftMultiRaft *mr);
uint32_t kraftMultiRaftGetGroupIds(const kraftMultiRaft *mr,
                                   kraftGroupId *groupIds, uint32_t maxGroups);
```

The manager's own counters are fields of `kraftMultiRaft`: `totalGroups`,
`activeGroups`, `groupsAsLeader` and `rebalanceTransfersInitiated`.
`groupsAsLeader` is a published reading. The rebalance pass writes it, so it
is not an input to any decision. `rebalanceTransfersInitiated` counts Begins
the rebalance accepted. Whether a transfer completed shows up only in a later
pass's recount.

## Threading

As stated in `multiRaft.h`:

- **Registry writes.** Groups are created by one writer at a time: the
  embedder's boot thread, and afterwards one node thread. Publication order
  (index entry, then slot, then count, all release stores) means any id a
  walker sees is findable by `kraftMultiRaftGetGroup`.
- **Registry reads.** Lookups and walks may run lock-free on transport and
  stats threads. A group pointer stays valid for the life of the manager.
- **The `raft` slot.** It belongs to the group's state owner, who writes it
  through `SetGroupRaft` or `SwapGroupRaft`. Readers use `kraftGroupRaft`.
  A swapped-out state may still be held by a thread that loaded it earlier.
  Free it only after those threads are joined, or under the embedder's own
  reader protocol.
- **Acts of the owner.** `SubmitCommandV2Ex` and `TransferLeadershipTry`
  must run on the group state's owner.
- **Rebalance.** The decision runs on the caller's thread. Without a `begin`
  leg, the inline Begin is correct only when the caller owns every state.

## Sketch

```c
#include "kraft.h"
#include "multiRaft.h"
#include "rpc.h"

static kraftMultiRaft mr;

bool hostInit(uint64_t localNodeId) {
    kraftMultiRaftConfig cfg = kraftMultiRaftConfigDefault();
    return kraftMultiRaftInit(&mr, &cfg, localNodeId);
}

bool hostGroup(kraftGroupId gid, const kraftReplicaId *replicas, uint32_t n,
               size_t ipCount, kraftIp **ips, kraftClusterId cluster,
               kraftNodeId self) {
    if (!kraftMultiRaftCreateGroup(&mr, gid, replicas, n)) {
        return false;
    }
    kraftState *st = kraftStateNew();
    if (!st || !kraftStateInitRaft(st, ipCount, ips, cluster, self)) {
        return false;
    }
    /* Install st->internals.* here (see guides/embedding.md). */
    return kraftMultiRaftSetGroupRaft(&mr, gid, st);
}

/* Embedder receive path, already on the target state's owner. */
void deliver(kraftRpc *rpc) {
    kraftState *st =
        kraftGroupRaft(kraftMultiRaftGetGroup(&mr, (kraftGroupId)rpc->groupId));
    if (!st || (!rpc->src && kraftRpcCmdSenderNeed(rpc->cmd) ==
                                 KRAFT_RPC_SENDER_NEEDS_RECORD)) {
        return; /* not hosted here, or an unresolvable reply: drop */
    }
    kraftRpcStatus status;
    (void)kraftRpcProcess(st, rpc, &status);
}

/* On the group state's owner. */
bool submit(kraftGroupId gid, const void *cmd, size_t len) {
    kraftState *st = NULL;
    uint64_t first = 0, last = 0, term = 0;
    kraftSubmitRefusal why = KRAFT_SUBMIT_REFUSAL_NONE;
    return kraftMultiRaftSubmitCommandV2Ex(&mr, gid, cmd, len, &st, &first,
                                           &last, &term, 0, &why);
}

void unhost(kraftGroupId gid) {
    kraftState *prev = NULL;
    if (kraftMultiRaftSwapGroupRaft(&mr, gid, NULL, &prev) && prev) {
        /* Join every thread that could have loaded prev, then: */
        kraftStateFree(prev);
    }
}
```
