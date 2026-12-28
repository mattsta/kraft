# Snapshots, Log Compaction and Install Repair

Raft §7 (log compaction) lets a server drop a prefix of its log once the
entries in it are reflected in durable state. A follower that needs entries
the leader no longer holds is then repaired with an install (InstallSnapshot)
instead of entries.

In kraft this is split into three parts:

- **The snapshot bound** (`kraftSnapshotBound`, `src/kraft.h`). One durable
  record per state that keeps what a dropped prefix took with it: the last
  covered (index, term), the configuration in effect there, and the chain
  digest at that index.
- **The truncation and the install protocol** (`src/rpc.h`). kraft cuts the
  prefix when the embedder asks it to. kraft also decides when a peer needs an
  install, gates the install frame, and completes the install.
- **The payload manager** (`kraftSnapshotManager`, `src/snapshot.h`). A byte
  buffer with a SHA-256 checksum. The embedder uses it to build an install's
  payload on the leader and to assemble the arriving chunks on the receiver.

## Who does what

| kraft does                                                                                                                                                                                                  | the embedder does                                                                                                                                                       |
| ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Keeps the bound in memory under `logReadLock`, and never lets its index regress                                                                                                                             | Decides **when** to cut. The library has no trigger policy, thresholds or retention.                                                                                    |
| Refuses a cut above `min(commitIndex, lastApplied)`, inside an open joint round, or above the store floor the caller attests                                                                                | Owns the store, and attests the floor the store holds the fold through (`storeFloor`)                                                                                   |
| Records the bound before deleting the body it covers: a cut through `orderSnapshotBound`, every other writer through `saveSnapshotBound`                                                                    | Implements `saveSnapshotBound` / `loadSnapshotBound` so the record survives process death and power loss, and may implement `orderSnapshotBound`                        |
| Decides that a peer cannot be fed by entries (`kraftSnapshotNodeNeedsSnapshot`), reserves that peer's repair slot, and calls `ship_install`                                                                 | Produces the payload off the processing thread into storage of its own, answers READY or DECLINED, and sends each range of chunks kraft asks for over its own transport |
| On the receiver: gates each chunk's term, assembles it through the sink, answers its extent, proves the digest, runs the position check, raises the installing level, calls `install_apply`, then completes | Hands every chunk to `kraftRpcInstallChunkReceive` with a sink over its own storage, and writes the verified payload into its store from the hook's reader              |
| On completion: makes the CUT bound durable, discards the body, folds the configuration, raises commit/applied/materialized, fires `notify_applied` / `notify_materialized`, and sends INSTALL_OK            | Initialises and frees `state->snapshots` with `kraftSnapshotManagerInit` / `kraftSnapshotManagerFree`. The library does neither.                                        |

The `kraftProfileSnapshotConfig` fields and the `enableSnapshots` feature flag
in `src/profile.h` are not consumed by anything. `profile.h` says this about
the snapshot fields itself: "nothing in this library reads these fields".

## The snapshot bound

```c
typedef enum kraftSnapshotBoundShape {
    KRAFT_BOUND_SHAPE_NONE = 0,
    KRAFT_BOUND_SHAPE_SEAT = 1,
    KRAFT_BOUND_SHAPE_CUT = 2,
} kraftSnapshotBoundShape;

typedef struct kraftSnapshotBound {
    kraftRpcUniqueIndex index;   /* last entry the bound covers */
    kraftTerm term;
    kraftViewConfigEpoch epoch;  /* configuration epoch in effect at index */
    uint8_t *config;             /* member records (kraftConfigPayloadBuild shape) */
    size_t configLen;
    kraftSnapshotBoundShape shape;
    uint64_t digest;             /* chain digest at index; non-zero on a CUT */
} kraftSnapshotBound;
```

A bound has one of two shapes, and never both at once:

- **CUT**: the start of a log whose prefix the store already folds, left by a
  truncation or by an install. The body is empty or begins at `index + 1`.
  `lastIncludedIndex <= materializedIndex <= lastApplied` holds. The bound is
  a log-match point.
- **SEAT**: a removed member's forgotten group. It has no store and no entry
  at or below the bound. The bound is a vote floor and is never a log-match
  point. A seat refuses every AppendEntries until an install at or above its
  bound turns it into a CUT. A SEAT states digest 0.
- **NONE**: there is no bound. NONE is never written to a record.

The numeric shape values are the record's durable encoding, so they never
change. The header names these invariants:

- **The index never regresses**, across both shapes.
- **No capture is ever taken inside an open joint round.** One configuration
  is therefore always the whole membership at the bound. This is Raft §7's
  "latest configuration ... as of lastIncludedIndex".
- **The bound reaches the device before any deletion of the body it covers.**
  A cut only orders the two. An install, a forget and a resume have the record
  on the device first.

`config` is owned by whoever holds the value. Release it with
`kraftSnapshotBoundRelease`.

## API

### Reading the bound

| Function                                                                                                                           | Description                                                                                                                                                                                  |
| ---------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `void kraftStateSnapshotBoundRead(kraftState *state, kraftRpcUniqueIndex *index, kraftTerm *term, kraftSnapshotBoundShape *shape)` | Reads the standing (index, term, shape) under `logReadLock`. Any out-pointer may be NULL. A state with no bound reads (0, 0, NONE).                                                          |
| `bool kraftStateSnapshotBoundConfigRead(kraftState *state, kraftSnapshotBound *out)`                                               | Reads the whole standing bound, including a copy of its configuration, in one hold of `logReadLock`. Returns false when there is no bound or no configuration.                               |
| `void kraftSnapshotBoundRelease(kraftSnapshotBound *bound)`                                                                        | Frees `config` and zeroes the value. NULL-safe.                                                                                                                                              |
| `bool kraftStateReadLogChainPositionAt(kraftState *state, kraftRpcUniqueIndex index, kraftTerm *term, uint64_t *digest)`           | Reads the published (term, digest) at `index`. At the bound it answers the CUT bound's own pair. Takes `logReadLock` and can be called from any thread.                                      |
| `bool kraftSnapshotNodeNeedsSnapshot(struct kraftState *state, const struct kraftNode *node)`                                      | Returns true when this leader's record of `node` needs an install: its next index is at or below the bound, or it reported an install floor of its own. Reads the bound under `logReadLock`. |

### Compaction (CUT)

| Function                                                                                                                                           | Description                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| -------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraftTruncateOutcome kraftStateTruncateBefore(kraftState *state, kraftRpcUniqueIndex cut, kraftRpcUniqueIndex storeFloor, uint64_t batchEntries)` | Cuts the prefix through `cut`, in order: NOOP if the cut is at or below the bound; `KRAFT_TRUNCATE_REFUSED_FLOOR` if `cut > storeFloor`; `KRAFT_TRUNCATE_REFUSED_NO_INSTALL` if `ship_install` is not set; `KRAFT_TRUNCATE_REFUSED_CAPTURE`; `KRAFT_TRUNCATE_REFUSED_PERSIST`. Otherwise it writes the bound in memory, deletes rows in batches of `batchEntries` (0 means one batch), and returns `KRAFT_TRUNCATE_DONE`. Call on the owner.                                                                                                                               |
| `bool kraftStateCutCapture(kraftState *state, kraftRpcUniqueIndex cut, kraftSnapshotBound *out)`                                                   | Reads the CUT bound a truncation at `cut` would write, without raising anything. Refuses unless `cut <= min(commitIndex, lastApplied)`, the cut is above the bound, it is outside an open round, and the configuration there can be named.                                                                                                                                                                                                                                                                                                                                 |
| `kraftRpcUniqueIndex kraftStateCutFloorAtOrBelow(kraftState *state, kraftRpcUniqueIndex hi)`                                                       | Returns the greatest index in (bound, `hi`] that a CUT may name, meaning outside every joint round. Returns the standing bound when there is none. Read on the owner.                                                                                                                                                                                                                                                                                                                                                                                                      |
| `uint64_t kraftLeaderCutFenceIndex(kraftState *state, kraftLeaderCutFenceMode mode, kraftNodeId *out_holder)`                                      | Returns the lowest index a fed member still needs, so a cut at or below it never passes that member's match. Returns `KRAFT_LEADER_CUT_FENCE_NONE` when no peer qualifies or the state does not lead. The modes are `KRAFT_LEADER_CUT_FENCE_LIVE` and `KRAFT_LEADER_CUT_FENCE_ALL_MEMBERS`. An install in a peer's slot, reserved or armed, counts its covered floor in the live mode; an armed one counts heard or not. The fence is uncapped: the embedder bounds what it retains, and must when a producer can stall or a peer can stop mid-install. Call on the owner. |

### Install repair: the leader side

kraft's catch-up drive finds a peer that entries cannot feed. It reserves that
peer's outstanding-repair slot and calls the embedder's hook:

```c
bool (*ship_install)(struct kraftState *state, kraftNodeId peer,
                     kraftRpcUniqueIndex minCovered, uint64_t request);
```

The hook's return value means:

- **True** means the request was taken. The embedder now owes exactly one
  answer naming `request`: READY or DECLINED.
- **False** means the request was not taken. The reservation is withdrawn and
  no answer is owed.

The embedder produces a payload covering an index of at least `minCovered`
into storage of its own (a spool), off the processing thread. It does not send
it yet. The hook runs on the owner and must not block. **It is required on any
state that truncates.**

```c
bool kraftLeaderInstallAnswered(kraftState *state, kraftNodeId peer,
                                uint64_t request,
                                const kraftInstallAnswer *answer);
```

The embedder calls this on the owner to give each answer:

- **READY** (`shipId`, `sizeBytes`, `chunkBytes`, none of them 0): the payload
  is produced. The slot becomes **shipping** and the ship is counted. Nothing
  is on the wire yet.
- **RANGE** (`through`): the chunks of the range kraft last asked for are
  enqueued on the peer's link through byte `through`. The embedder answers
  only after the last chunk's enqueue returned.
- **DECLINED**: nothing was produced, or (answering a range) the payload can
  no longer be sent and the ship ends. A non-zero `awaitIndex` is the
  applied-through index whose apply releases the peer
  (`kraftLeaderInstallAwaitApplyEdge`, which kraft calls internally).
  Otherwise `store` set is the store class, released when the embedder calls
  `kraftLeaderInstallStoreEdge` after a completed pass of the group's store,
  and `store` clear is the transient class, which kraft re-asks on the
  cadence.

An answer to a slot that moved on is dropped and returns false.

While the slot is shipping, kraft asks for the payload one range at a time:

```c
bool (*ship_chunks)(struct kraftState *state, kraftNodeId peer,
                    uint64_t request, uint64_t from, uint64_t to);
void (*ship_end)(struct kraftState *state, kraftNodeId peer, uint64_t request);
```

- `ship_chunks` asks for bytes `[from, to)` as `KRAFT_RPC_INSTALL_SNAPSHOT`
  chunks, each with the leader's `term`, the covered pair in `previousIndex` /
  `previousTerm` and the covered position's chain digest in `previousDigest`.
  kraft asks for at most one window past what the peer acknowledged, and for
  the next range only when the peer holds everything sent, so the embedder's
  queue to the peer holds a bounded part of any payload.
- The receiver answers every chunk with its extent. When a chunk is lost, the
  peer's answer to a frame sent after the range names an extent below what was
  sent, and kraft asks again from there (a **rewind**, counted per peer in
  `shipRewindTotal`). The payload under one `shipId` never changes. No clock
  re-sends anything.
- When the peer holds the whole payload the slot becomes **armed**. No clock
  judges an armed slot. It is retired by INSTALL_OK, by the receiver's one
  refusal answer, by a refusal naming a higher floor, or by the peer's answer
  to a later frame (which proves the install's answer was lost).
- `ship_end` is called exactly once for every request answered READY, when its
  slot is retired or its record goes: the peer's answer, a loss, a record
  reset, this state's step-down, the peer's removal, the state's destruct. The
  embedder releases the payload.

### Install repair: the receiver side

The embedder hands every chunk of an install to one entry, on the owner:

```c
bool kraftRpcInstallChunkReceive(kraftState *state, kraftRpc *rpc,
                                 const struct kraftSnapshotMeta *meta,
                                 const struct kraftSnapshotChunk *chunk,
                                 const struct kraftSnapshotSink *sink,
                                 kraftRpcStatus *status);
```

`sink` is where a new assembly writes its bytes: the embedder's `write`,
`read` and `discard` over its own storage. It is the library's from the call,
kept only if the chunk starts an assembly and discarded exactly once
otherwise or at the assembly's end. The entry does the following, in order:

1. The term gate: a chunk of a term below this node's touches no assembly and
   is answered with this node's term.
2. The assembly, in `state->snapshots`: a chunk at or below the extent is a
   retransmit and changes nothing, a chunk above it is a gap and is refused,
   and each new byte is written to the sink and folded into a running SHA-256
   once.
3. One `KRAFT_RPC_INSTALL_SNAPSHOT_EXTENT` reply naming the install in
   assembly and its extent (`installId`, `installExtent`, which every frame of
   this node also states).
4. For the last chunk at the full extent: the digest is compared with
   `meta.checksum`. A match hands the one `KRAFT_RPC_INSTALL_SNAPSHOT` frame
   to `kraftRpcProcess`. A mismatch discards the sink and answers nothing.

For that one frame kraft checks the following, in order:

1. The term: a stale frame is refused.
2. The role: only a follower takes an install from its term's leader.
3. That a verified payload stands behind the frame.
4. That `install_apply` is set.
5. The position check. If this log already holds the covered position, kraft
   answers OK without installing. A covered pair that matches but has a
   different digest is held as a committed conflict and is not repaired.

kraft then raises the installing level (`KRAFT_SNAPSHOT_APPLYING`) and calls
the embedder's hook:

```c
kraftInstallApplyOutcome (*install_apply)(struct kraftState *state,
                                          const struct kraftSnapshotReader *reader,
                                          struct kraftSnapshotBound *out);
```

The hook reads the payload through `reader` (`read` at any offset,
`sizeBytes` long, valid until the install is lowered) and writes it into the
store. It states in `out` the covered index and term, the epoch, and the
configuration at the covered index. `out->config` is zmalloc'd, and the
library owns it afterwards. The hook returns one of:

- `KRAFT_INSTALL_APPLY_DONE`: the store holds the payload. kraft completes now.
- `KRAFT_INSTALL_APPLY_PENDING`: the write continues off the processing
  thread. Read `kraftStateInstallPendingGeneration(state)` inside the hook and
  carry the value with the store work.
- `KRAFT_INSTALL_APPLY_REFUSED`: nothing was installed, and kraft lowers the
  level.

When `install_apply` is NULL, the state has no install authority. A frame is
then refused and counted on `kraftSnapshotInstallUnauthorisedTotal`.

While the level stands, the follower answers NOT-APPENDED to any
AppendEntries above its bound.

For a PENDING install, the embedder completes on the owner with:

| Function                                                                                                         | Description                                                                                                                                                                                                                        |
| ---------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `bool kraftStateInstallDone(kraftState *state, uint64_t generation, bool installed, kraftSnapshotBound *result)` | Completes the pending install. A generation that does not name the pending install is refused, counted on `kraftInstallDoneStaleTotal`, and logged on a `[KRAFT-INSTALL]` line. Takes ownership of `result->config` on every path. |
| `bool kraftStateInstallComplete(kraftState *state, bool installed, kraftSnapshotBound *result)`                  | Same, without the generation check.                                                                                                                                                                                                |
| `uint64_t kraftStateInstallPendingGeneration(const kraftState *state)`                                           | Returns the pending install's generation, or 0 when none is pending. Owner-only.                                                                                                                                                   |

**A refusal answers the leader once**, and only while the state's term is
still the frame's term. The refusal names the covered index as its floor. If
the embedder sets `result->shape = KRAFT_BOUND_SHAPE_SEAT` on a refused
result, the floor is 0 instead, which declares that the embedder re-hosts this
member.

**A successful completion runs in this order:** the CUT bound is made durable
first (if that is refused, nothing is raised), then the frontiers are raised,
then INSTALL_OK is sent. The CUT bound's digest is the frame's
`previousDigest`, never the hook's statement.

### Boot

```c
kraftBoundRestore kraftStateRestoreSnapshotBound(kraftState *state,
                                                 kraftRpcUniqueIndex storeFloor,
                                                 kraftSnapshotBound *seen);
bool kraftStateLogChainRestore(kraftState *state);
```

**Call `kraftStateRestoreSnapshotBound` first**: before the log tail is read
and before any founding entry is written. `storeFloor` is the embedder's
attestation of its store's floor; a SEAT ignores it. The outcomes are:

- `KRAFT_BOUND_RESTORE_ABSENT`
- `KRAFT_BOUND_RESTORE_SEATED`
- `KRAFT_BOUND_RESTORE_LOG_WINS`
- `KRAFT_BOUND_RESTORE_CUT_SEATED`
- `KRAFT_BOUND_RESTORE_NOT_SEATED`
- `KRAFT_BOUND_RESTORE_UNREADABLE`

The last two are a floor this node recorded and cannot keep or read: the
embedder stops the boot. A seated bound makes `kraftStateBootstrapGenesis`
answer `KRAFT_GENESIS_ALREADY_PRESENT`.

A SEAT seats only over an empty body: a body holding index 1 wins
(`KRAFT_BOUND_RESTORE_LOG_WINS`); a body without it is the removal's crash
window and is removed first.

**Then call `kraftStateLogChainRestore`**, after the bound restore and the
founding entry, before the log tail is read and before any timer arms. It
rebuilds the chain digests above the bound. False means a hole or a read
error; stop the boot.

### Removed members (SEAT)

| Function                                                                                    | Description                                                                                                                   |
| ------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------- |
| `bool kraftStateBoundCapture(kraftState *state, kraftSnapshotBound *out)`                   | Reads the SEAT bound a removed member's log supports, at its commit index. A pure read, for a frozen state.                   |
| `bool kraftStateBoundCaptureAtTail(kraftState *state, kraftSnapshotBound *out)`             | Reads the SEAT bound at the log's last entry, for a current member dropping its log and store.                                |
| `bool kraftStateSeatAtBound(kraftState *state, const kraftSnapshotBound *b)`                | Seats a state at a SEAT-shaped bound, and raises no applied/commit index. Call on the bootstrap thread before any timer arms. |
| `bool kraftStatePersistSnapshotBound(kraftState *state, const kraftSnapshotBound *b)`       | Writes a bound through `saveSnapshotBound`. If it returns false, keep the body.                                               |
| `bool kraftStateSeatAnnounceFloor(kraftState *state, kraftNodeId leaderId, kraftTerm term)` | Sends the seat's floor once to the leader whose install was refused, so that leader re-drives at once.                        |

### Persistence hooks

These hooks live in `internals.persistState`:

```c
bool (*saveSnapshotBound)(struct kraftState *state,
                          const struct kraftSnapshotBound *bound);
bool (*orderSnapshotBound)(struct kraftState *state,
                           const struct kraftSnapshotBound *bound);
bool (*loadSnapshotBound)(struct kraftState *state,
                          struct kraftSnapshotBound *out, bool *present);
```

- `saveSnapshotBound` returning true means the record, `shape` included,
  survives process death and power loss.
- `orderSnapshotBound` returning true means the same record survives process
  death, and that no write made afterwards reaches the device before it. A power
  loss may take the record, with every such write. Only a cut calls it. It is
  optional: NULL means the cut writes through `saveSnapshotBound`.
- An embedder that removes a log body itself writes the record first: at
  boot a SEAT beside a body without index 1 is that write's crash window,
  and the body is removed.
- For an absent record, `loadSnapshotBound` returns true with `*present`
  false.
- For a record that is present but unreadable, `loadSnapshotBound` returns
  false.
- A record `loadSnapshotBound` answers is on the device, whatever process wrote
  it: the boot removes rows on its word.
- The save and load hooks are optional. NULL means the state never forgets or
  cuts a body:
  the truncation refuses, and the restore is a no-op.

## The payload manager

```c
kraftSnapshotConfig kraftSnapshotConfigDefault(void);  /* chunkSizeBytes = 1 MiB */
bool kraftSnapshotManagerInit(kraftSnapshotManager *mgr, const kraftSnapshotConfig *config);
void kraftSnapshotManagerFree(kraftSnapshotManager *mgr);

kraftSnapshotState kraftSnapshotGetState(const kraftSnapshotManager *mgr);
void kraftSnapshotChecksum(const uint8_t *data, size_t len, uint8_t out[32]);
```

`kraftSnapshotConfig` has one field, `chunkSizeBytes`. Its default is
`KRAFT_SNAPSHOT_DEFAULT_CHUNK_SIZE`, and it sizes the manager's initial
assembly buffer.

**Producing a payload is the sending embedder's.** The manager assembles
installs only. The sender serialises its own state, then fills in a
`kraftSnapshotMeta`:

- `snapshotId`, `lastIncludedIndex`, `lastIncludedTerm`, `sizeBytes` and
  `chunkCount` (the metadata carries no clock reading: nothing a receiver
  decides could read one, and the wire row carries none);
- `format`, which is `KRAFT_SNAPSHOT_FULL`, the one format: a payload is the
  whole state at its covered index;
- `checksum`, from `kraftSnapshotChecksum` over the bytes.

The manager's states are IDLE, INSTALLING, FAILED (a payload that failed its
checksum) and APPLYING.

The checksum detects corruption. It is not tamper resistance; that is the
transport's concern.

## Threading

- **The manager's `state` word is CAS-claimed.** The loser of a claim refuses
  instead of touching a buffer another claim owns. Installs are assembled by
  one receive path. Only kraft's install section enters and leaves APPLYING,
  on the state's owner.
- **These run on the state's owner (`ownerId`):**
  - `ship_install`, `ship_chunks`, `ship_end` and `install_apply`, which must
    not block;
  - `kraftLeaderInstallAnswered`, `kraftStateInstallDone` and
    `kraftStateInstallComplete`;
  - `kraftStateTruncateBefore`, `kraftStateCutFloorAtOrBelow` and
    `kraftLeaderCutFenceIndex`.
- **These run on the bootstrap thread, before any timer arms:**
  `kraftStateRestoreSnapshotBound`, `kraftStateLogChainRestore` and
  `kraftStateSeatAtBound`.
- **These can run on any thread (they take `logReadLock` themselves):**
  `kraftStateSnapshotBoundRead`, `kraftStateSnapshotBoundConfigRead`,
  `kraftStateReadLogChainPositionAt` and `kraftSnapshotNodeNeedsSnapshot`.
- **Off-owner readers** can also read the bound's (index, term, shape, epoch)
  from the published group tuple. Use `kraftGroupSnapshotAcquire` and read the
  fields `boundIndex`, `boundTerm`, `boundShape` and `boundEpoch`.

## Observability

These are process-wide counters, declared in `src/kraft.h` and `src/rpc.h`:

| Counter                                                          | Meaning                                                                                                               |
| ---------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------- |
| `kraftInstallShippedTotal()`                                     | Install payloads a leader's embedder answered as READY                                                                |
| `kraftInstallAppliedTotal()`                                     | Installs a receiver completed                                                                                         |
| `kraftInstallRefusedTotal()`                                     | Installing levels lowered without completing: a stale frame, a hook refusal, a mismatched result, or a failed persist |
| `kraftLogTruncationsTotal()` / `kraftLogTruncatedEntriesTotal()` | Truncations that moved the bound, and the entries they covered                                                        |
| `kraftLogTruncateRefusedTotal()`                                 | Truncations refused for a reason other than "already at or past the cut"                                              |
| `kraftLogCutAboveFloorTotal()`                                   | **Must stay zero.** A cut above the attested store floor.                                                             |
| `kraftSnapshotInstallUnauthorisedTotal()`                        | **Must stay zero.** An install frame reached a state with no `install_apply`.                                         |
| `kraftInstallSnapshotUnhandledTotal()`                           | Install frames dropped: not a follower, or no verified payload assembled                                              |
| `kraftInstallDoneStaleTotal()`                                   | Informational. Completions that named no pending install; expected under leader churn.                                |

Install events are also logged on `[KRAFT-INSTALL]` and `[KRAFT-INTEGRITY]`
lines.

## Usage sketch

The `my*` functions stand for the embedder's own store, producer and
transport. For how to wire hooks, see [Embedding kraft](../guides/embedding.md).

```c
#include "kraft.h"
#include "rpc.h"

/* Wiring, after kraftStateInit* returns. */
static bool wireSnapshots(kraftState *state) {
    state->internals.persistState.saveSnapshotBound = mySaveBound;
    state->internals.persistState.loadSnapshotBound = myLoadBound;
    state->internals.snapshot.ship_install = myShipInstall;
    state->internals.snapshot.ship_chunks = myShipChunks;
    state->internals.snapshot.ship_end = myShipEnd;
    state->internals.snapshot.install_apply = myInstallApply;
    return kraftSnapshotManagerInit(&state->snapshots, NULL);
}

/* Boot: the bound first, then the founding entry (if any), then the chain. */
static bool restore(kraftState *state) {
    kraftSnapshotBound seen = {0};
    kraftBoundRestore r =
        kraftStateRestoreSnapshotBound(state, myStoreFloor(), &seen);
    kraftSnapshotBoundRelease(&seen);
    if (r == KRAFT_BOUND_RESTORE_NOT_SEATED ||
        r == KRAFT_BOUND_RESTORE_UNREADABLE) {
        return false; /* stop the boot by name */
    }
    return kraftStateLogChainRestore(state);
}

/* Compaction, on the owner, when the embedder decides to cut. */
static void maybeCut(kraftState *state) {
    kraftRpcUniqueIndex floor = myStoreFloor();
    kraftRpcUniqueIndex cut = kraftStateCutFloorAtOrBelow(state, floor);
    uint64_t fence =
        kraftLeaderCutFenceIndex(state, KRAFT_LEADER_CUT_FENCE_LIVE, NULL);
    if (fence != KRAFT_LEADER_CUT_FENCE_NONE && fence < cut) {
        /* The fence is uncapped, and an install in a peer's slot holds it
         * at its covered floor until the slot retires: a RESERVED one while
         * its producer has not answered and its peer is heard, a SHIPPING or
         * ARMED one heard or not.  The embedder bounds what it retains: it holds the
         * log for no peer below its own retention floor. */
        uint64_t keepFrom = myRetentionFloor(state);
        uint64_t held = fence > keepFrom ? fence : keepFrom;
        if (held < cut) {
            cut = kraftStateCutFloorAtOrBelow(state, held);
        }
    }
    (void)kraftStateTruncateBefore(state, cut, floor, 1024);
}

/* Leader: take the request; the producer answers READY or DECLINED, on the
 * owner, when the payload is in its spool. */
static bool myShipInstall(kraftState *state, kraftNodeId peer,
                          kraftRpcUniqueIndex minCovered, uint64_t request) {
    return myProducerEnqueue(state, peer, minCovered, request);
}
static void onProducerDone(kraftState *state, kraftNodeId peer,
                           uint64_t request, const mySpool *spool,
                           kraftRpcUniqueIndex awaitIndex) {
    kraftInstallAnswer answer = {.kind = KRAFT_INSTALL_ANSWER_DECLINED,
                                 .awaitIndex = awaitIndex};
    if (spool) {
        answer = (kraftInstallAnswer){.kind = KRAFT_INSTALL_ANSWER_READY,
                                      .shipId = spool->id,
                                      .sizeBytes = spool->size,
                                      .chunkBytes = MY_CHUNK_BYTES};
    }
    kraftLeaderInstallAnswered(state, peer, request, &answer);
}
/* Leader: kraft asks for one range; the sender enqueues its chunks from the
 * spool and answers RANGE on the owner after the last enqueue returned. */
static bool myShipChunks(kraftState *state, kraftNodeId peer, uint64_t request,
                         uint64_t from, uint64_t to) {
    return mySenderEnqueue(state, peer, request, from, to);
}
static void onRangeEnqueued(kraftState *state, kraftNodeId peer,
                            uint64_t request, uint64_t through) {
    const kraftInstallAnswer answer = {.kind = KRAFT_INSTALL_ANSWER_RANGE,
                                       .through = through};
    kraftLeaderInstallAnswered(state, peer, request, &answer);
}
/* Leader: the ship ended; release the spool behind any range still queued. */
static void myShipEnd(kraftState *state, kraftNodeId peer, uint64_t request) {
    mySpoolRelease(state, peer, request);
}

/* Receiver: one chunk arrives (frame/meta/chunk decoded by the embedder).
 * The sink is handed over on every outcome; kraft assembles, answers the
 * extent, and on the last chunk proves the digest and runs the install. */
static bool onInstallChunk(kraftState *state, kraftRpc *frame,
                           const kraftSnapshotMeta *meta,
                           const kraftSnapshotChunk *chunk) {
    const kraftSnapshotSink sink = mySpoolSink(state, meta);
    kraftRpcStatus status;
    return kraftRpcInstallChunkReceive(state, frame, meta, chunk,
                                       chunk->offset == 0 ? &sink : NULL,
                                       &status);
}

/* Receiver hook: post the store write and complete later on the owner.  The
 * worker reads the payload through the reader until that completion. */
static kraftInstallApplyOutcome myInstallApply(kraftState *state,
                                               const kraftSnapshotReader *reader,
                                               kraftSnapshotBound *out) {
    (void)out;
    uint64_t gen = kraftStateInstallPendingGeneration(state);
    return myStorePostInstall(state, *reader, gen)
               ? KRAFT_INSTALL_APPLY_PENDING
               : KRAFT_INSTALL_APPLY_REFUSED;
}
static void onStoreInstallDone(kraftState *state, uint64_t gen, bool ok,
                               kraftSnapshotBound *result /* covered pair,
                                                             epoch, config */) {
    (void)kraftStateInstallDone(state, gen, ok, result);
}
```

The in-repo example embedder (`src/loopy-demo`) does not wire installs or
truncation. The bounded-log tests in `src/kraftTestRunner.c` wire every hook
above against an in-memory store.
