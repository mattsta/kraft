# ReadIndex

ReadIndex serves linearizable reads without writing to the log, as described
in the Raft thesis §6.4. When a read arrives, the leader records its current
`commitIndex` as the read's _readIndex_. It then confirms that it is still the
leader by getting a majority to acknowledge a heartbeat sent **after** the
read was armed. Once that confirmation lands and the local state machine has
applied through the readIndex, the read can be served from local state.

The API lives in `src/readIndex.h`. The per-state bookkeeping (`kraftReadIndex`
at `state->readIndex`, `kraftReadIndexRequest`, `kraftReadIndexForwarded`) and
the process-wide counters are declared in `src/kraft.h`. The feature is
controlled by `state->config.enableReadIndex`, which `kraftStateInitRaft`
sets to true.

## How it works

### Rounds

A read is a _round_, named by a `kraftReadIndexRound`:

```c
typedef struct kraftReadIndexRound {
    uint64_t roundId;              /* 0 <=> no round */
    kraftRpcUniqueIndex readIndex; /* the index to wait for */
    kraftTerm armTerm;             /* the view this round armed under */
} kraftReadIndexRound;
```

Rounds are matched by `roundId` and never by `readIndex`. Two rounds armed
while `commitIndex` has not moved share the same index but have different
arm instants, and §6.4 safety depends on the arm instant. Ids come from a
monotone mint (`readIndex.roundSeq`) that never resets and never produces 0.
Id 0 therefore always means "no round": releasing it is a no-op, and it is
never ready.

A round's life:

1. **Begin.** `kraftReadIndexBeginRound` refuses if this node is not the
   leader, and it refuses (`KRAFT_READINDEX_NO_TERM_COMMIT`) until this
   leader has committed an entry in its own term. If neither applies, it
   publishes the round _unstamped_ (`armPending`) and sends nothing.
2. **Stamp and broadcast.** `kraftReadIndexConfirmArmed` stamps every
   unstamped round at one value and sends one entry-less AppendEntries,
   but only while no earlier confirming broadcast is unanswered (the
   newest stamped round is confirmed, or none is pooled). Rounds armed
   while one is unanswered wait for its answer: the AE-OK that completes
   it makes the next confirming broadcast in its own act. Every heartbeat
   also stamps the rounds armed before it. So broadcasts follow
   confirmation round trips, never reads, and no read evaluates
   check-quorum.
3. **Confirm.** Every AppendEntries the leader sends carries the next value
   of a per-state send-stamp sequence (`readIndex.sendStampSeq`), and the
   follower's AE-OK echoes that stamp back. `kraftReadIndexProcess` confirms
   a round once a majority of peers have echoed a stamp _greater than_ the
   round's `armStamp`, meaning each of them processed a send that started
   after the arm. A sole voter confirms on its own membership, inside the
   confirming call or the heartbeat that stamped its rounds.
4. **Expire.** If a round does not confirm within `KRAFT_READINDEX_TIMEOUT(state)`
   (`state->readIndex.timeoutMs` when set, else `KRAFT_READINDEX_TIMEOUT_MS`,
   1000 ms), the sweep in `kraftReadIndexProcess` drops it.
5. **Release.** The consumer releases the slot with
   `kraftReadIndexCompleteRound` on the same id, whether it executed the read
   or gave up on it.

### Invariants

- **INV-READINDEX-ROUND** (named in `kraft.h` at `sendStampSeq`). Only the
  state's owner increments the send stamp, and the owner also reads it
  immediately before the broadcast that follows the arm
  (`kraftReadIndexArmPendingStamps`). As a result, an echo above a round's
  `armStamp` can only name a send issued after that arm. This is why the
  arming thread does not take the stamp itself: an unstamped round counts no
  peer evidence.
- **INV-READINDEX-CERTIFICATE-BOUNDED-BY-STINT** (stated in `readIndex.h`). A
  round can be confirmed only within the leadership stint that armed it.
  `kraftReadIndexRetireAllRounds` discharges this. It runs at every stint
  boundary: the step-down funnel, a membership self-removal, and promotion.
  It removes **every** pending round, not only rounds from another term,
  because a transfer or a self-removal ends leadership without changing the
  term. Forwards gated on retired rounds get an immediate negative reply.
  Retirement never serves a value. The consumer sees "not ready".
- **A confirmed round stays confirmed.** The confirmation hold described
  below withholds confirmations; it never withdraws one.

## API

### Status codes

`kraftReadIndexStatus` is the result of Begin:

| Value                             | Meaning                                                                                                                                                                                     |
| --------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `KRAFT_READINDEX_OK`              | Armed. `*out` is valid.                                                                                                                                                                     |
| `KRAFT_READINDEX_NOT_LEADER`      | This node is not the leader.                                                                                                                                                                |
| `KRAFT_READINDEX_TIMEOUT`         | Timed out.                                                                                                                                                                                  |
| `KRAFT_READINDEX_INVALID_REQUEST` | Invalid request.                                                                                                                                                                            |
| `KRAFT_READINDEX_NO_TERM_COMMIT`  | This leader has not committed an entry in its current term. **Pending-class**: the §5.4.2 no-op commits within about one round trip (Begin re-nudges it if the promote-time append failed). |
| `KRAFT_READINDEX_WOULD_BLOCK`     | A non-blocking Begin found `logReadLock` held. Nothing was armed. **Pending-class**: try again.                                                                                             |

`kraftReadIndexState` (`KRAFT_READINDEX_PENDING`, `KRAFT_READINDEX_CONFIRMED`,
`KRAFT_READINDEX_TIMEOUT_STATE`) names the states of a pending request.

### Local reads on the leader

```c
kraftReadIndexStatus kraftReadIndexBeginRound(kraftState *state,
                                              bool nonblocking,
                                              kraftReadIndexRound *out);
```

Arms a round. On `OK`, `*out` holds the round's id, index and arm term. On
any other status, `*out` is zeroed and there is nothing to release.

`nonblocking=true` try-locks `logReadLock` and returns `WOULD_BLOCK` if the
lock is contended. If the calling thread also owns timed backstops (timers, a
deadline sweep, a maintenance beat), the header says `nonblocking=true` is
the only legal setting.

```c
bool kraftReadIndexIsReadyRound(kraftState *state, uint64_t roundId);
```

Returns true only if the round with exactly this id has confirmed. A round
that no longer has a slot (it was swept or retired) is not ready, and the
lookup is counted as a miss. The caller's own deadline is what turns a
persistent "not ready" into a refusal.

```c
void kraftReadIndexCompleteRound(kraftState *state, uint64_t roundId);
```

Releases this round's slot. Matching is by exact id. Id 0 is a no-op, and an
id with no slot is a no-op counted as a lookup miss.

### Forwarded reads (follower replica)

A node that holds only a follower replica forwards the request to the leader
(`KRAFT_RPC_READ_INDEX`). The leader runs a round and replies with the
confirmed index (`KRAFT_RPC_READ_INDEX_RESP`). The requester then waits for
its own apply to reach that index and reads from its local replica. No read
data travels on the wire.

```c
bool kraftReadIndexForwardRequest(kraftState *state, uint64_t requestId);
```

Requester side. It sends `KRAFT_RPC_READ_INDEX` carrying `requestId` to the
current leader. It returns false if no leader is known, or if the leader is
this node; the caller then falls back or retries.

The reply is delivered to the embedder hook
`state->internals.readIndexForward.on_read_index_resp`:

```c
void (*on_read_index_resp)(struct kraftState *state, uint64_t requestId,
                           kraftRpcUniqueIndex readIndex, bool success,
                           uint64_t responderTerm, uint64_t responderRoundId);
```

The hook fires inline on the RPC ingress thread and must not re-enter kraft's
submit/append surface. `responderTerm` lets the requester refuse a
certificate from a superseded leader: a term below the requester's own is
provably stale. `responderRoundId` is for attribution only, and it is 0 on
every refusal.

kraft calls the remaining forwarding functions itself:

- `kraftReadIndexForwardReceive(state, rpc)`, on the leader. If this node is
  the leader, it begins a round and tracks the requester; otherwise it
  replies `success=false` so the requester re-resolves the leader.
- `kraftReadIndexForwardDrain(state)`, on the leader, after
  `kraftReadIndexProcess` on the AE-OK path. It replies to confirmed
  forwards and drops timed-out ones.
- `kraftReadIndexForwardRespReceive(state, rpc)`, on the requester. It
  decodes the reply and calls the hook.

### Waking waiters

`state->internals.data.notify_read_confirmed(state)` is optional. It fires
from `kraftReadIndexProcess` after a pass in which at least one pending read
newly confirmed. It is level-triggered: a woken waiter re-polls its own round
with `kraftReadIndexIsReadyRound`.

### Lifecycle and internal entry points

- `kraftReadIndexInit(state)` and `kraftReadIndexFree(state)` set up and
  tear down per-state tracking.
- `kraftReadIndexProcess(state)` is the confirmation pass. It runs on the
  AE-OK path, inside `kraftReadIndexConfirmArmed`, and after a heartbeat
  that stamped rounds.
- `kraftReadIndexArmPendingStamps(state)` stamps the unstamped rounds (the
  pool's tail) immediately before a broadcast, the confirming one or a
  heartbeat, and answers how many it stamped.
- `kraftReadIndexConfirmArmed(state)` is the confirming broadcast. The owner
  calls it at the close of each batch of its acts, an embedder with no batch
  after each Begin, and kraft after each AE-OK.
- `kraftReadIndexRetireAllRounds(state)` is the stint retirement described
  above.

### Confirmation hold (test instrument)

```c
void kraftReadIndexConfirmHoldSet(kraftState *state, bool armed,
                                  uint64_t fromMs, uint64_t budgetMs);
bool kraftReadIndexRoundConfirmHeld(kraftState *state, uint64_t roundId);
```

While the hold is armed, the confirmation pass keeps collecting echoes but
does not confirm any round armed at or after `fromMs`. This lasts until
`fromMs + budgetMs`, or until `armed=false`. The expiry is mandatory.

It is a level, not a sleep: nothing blocks. When the hold is released, each
held round confirms from its own post-arm echoes. `kraftReadIndexRoundConfirmHeld`
is read-only and never clears an expired hold.

The hold is visible on every route a read can take:

- **Local read:** the embedder's poll.
- **Forwarded through kraft:** `readIndex.fwdHeldObserved`, advanced by the
  forward drain.
- **Carried on an embedder's own channel:** the embedder's own poll.

## Threading

The header names the state's owner (`ownerId`; see `kraftStateOwnerSet` and
`kraftStateOnOwner` in `rpc.h`) as the exclusion for the pending pool, the
forwarded pool, the round counters and the hold. **Every public operation is
an act of the owner:**

- `kraftReadIndexBeginRound`
- `kraftReadIndexProcess`
- `kraftReadIndexIsReadyRound`
- `kraftReadIndexCompleteRound`
- `kraftReadIndexRetireAllRounds`
- `kraftReadIndexConfirmHoldSet`
- `kraftReadIndexRoundConfirmHeld`
- `kraftReadIndexForwardReceive`
- `kraftReadIndexForwardDrain`
- `kraftReadIndexArmPendingStamps`
- `kraftReadIndexConfirmArmed`

Other threads must not read the round table. They observe a round through a
cell the embedder publishes. A worker thread that wants a linearizable read
must hand the request to the owner and wait to be woken, for example by
`notify_read_confirmed` for confirmation and `notify_applied` for apply
progress.

`state->readIndex.timeoutMs` is write-once: `kraftReadIndexInit` stores 0,
and it is read from every requesting thread. `on_read_index_resp` runs on the
RPC ingress thread.

## Observability

These per-state counters live in `state->readIndex` and are monotonic and
leader-local:

| Field                      | Meaning                                                                                                 |
| -------------------------- | ------------------------------------------------------------------------------------------------------- |
| `roundsConfirmedFresh`     | Rounds confirmed by a majority of post-arm echoes.                                                      |
| `roundsExpiredUnconfirmed` | Rounds dropped by the timeout sweep without confirming. Expected on a partitioned or superseded leader. |
| `fwdOkReplied`             | Forwarded reads answered with success.                                                                  |
| `fwdFailNotLeader`         | Forwarded reads refused because this node was not the leader.                                           |
| `fwdFailBegin`             | Forwarded reads refused by `kraftReadIndexBeginRound` (not leader, disabled, or allocation failure).    |
| `fwdFailAllocOrPush`       | Forwarded reads refused because forward tracking could not be allocated.                                |
| `fwdFailTimeout`           | Forwarded reads whose round did not confirm within the forward window.                                  |
| `fwdHeldObserved`          | Not an outcome bucket. It counts drain scans that saw the hold withholding a forwarded round.           |

Every received `KRAFT_RPC_READ_INDEX` lands in exactly one of the `fwd*`
outcome buckets (all except `fwdHeldObserved`).

These process-wide totals are for an embedder that renders node-wide numbers
without walking every group:

| Accessor                                              | What a nonzero value means                                                                                                                                                         |
| ----------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraftReadIndexRoundLookupMissTotal()`                | A readiness check, release or forward-drain lookup found no slot. Informational, because the sweep or a retirement may have removed the round first.                               |
| `kraftReadIndexConfirmCertificateReusedTotal()`       | A round would have been admitted on another round's certificate. **Must stay zero.**                                                                                               |
| `kraftReadIndexRoundsRetiredTermChangeTotal()`        | Rounds retired whose arm term is not the current term. Expected under election churn.                                                                                              |
| `kraftReadIndexRoundsRetiredSameTermDepartureTotal()` | Rounds retired because leadership ended without a term change (transfer, self-removal). If this stays at zero across transfers, retirement is not reaching every departure funnel. |
| `kraftReadIndexRoundsConfirmedFreshTotal()`           | Rounds confirmed by fresh, post-arm echoes.                                                                                                                                        |
| `kraftReadIndexRoundsExpiredUnconfirmedTotal()`       | Rounds swept without confirming.                                                                                                                                                   |
| `kraftReadIndexRoundsConfirmInlineTotal()`            | Batches of rounds stamped: one per broadcast (a confirming broadcast or a heartbeat) that gave at least one round its baseline. Rounds per count is the batch size.                |
| `kraftOffOwnerEntryTotal()`                           | Library entries made from a thread that is not the owner. **Must stay zero.**                                                                                                      |

## Usage sketch

A leader-local linearizable read. Every call runs on the state's owner.
`serveRead` and `refuse` stand in for the embedder's own code.

```c
#include "readIndex.h"

typedef struct pendingRead {
    kraftReadIndexRound round;
    uint64_t deadlineMs;
} pendingRead;

/* Step 1: arm. */
static bool readArm(kraftState *state, pendingRead *pr, uint64_t nowMs) {
    kraftReadIndexStatus st =
        kraftReadIndexBeginRound(state, /*nonblocking=*/true, &pr->round);
    if (st != KRAFT_READINDEX_OK) {
        /* NO_TERM_COMMIT and WOULD_BLOCK: retry soon.
         * NOT_LEADER: redirect, or forward with
         * kraftReadIndexForwardRequest on a follower. */
        return false; /* pr->round is zeroed; nothing to release */
    }
    pr->deadlineMs = nowMs + KRAFT_READINDEX_TIMEOUT(state);
    /* This sketch has no batch: the round's confirming broadcast is made
     * here.  An owner that batches its acts calls it once at each batch's
     * close instead. */
    (void)kraftReadIndexConfirmArmed(state);
    return true;
}

/* Step 2: re-run on each wake (notify_read_confirmed / notify_applied). */
static bool readTry(kraftState *state, pendingRead *pr, uint64_t nowMs) {
    if (kraftReadIndexIsReadyRound(state, pr->round.roundId) &&
        kraftStateLastAppliedAcquire(state) >= pr->round.readIndex) {
        serveRead(state); /* read local state machine */
        kraftReadIndexCompleteRound(state, pr->round.roundId);
        return true;
    }
    if (nowMs >= pr->deadlineMs) {
        kraftReadIndexCompleteRound(state, pr->round.roundId);
        refuse(); /* bounded, retryable */
        return true;
    }
    return false; /* keep waiting */
}
```

The in-repo example embedder is `src/loopy-demo` (the kraft-loopy server),
which serves every `GET` this way: a leader's own round, or a follower's
forward with its certificate. For how an embedder installs kraft's hooks
(`internals.data.*`, `internals.readIndexForward.*`) and owner threads, see
[Embedding kraft](../guides/embedding.md).
