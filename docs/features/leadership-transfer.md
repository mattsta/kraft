# Leadership Transfer

Leadership transfer lets a leader hand its role to a specific follower on
purpose, for example before taking the node down for maintenance or to move
a group's leadership to a better-placed replica. It follows the Raft thesis
§3.10: the leader first brings the target's log up to date, then sends it a
`TimeoutNow` RPC (`KRAFT_RPC_TIMEOUT_NOW`), which invites the target to start
an election immediately instead of waiting for its election timeout.

The API lives in `src/leadershipTransfer.h`. The per-state transfer record
(`kraftLeadershipTransfer`, at `state->transfer`) and the phase enum
(`kraftTransferState`) are declared in `src/kraft.h`. Group-scoped wrappers
for multi-raft embedders are in `src/multiRaft.h`.

## How it works

### Phases

A transfer is one _episode_. Its phase is a `kraftTransferState`:

| Phase                        | Meaning                                                                                                          |
| ---------------------------- | ---------------------------------------------------------------------------------------------------------------- |
| `KRAFT_TRANSFER_NONE`        | No transfer is armed.                                                                                            |
| `KRAFT_TRANSFER_CATCHING_UP` | The target is catching up to the leader's log. Writes still flow.                                                |
| `KRAFT_TRANSFER_READY`       | The target is caught up. Submits are frozen, and `TimeoutNow` is sent (and re-sent, with spacing between sends). |
| `KRAFT_TRANSFER_TIMEOUT`     | Marks an episode that reached its deadline. The terminal classifier reads it.                                    |

1. **Begin** (`kraftTransferLeadershipBegin`) checks that transfers are
   enabled (`state->config.enableLeadershipTransfer`) and that this node is
   the leader. It checks the target: the target must exist in the
   configuration and must not have been silent for longer than one election
   timeout. If those checks pass, Begin arms the episode in `CATCHING_UP`
   with a deadline.
2. **The driver** (`kraftTransferLeadershipProcess`) runs on the leader's
   heartbeat for as long as an episode is armed. On each pass it drains any
   deferred cancel, retires an expired marker, retires a marker whose
   leadership stint is gone, and evaluates the catch-up gate. When the target
   has caught up, it sends `TimeoutNow`.
3. **The freeze.** When the catch-up gate closes, the driver moves the
   episode from `CATCHING_UP` to `READY`. From then on
   `kraftTransferIsBlocking` returns true, and submits are refused with
   `KRAFT_SUBMIT_REFUSAL_TRANSFER_BLOCKED`. The freeze stops entries from
   being appended between the catch-up snapshot and the target's
   RequestVote, because those entries would make the leader deny the
   target's vote on log comparison. `CATCHING_UP` does not block writes.
4. **The terminal.** An episode ends in exactly one way. It expires at its
   deadline, it is cancelled (by a step-down, by the target winning, or by
   a deliberate cancel), the target declines the invitation, or the target
   leaves the configuration. `kraftTransferClassifyTerminal` is the only
   producer of the outcome stamped in the episode's outcome record.

### Invariants the headers state

- **A transfer belongs to one leadership stint.** The record stores the
  `leaderTerm` it was armed under. A marker whose stint has ended is
  retired by the driver and by the submit gate.
- **The freeze is bounded on every path.** The deadline is enforced both by
  the driver and by `kraftTransferIsBlocking` itself. A transfer whose
  deadline has passed is therefore retired even if the heartbeat driver
  never runs again.
- **A re-Begin does not restart the clock.** If Begin names the target
  that is already in flight, it re-drives that episode and returns
  `KRAFT_TRANSFER_STATUS_REDRIVEN`:
  - In `CATCHING_UP`, Begin pushes AppendEntries. It extends the deadline
    only if the target's `matchIndex` has advanced since the last extension.
  - In `READY`, Begin re-sends `TimeoutNow` on the original deadline and
    never extends it.
- **The target is tracked by identity, not by pointer.** Both the record
  and the handle store the target's `kraftNodeId`. If a membership change
  removes the target, the episode ends `KRAFT_TRANSFER_STATUS_TARGET_DETACHED`
  instead of being dereferenced.

## API

### Status codes: `kraftTransferStatus`

These are returned by Begin:

- `KRAFT_TRANSFER_STATUS_OK`: the episode was armed.
- `KRAFT_TRANSFER_STATUS_REDRIVEN`: the same target was already in flight
  and was re-driven. This counts as success for a caller awaiting the
  transfer, but it is not a new initiation.
- `KRAFT_TRANSFER_STATUS_NOT_LEADER`: this node is not the leader.
- `KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND`: the target is not in the
  configuration.
- `KRAFT_TRANSFER_STATUS_ALREADY_IN_PROGRESS`: a transfer to a different
  target is already active.
- `KRAFT_TRANSFER_STATUS_DISABLED`: `config.enableLeadershipTransfer` is
  false.
- `KRAFT_TRANSFER_STATUS_TARGET_NOT_LIVE`: the target has sent nothing for
  longer than one election timeout. This is a safety backstop. Begin does
  not pick a different target.

These are episode outcomes, reported by Poll and by Status:

- `KRAFT_TRANSFER_STATUS_IN_PROGRESS`: the episode is still armed.
- `KRAFT_TRANSFER_STATUS_COMPLETE`: the episode retired at `READY` and the
  target is now the leader.
- `KRAFT_TRANSFER_STATUS_TIMEOUT`: the deadline passed.
- `KRAFT_TRANSFER_STATUS_NOT_LEADER`, as an outcome: the stint ended and
  leadership went somewhere other than the target.
- `KRAFT_TRANSFER_STATUS_OK`, as an outcome: a plain cancel.
- `KRAFT_TRANSFER_STATUS_DECLINED`: the target replied
  `KRAFT_RPC_TIMEOUT_NOW_DECLINED`. This is the only terminal the target
  authors. The freeze ends at once.
- `KRAFT_TRANSFER_STATUS_TARGET_DETACHED`: the target left the
  configuration. Begin never returns this status.
- `KRAFT_TRANSFER_STATUS_SUPERSEDED`: Poll only. The handle names an episode
  that a later one has replaced, or it names no episode at all. Poll never
  answers `IN_PROGRESS` for a handle like this.

These are group-scoped, produced by the `multiRaft.h` wrappers before they
call Begin:

- `KRAFT_TRANSFER_STATUS_NO_GROUP`: the group is not hosted here or has no
  raft attached.
- `KRAFT_TRANSFER_STATUS_TARGET_NOT_IN_GROUP`: the replica id is not in the
  group descriptor.
- `KRAFT_TRANSFER_STATUS_TARGET_UNRESOLVABLE`: the replica id is in the
  descriptor, but the group state has no `kraftNode` with that id.

`KRAFT_TRANSFER_STATUS_NOT_ASKED` is produced by an embedder, never by kraft.
It means the Begin was handed to the group's owner, the hand-off was
refused, and nothing was read or written.

The values are appended and never inserted. Their numbers are stable because
they are carried as plain `int` and stamped into outcome records. The value 4
is retired: it named a status nothing returned, and it is never reused.

### Starting and observing an episode

```c
kraftTransferStatus kraftTransferLeadershipBegin(kraftState *state,
                                                 kraftNode *targetNode,
                                                 kraftTransferHandle *out);
```

Arms an episode, or re-drives one, toward `targetNode`. `out` may be NULL.
The handle is active only on `OK` and `REDRIVEN`. On any other status, start
again with a new Begin instead of polling.

```c
kraftTransferStatus kraftTransferLeadershipPoll(kraftTransferHandle *h);
```

A read-only probe of the episode the handle names:

- `IN_PROGRESS` while the episode is armed. The handle is kept.
- The episode's terminal once it has ended. The handle is released.
- `SUPERSEDED` if a later episode has been armed, or if the handle is
  inactive.

Poll never retires anything. It reports an expired deadline and leaves the
retirement to the driver and the submit gate. On every read, Poll also
updates `h->invitationSent` and `h->invitationOutstanding`, which tell you
whether a `TimeoutNow` was sent and whether any sent copy was not declined.

```c
void kraftTransferLeadershipAbandon(kraftTransferHandle *h);
```

Drops a handle without consuming its outcome. It is idempotent, safe on an
inactive or NULL handle, and frees nothing. The episode carries on without
the handle.

```c
kraftTransferStatus kraftTransferLeadershipStatus(kraftState *state);
```

A per-state summary. It returns `OK` (nothing in progress), `IN_PROGRESS`,
`COMPLETE` or `TIMEOUT`.

`kraftTransferHandle` is a plain value. It holds `state`, `targetId`,
`armedTerm`, `seq` (the episode's identity), `deadlineMs`, `active`, and the
two invitation flags. It owns no allocation, so a caller that dies while
holding one leaves nothing behind.

### Write gate

```c
bool kraftTransferIsBlocking(kraftState *state);
```

Returns true only while an episode is in `READY`. This is the submit gate.
It **mutates**: it retires an expired or stale-stint marker in place.

### Tuning helpers

```c
uint64_t kraftTransferDeadlineSpanMsFor(uint32_t electionTimeoutMaxMs);
uint64_t kraftTransferTargetSilenceBoundMsFor(uint32_t electionTimeoutMaxMs);
```

These are the library's single definitions of the transfer deadline and of
the target-silence bound that Begin enforces. Passing 0 selects the library
fallback.

- If an embedder rate-limits Begin calls, it must derive the limiter's
  window from the deadline span.
- If an embedder filters targets before calling Begin, its window must be
  no wider than the silence bound.

### Called by kraft itself

These are declared in `leadershipTransfer.h`, but kraft calls them from its
own heartbeat, receive and step-down paths. Embedders do not normally call
them:

- `kraftTransferLeadershipProcess(state)`: the driver pass.
- `kraftTransferLeadershipDeclined(state, senderId, invitationTerm, why)`:
  handles a decline. It is honoured only when an episode is in `READY`,
  `senderId` is its target, and the term matches. Anything else is counted
  as ignored.
- `kraftTransferLeadershipCancelDeferred(state)` and
  `kraftTransferLeadershipCancelDrain(state)`: every product step-down
  raises a cancel request as a level, and a later drain applies it.
- `kraftTransferLeadershipCancelLocked(state)`: a cancel inside an owner act
  that is not an append. It is used by promotion and by the
  observed-restart reset.
- `kraftTransferClassifyTerminal(stateAtTerminal, stintStale, liveLeader,
target)`: the pure, total terminal classifier.
- `kraftTransferLeadershipCancel(state)`: the synchronous cancel. The header
  limits its callers to two test harnesses: kraft's unit runner and an
  embedder's adapter self-test. A product caller is a defect. Product code
  uses the deferred pair.

### Multi-raft

For a `kraftMultiRaft` manager, `src/multiRaft.h` provides wrappers that take
a group id and a replica id:

```c
kraftTransferStatus
kraftMultiRaftTransferLeadership(kraftMultiRaft *mr, kraftGroupId groupId,
                                 kraftReplicaId targetReplica);
kraftTransferStatus
kraftMultiRaftTransferLeadershipTry(kraftMultiRaft *mr, kraftGroupId groupId,
                                    kraftReplicaId targetReplica,
                                    kraftMultiRaftTransferHandle *out);
kraftTransferStatus
kraftMultiRaftTransferLeadershipPoll(kraftMultiRaft *mr,
                                     kraftMultiRaftTransferHandle *h);
void kraftMultiRaftTransferLeadershipAbandon(kraftMultiRaftTransferHandle *h);
```

Both Begin forms resolve the group and the target, which can produce the
group-scoped statuses, and then delegate to `kraftTransferLeadershipBegin`.
`Try` also returns a `kraftMultiRaftTransferHandle`, which wraps
`kraftTransferHandle` and adds `groupId` and `targetReplica`.

The group-scoped Poll re-resolves the group and checks that the same raft is
still attached. If it is not, Poll answers `NO_GROUP` and releases the
handle.

`kraftMultiRaftRebalance(mr, &verdict)` moves leaderships across groups. An
embedder can supply the target choice through
`kraftMultiRaftLeadershipTargetCb`, receive results through
`kraftMultiRaftLeadershipTargetResultCb`, and hand each Begin to the group's
owner thread through `kraftMultiRaftLeadershipBeginCb`. The callbacks are
stored in the manager's `leadershipTargetCb`, `leadershipTargetResultCb`,
`leadershipBeginCb` and `leadershipTargetCtx` fields.

When a target hook is installed, only the embedder's own call runs the pass;
the periodic tick never rebalances that manager. The `kraftRebalanceVerdict`
records why nothing moved, in `groupsPlaced`, `groupsNoTarget` and
`groupsNotAsked`.

## Threading

Every field of `kraftLeadershipTransfer` belongs to the state's owner (the
thread named by `ownerId`; see `kraftStateOwnerSet` and `kraftStateOnOwner`
in `rpc.h`). In particular, the following are acts of the owner:

- Begin and Poll.
- The driver, `kraftTransferLeadershipProcess`.
- `kraftTransferIsBlocking`, which mutates.
- `kraftTransferLeadershipCancelLocked` and
  `kraftTransferLeadershipCancelDrain`.
- `kraftMultiRaftTransferLeadershipTry`, an act of the group state's owner.

Some calls are safe from any thread:

- `kraftTransferLeadershipAbandon`, and Poll's inactive-handle branch, touch
  only the caller's handle.
- `kraftTransferLeadershipCancelDeferred` only records a request. Per the
  header, the deferred pair is "total on every thread and cannot
  self-deadlock".

An embedder that runs groups on owner threads should forward Begin to the
owner. The rebalance pass does the same thing through
`kraftMultiRaftLeadershipBeginCb`, which answers
`KRAFT_TRANSFER_STATUS_NOT_ASKED` if the hand-off is refused.

## Observability

All of these are process-wide counters.

| Accessor                                                                                                   | What a nonzero value means                                                                                                                                                                                          |
| ---------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraftTransferExpiredTotal()`                                                                              | Transfers abandoned at their deadline because the catch-up gate never closed. Read it beside `kraftSubmitsRefusedTransferBlockedTotal()`.                                                                           |
| `kraftTransferRebeginRedrivenTotal()`                                                                      | Begin calls that re-drove the in-flight target.                                                                                                                                                                     |
| `kraftTransferRefreshDeniedNoProgressTotal()`                                                              | Deadline extensions refused because the target replicated nothing new. If this climbs together with redrives, a retry loop is aimed at a target that is not moving.                                                 |
| `kraftTransferCancelledAtReadyTotal()`                                                                     | Episodes retired in `READY`, after `TimeoutNow` was sent. Usually this is the target winning, but any step-down counts.                                                                                             |
| `kraftTransferTargetDetachedTotal()`                                                                       | Episodes ended because the target left the configuration. Informational.                                                                                                                                            |
| `kraftTransferRefusedTargetSilentTotal()`                                                                  | Begin refused a silent target (`TARGET_NOT_LIVE`). If this is nonzero while the embedder made no substitutions, the embedder's own fitness filter is not running, or it uses a wider window than the silence bound. |
| `kraftTransferDeclineStructuralTotal()` / `kraftTransferDeclineIgnoredTotal()`                             | Declines honoured (each ended an episode early) / declines dropped by the handler's guards, which is expected.                                                                                                      |
| `kraftTransferBlockedMsTotal()` / `kraftTransferBlockedMsMax()`                                            | Total and worst-case wall time spent in `READY`, which is the write outage itself.                                                                                                                                  |
| `kraftSubmitsRefusedTransferBlockedTotal()`                                                                | Submits refused by the freeze. This depends on client retry rate, not on how long the freeze lasted.                                                                                                                |
| `kraftTransferPollSupersededTotal()`                                                                       | Polls on a handle whose episode had already been replaced. **Must stay zero** when transfers are issued one at a time.                                                                                              |
| `kraftTransferPollInactiveTotal()`                                                                         | Polls of a handle that names no episode. Informational; this points to caller misuse.                                                                                                                               |
| `kraftTimeoutNowHonoredTotal()` / `kraftTimeoutNowRefusedTotal()` / `kraftTimeoutNowDeclinedBehindTotal()` | Target-side handling of `TimeoutNow`.                                                                                                                                                                               |
| `kraftParticipationPausedTimeoutNowRefusedTotal()`                                                         | `TimeoutNow` refused because the target's participation was paused.                                                                                                                                                 |
| `kraftCampaignIntentDroppedTotal()`                                                                        | Invitations ended by a structural refusal. **Must stay zero** on a healthy cluster.                                                                                                                                 |

For a multi-raft manager, `rebalanceTransfersInitiated` and the
`kraftRebalanceVerdict` fields count only initiations. Completion is
observed by the next pass's recount of the live roles.

## Usage sketch

This runs on the state's owner. It drains a node before maintenance.

```c
#include "leadershipTransfer.h"

/* Arm a transfer of `state`'s leadership to `targetId`. */
static kraftTransferStatus drainTo(kraftState *state, kraftNodeId targetId,
                                   kraftTransferHandle *h) {
    /* Optional pre-filter, using the same bound Begin enforces. */
    uint64_t bound = kraftTransferTargetSilenceBoundMsFor(
        state->config.electionTimeoutMaxMs);
    if (kraftNodeSilenceMs(state, targetId) > bound) {
        return KRAFT_TRANSFER_STATUS_TARGET_NOT_LIVE; /* choose another */
    }

    kraftTransferStatus st;
    kraftStateNodeReadersEnter(state);
    kraftNode *target = kraftStateNodeByIdLocked(state, targetId);
    st = target ? kraftTransferLeadershipBegin(state, target, h)
                : KRAFT_TRANSFER_STATUS_TARGET_NOT_FOUND;
    kraftStateNodeReadersExit(state);
    return st; /* h is active only on OK or REDRIVEN */
}

/* Later, from the owner's own loop (never a busy-wait): */
static bool drainDone(kraftTransferHandle *h, kraftTransferStatus *outcome) {
    kraftTransferStatus st = kraftTransferLeadershipPoll(h);
    if (st == KRAFT_TRANSFER_STATUS_IN_PROGRESS) {
        return false; /* handle kept; poll again on a later pass */
    }
    *outcome = st; /* COMPLETE, TIMEOUT, DECLINED, TARGET_DETACHED,
                    * NOT_LEADER, OK (cancelled) or SUPERSEDED */
    return true;   /* handle released */
}
```

If the caller gives up waiting, it calls `kraftTransferLeadershipAbandon(h)`.
The episode still ends through its own driver and deadline.

The in-repo example embedder is `src/loopy-demo` (the kraft-loopy server).
For how an embedder wires kraft's heartbeat, receive and step-down hooks
(which drive the transfer state machine), see
[Embedding kraft](../guides/embedding.md).
