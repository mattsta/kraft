# Embedding kraft

kraft is a Raft consensus **library**. It owns the consensus logic: terms,
elections, log replication, commit, membership changes, snapshots, leadership
transfer and ReadIndex. It owns no threads, no sockets, no timers and no
durable storage for its persistent state. An **embedder** supplies those
through a table of hooks (`kraftState.internals`) and drives kraft by calling
its entry points from one owner thread.

This guide is the contract between the two. Every name in it exists in
`src/`. The headers (`src/kraft.h`, `src/rpc.h`, and the feature headers) are
the reference: each hook and function carries a doc-comment stating its exact
contract, and where this guide summarizes, the header wins.

The in-repo worked example is **kraft-loopy** (`src/loopy-demo/`), a cluster
node built on loopy, the project's event loop, with a small replicated
key-value store and a TCP client API. It is a demonstration (see
[What kraft-loopy does not do](#what-kraft-loopy-does-not-do)), but its
wiring (`loopyServerRegisterKraftCallbacks` in `src/loopy-demo/loopyServer.c`)
is the place to see every hook below in working code.

## 1. The shape of an embedding

```
            embedder                                   kraft
  ┌──────────────────────────┐              ┌──────────────────────────┐
  │ event loop (owner thread)│── frames ───▶│ kraftRpcProcess          │
  │  sockets, timers         │── timer ────▶│ election.vote / heartbeat│
  │  client commands         │── submit ───▶│ kraftSubmitEx            │
  │                          │              │                          │
  │ hooks:                   │◀── sendRpc ──│ replication, elections   │
  │  transport, timers,      │◀── timers ───│ START / STOP / AGAIN     │
  │  term/vote store,        │◀── persist ──│ before acting on a vote  │
  │  state machine, codecs   │◀── apply ────│ committed entries        │
  └──────────────────────────┘              └──────────────────────────┘
```

Everything that mutates a `kraftState` happens on **one thread, the state's
owner**: delivering frames, firing timers, submitting commands, and every
hook kraft calls back. A small, documented set of read functions is safe
from other threads (section 8).

## 2. Build and link

kraft needs a C23 compiler (`-std=gnu23` with `<stdckdint.h>`: clang >= 18 or
gcc >= 14) and its dependencies under `deps/` (datakit, kvidxkit, xxHash, and
loopy for the example). Link `kraft-static` and the entry coder object library
`kraft-demo-impl` (section 5). See [getting-started.md](../getting-started.md).

## 3. Construct and initialize a state

```c
kraftState *state = kraftStateNew();            /* or kraftStateConstruct()
                                                   for storage you own   */
kraftStateInitRaft(state, ipCount, ips, clusterId, selfNodeId);
state->adapterState = myEmbedder;               /* how hooks find you     */
```

- `kraftStateInitRaft(state, ipCount, ip, clusterId, selfNodeId)`
  initializes a consensus state; `kraftStateInitStandalone(state)` initializes
  a single-node state that is its own quorum. kraft **copies** the `ip` array
  and its entries, so keep and free your own however you allocated it, even
  on the stack, whatever the call returns.
- `kraftStateFree` releases a heap state; `kraftStateDestruct` is the mirror
  of `kraftStateConstruct` for an embedded one. Either frees every node
  record the state holds (self, each member of either run once, every
  known-peers and parked record) with its client and receive buffer; free
  none of them yourself afterwards.

**Seat the founding peers inside one membership section.** `kraftStateInitRaft`
already published a membership view naming only this node. Every reader of
membership (the election tally's threshold among them) reads that published
view, so peers must be seated between `kraftMembershipMutateBegin` and
`kraftMembershipMutateEnd` (which republishes once), through
`kraftNodeForceVerify`, the funnel that marks a seat verified:

```c
kraftMembershipMutateBegin(state);
for (size_t i = 0; i < peerCount; i++) {
    kraftNode *node = kraftNodeNew(kraftClientNew(state, NULL));
    node->clusterId = clusterId;
    node->nodeId = node->runId = peerId[i];
    kraftNodeForceVerify(_NODES_OLD(state), node);
}
kraftMembershipMutateEnd(state);
```

Use `kraftClientNew` / `kraftNodeNew`, not your own allocator: kraft frees
these objects with the allocator that made them.

As an alternative to seeding peers by hand, a new cluster can be founded from a
**genesis entry**. Build it with `kraftGenesisPayloadBuild(clusterId, members,
count)` (from `kraftMemberRecord`s) and write it into an empty log with
`kraftStateBootstrapGenesis(state, payload, len)`, after the log is open and the
hooks are installed and before any timer is armed. Every founder given the same
inputs writes the same bytes. `KRAFT_GENESIS_ALREADY_PRESENT` means the log
already holds an entry.

## 4. Storage

The Raft log is a kvidx instance: choose an adapter and open it.

```c
const kvidxAdapterInfo *a = kvidxGetAdapterByName("SQLite3");
state->log.kvidx.interface = *a->iface;
kvidxOpen(KRAFT_ENTRIES(state), "/path/to/log.sqlite3", &err);
```

Every read of `KRAFT_ENTRIES(state)` from code that is not kraft's own must
hold `state->logReadLock` for the call plus an immediate copy of any borrowed
bytes. The sqlite adapter returns pointers into a statement buffer that the
next call, from any thread, overwrites. `kraftLogReadEntryTermCmd` does this for
you.

## 5. The hooks you must provide

All hooks live in `state->internals` (type `kraftInternals`, `src/kraft.h`)
or `state->config`. Bind them once, after construction and before the first
timer is armed. Each is called on the state's owner thread.

### Identity: `config.nodeIdForEndpoint` (required)

```c
kraftNodeId (*nodeIdForEndpoint)(const char *host, size_t hostLen, int port);
```

Configuration entries name members by endpoint; kraft names them by
`nodeId`. Every fold of a configuration entry seats exactly the members the
entry names, with ids from this function. It must be **pure and identical on
every member of a group**. Unbound, every configuration fold is refused and
seats nothing. A record that derives 0 makes kraft refuse the whole entry
(counted on `kraftConfigPayloadRefusedTotal`), and that node then decides
nothing for that configuration. kraft-loopy names nodes by listen port
(`loopyServerNodeIdForEndpoint`).

### Transport: `internals.rpc.sendRpc` and `internals.network.connectOutbound`

```c
typedef bool(kraftSendRpcFn)(struct kraftState *ks, struct kraftRpc *rpc,
                             uint8_t *buf, uint64_t len, kraftNode *node);
```

`sendRpc` delivers an encoded frame to `node`. Return true when the frame was
taken (queued or written) and false when the transport refused it; kraft
carries the outcome up so request senders can react at once.

`connectOutbound(state, member)` is called once per member record of a folded
configuration entry, after kraft has already seated the member. It is the
transport's cue to open a session to `member->ip`. It does **not** seat
anything. A member no transport reaches is still a member: it counts in every
quorum and is credited nothing until it answers.

### Wire codec: `internals.protocol`

- `encodeRpc(state, rpc, &buf, &len)` serializes a `kraftRpc` for the wire;
  `freeRpc(buf)` releases it.
- `populateRpcFromClient(state, node, rpc)` parses received bytes into a
  `kraftRpc`.

The library ships a complete, portable wire codec for this pair,
`src/demo/protocolBinary.h` (`kraftProtocolBinaryEncode`,
`kraftProtocolBinaryPopulateRpc`, `kraftProtocolFree`, and
`kraftProtocolBinaryFrameComplete` for `protoKit`), paired with the entry coder
below; kraft-loopy uses both. Use it unless your transport needs its own
format; then [custom-protocols.md](custom-protocols.md) lists what a frame
must carry. **Never send the `kraftRpc` struct itself**: its `entry` is a
pointer, so a byte copy carries no entries to another process.

### Entry codec: `internals.entry`

`encode`, `encodeBulk`, `decode` and `release` pack log entries into an
AppendEntries frame. The library ships one: `entryCoderEncode`,
`entryCoderEncodeBulk`, `entryCoderDecode` and `entryCoderFree` in
`src/demo/entryCoder.h` (the `kraft-demo-impl` target). Use it unless you have
a reason not to.

### Timers: `internals.timer` (required)

```c
bool (*leaderContactTimer)(kraftState *, kraftTimerAction);   /* followers */
bool (*heartbeatTimer)(kraftState *, kraftTimerAction);       /* leader    */
bool (*electionBackoffTimer)(kraftState *, kraftTimerAction); /* candidate */
```

kraft calls each with `KRAFT_TIMER_START`, `KRAFT_TIMER_STOP` or
`KRAFT_TIMER_AGAIN`; your event loop owns the timers. The heartbeat slot's
contract (in `kraft.h`): START at promotion, STOP at every departure and every
campaign, and AGAIN at every exit of the heartbeat pass that leaves the state
leading. Neither entry traffic nor read rounds move it (a read round's
confirming broadcast is `kraftReadIndexConfirmArmed`, which is no
heartbeat). AGAIN on an armed one-shot slot re-draws its due time from now,
so a one-shot slot (the fire consumes it) is always re-armed while the state
leads. A periodic slot may treat AGAIN as a no-op or as a phase restart.
kraft keeps the leader's cadence itself either way, so it never relies on a
periodic slot.

An embedder that queues inbound frames before `kraftRpcProcess` fires the
leader-contact and backoff slots on the intake clock (`clock.intakeUs`,
below), never on now alone: a current-term AppendEntries still waiting in
its queue is the restart the slot is owed.

When a timer fires, call back into kraft on the owner thread:

| timer                             | call                                                                                                                           |
| --------------------------------- | ------------------------------------------------------------------------------------------------------------------------------ |
| leader contact (election timeout) | `internals.election.vote(state)`, normally `kraftRpcRequestVote`                                                               |
| heartbeat                         | `internals.election.sendHeartbeat(state)`, normally `kraftRpcHeartbeatTimerFired` (the entry point that counts a cadence beat) |
| election backoff                  | `internals.election.vote(state)`                                                                                               |

Start the leader-contact timer yourself once setup is complete; kraft does not
start it on its own.

### Clock: `internals.clock` (optional)

```c
struct { uint64_t (*nowUs)(void *ctx); void *ctx;
         uint64_t (*intakeUs)(const kraftState *, void *ctx); } clock;
```

Every time kraft reads goes through one clock: peer contact, check-quorum,
ReadIndex and forwarded-read ages, transfer and hold deadlines, the election
path, the apply budget. `kraftStateNowUs(state)` and `kraftStateNowMs(state)`
read it. Leave `clock.nowUs` NULL for datakit's monotonic clock
(`timeUtilMonotonicUs`), the right choice for a real deployment.

`clock.intakeUs` is the intake clock, for an embedder that queues inbound
frames before `kraftRpcProcess`: an instant, on `nowUs`'s clock, before
which every frame taken in for this state has been handed over. Fill each
frame's `kraftRpc.intakeUs` with the instant you took it in; kraft stamps
that frame's contact with it, raised only. Every silence kraft judges
(check-quorum, `kraftNodeSilenceMs`, the §9.6 refusal and
`kraftStateLeaderHeard`, the vote-grant timeout, the cut fence's live walk)
is read against `kraftStateIntakeMs`, so a reply still waiting in your queue
is contact. Keep it per state: frames of another state never hold it back.
A frame inside its own `kraftRpcProcess` has been handed over: never wait
for its processing to return before counting it, or a pre-vote that ends an
idle spell reads the last frame before the spell and the §9.6 refusal
refuses it.
It may step back (a frame taken in after an idle spell); kraft clamps it to
now. Leave it NULL, and `intakeUs` 0, if every frame is handed over as it
arrives. The check-quorum step-down line states the lag
(` intake_lag_ms=`).

- **Monotonic and process-local.** A wall-clock step (NTP, a VM resume, a
  manual set) changes no decision. No time is put on the wire: the
  AppendEntries `timestamp` field is a send sequence, not a clock.
- **One clock per process.** If your embedding has its own monotonic clock,
  install it in `internals.clock` on every state you build, through one
  construction funnel, rather than comparing two clocks. Install it only
  after `kraftStateNew` / `kraftStateConstruct` succeeds, never on a refused
  construct: a second construct of a live state must write nothing. Otherwise compare
  against kraft's stamps with `kraftStateNowUs`, never your own
  `CLOCK_MONOTONIC`: on macOS datakit's default clock is
  `mach_absolute_time`, a different base.
- **The clock decides what suspended time means.** datakit's default pauses
  during macOS system sleep, so a leader resumed after a sleep believes no
  time passed. `CLOCK_MONOTONIC` counts the sleep, so the same leader sees
  its check-quorum and hold windows expire, as if it had been partitioned.
  Either is safe, because no read is answered on time alone. Pick the one
  whose liveness you want.
- **A simulator installs its virtual clock here** before
  `kraftStateInitRaft` and advances it itself; every timer, window and
  deadline then moves with the simulation. `nowUs` must never go backwards and
  must be callable from every thread that calls into kraft.
- Log lines (`kraftLogLine`) keep a wall-clock stamp, because they exist to be
  read beside other processes' logs; no code compares them.

### Persistent state: `internals.persistState` (required)

```c
bool (*saveTermVote)(kraftState *, kraftTerm term, kraftRunId votedFor);
bool (*loadTermVote)(kraftState *, kraftTerm *term, kraftRunId *votedFor);
```

Raft Figure 2 requires `currentTerm` and `votedFor` on stable storage before
a node answers any RPC. kraft calls `saveTermVote` **before** acting on a new
term or vote, and fail-stops the action when it returns false. A RAFT-mode
state with no `saveTermVote` grants no vote and wins no election
(`kraftTermVotePersistNoHookTotal` counts such refusals and must stay zero).
Return true only when the write landed durably. The other `persistState` slots
(committed-conflict record, snapshot bound, payload hashes) belong to the
restart and snapshot features; their contracts are in `kraft.h`.

### State machine: `internals.data.apply` (required)

```c
kraftApplyVerdict (*apply)(kraftState *, const void *data, const uint64_t len);
```

Called for each committed entry in order. Return `KRAFT_APPLY_APPLIED` only
when the entry was **durably** applied. Return `KRAFT_APPLY_HELD_TRANSIENT`
to have kraft retry later, or `KRAFT_APPLY_HELD_EDGE` when you will re-drive
it yourself (via `kraftUpdateCommitIndex` on the owner). A held index is not
consumed. A callback that cannot fail returns `KRAFT_APPLY_APPLIED`. The
`data` struct also has optional notifications (`notify_applied`,
`notify_stepped_down`, `notify_self_removed`, ...) documented beside it.

## 6. Driving kraft

- **Frames:** for each complete frame from a peer, parse it with your
  `populateRpcFromClient` and hand it to
  `kraftRpcProcess(state, &rpc, &status)`. kraft replies through `sendRpc`.
- **Timers:** as in the table above.
- **Client commands:** submit serialized command bytes on the leader with
  `kraftSubmitEx(state, bytes, len, &why, &index, &term)`. On true, `(index,
term)` identifies exactly the entry this call appended. Answer the client
  only once that entry has been applied, and check that the entry at `index`
  still has `term` (`kraftLogReadEntryTermCmd`), because a leadership change can
  replace an uncommitted entry (Raft Figure 8). On false, `why` is a
  `kraftSubmitRefusal` class; `kraftSubmitRefusalName(why)` spells it for a
  log line. `kraftSubmitFencedEx` additionally refuses
  unless the leader's term equals the one you expect. Followers can forward a
  proposal to the leader (`src/proposalForward.h`).
- **Membership changes:** on the leader, build the new configuration with
  `kraftConfigPayloadBuild(members, count)` and submit it with
  `kraftSubmitMembershipChange(state, bytes, len)`. Changes are one member at
  a time through joint consensus. The `kraftMembershipSubmitOutcome` says why
  a change was refused (`JOINT_OPEN`: a round is still open; `TERM_UNCOMMITTED`:
  this leader has not yet committed an entry of its own term; `MULTI_MEMBER`;
  and so on).

## 7. Ownership

Name your owner threads and register them, so kraft can check that every
mutating entry comes from the owner:

```c
kraftOwnerThreadBind(ownerId);        /* on the owner thread itself */
kraftStateOwnerSet(state, ownerId);   /* hand the state to it       */
```

`kraftStateOnOwner(state)` tells a thread whether it may act for a state.
Off-owner mutating entries are counted on `kraftOffOwnerEntryTotal` (must stay
zero) and assert in builds with assertions. With no owner registered, every
caller is accepted.

## 8. Reading from other threads

These are documented as safe off the owner thread:

- the published membership view: `KRAFT_MEMBERSHIP_HOLD(hold, state)` and
  `kraftMembershipHoldRows`, `kraftStateViewConfigEpoch`,
  `kraftMembershipGeneration`, `kraftStateJointOpenPublished`;
- `kraftLeaderIdSnapshot(state, &id)`;
- the relaxed scalar loads `kraftStateCommitIndexRelaxed`,
  `kraftStateLastAppliedRelaxed`, `kraftNodeTermRelaxed(state->self)`;
- `kraftLogReadEntryTermCmd` (takes `logReadLock`).

Do not read the live node vectors or other `kraftState` fields from another
thread. The simulator's `-R` mode (`kraft-sim`) exercises exactly this set
under ThreadSanitizer.

## 9. Restart

A restarted node rebuilds its state from durable storage before its first
timer, through one call: `kraftStateBoot(state, &sources, &report)` (its
contract is in `rpc.h`, "THE BOOT"). Build the state, open its log, install
its callbacks, keep it unreachable (no frame, no timer, no other thread),
then call it once. It runs these steps, in this order:

- FRESH: the state is the constructor's, restored in no part;
- BOUND: `kraftStateRestoreSnapshotBound`, the snapshot bound, if any;
- FOUNDING: `kraftStateBootstrapGenesis`, from your `founding` source,
  only into a log holding no entry and no bound;
- CHAIN: `kraftStateLogChainRestore`, the log chain above the bound;
- TAIL: `kraftStateRefreshLogTail`, the log tail, where that chain ends;
- TERM_VOTE: `kraftStateRestorePersistentTermVote`, term and vote;
- APPLIED and COMMIT: `kraftStateApplySeedFromDurable` and
  `kraftStateCommitSeedFromDurable`, from your `applied` and `committed`
  sources (what your durable state machine proves applied here);
- CONFLICT: `kraftStateRestorePersistentCommittedConflict`;
- CONFIGURATION: `kraftReconstructMembershipReadFromLog`, after both seeds,
  since an entry at or below the seeded commit folds as committed.

The first step that refuses stops the boot; `report.refused` names it
(`kraftBootStepName`) and `report.code` the read that failed. Do not call
the steps yourself. After it returns NONE, publish the state and arm its
leader-contact timer.

## 10. Observability

kraft keeps process-wide counters, each documented beside its declaration in
`kraft.h`. The ones marked **MUST STAY ZERO** name a defect when they move;
render them as alerts. A few to start with:

| counter                                                               | nonzero means                                                                       |
| --------------------------------------------------------------------- | ----------------------------------------------------------------------------------- |
| `kraftTermVotePersistNoHookTotal`                                     | a RAFT state has no `saveTermVote` wired                                            |
| `kraftOffOwnerEntryTotal`                                             | a mutating call came from a thread that does not own the state                      |
| `kraftConfigPayloadRefusedTotal`                                      | a node could not name a configuration entry whole and stopped deciding for it       |
| `kraftLogForkCommittedConflictTotal`                                  | a leader contradicted an entry this node had committed                              |
| `kraftHeartbeatStarvedTotal`                                          | a leader's heartbeat cadence was starved                                            |
| `kraftPreVoteRefusedNonMemberTotal`, `kraftVoteRefusedNonMemberTotal` | ballots refused because the candidate is not in this node's (current) configuration |

kraft's own diagnostic lines go through `kraftLogLine` with `[KRAFT]` and
`[KRAFT-INTEGRITY]` prefixes; an `[KRAFT-INTEGRITY]` line always names a
contract violation.

## What kraft-loopy does not do

kraft-loopy is the reference for **wiring**, not a production server:

- its log is an in-memory SQLite database and its term/vote record is held in
  process memory. A restarted node rejoins empty **under the same id** (its
  port), having forgotten its vote, so it can vote twice in one term: never
  restart a kraft-loopy node into a live cluster. The validation scenarios
  never do;
- it serves `GET` from the local node's applied state, on followers and on
  a leader that may already be deposed, so **its reads are not
  linearizable**. A linearizable read goes through
  ReadIndex ([../features/read-index.md](../features/read-index.md)) or
  through the log;
- it has no restart path (section 9), no snapshots, and no membership-change or
  leadership-transfer commands (`--join` is not implemented; `TRANSFER`,
  `ADD` and `REMOVE` refuse);
- it submits through the lower-level `kraftRpcPopulateEntryAppend` /
  `kraftRpcLeaderSendRpc` pair rather than `kraftSubmitEx`.

A production embedder adds durable storage for the log and for term/vote, the
restart sequence, linearizable reads, a transport that connects members named
by new configurations, and the observability above.

Two transport lessons from validating kraft-loopy apply to every embedding:

- **Ignore SIGPIPE** (or set `SO_NOSIGPIPE` / `MSG_NOSIGNAL` on every socket
  you write). Peers close connections at any moment: duplicate connections at
  startup, a crashed node, a client that gave up. With the default action, the
  write that notices it terminates the process silently with no crash report.
  kraft-loopy lost about half of its 5-node startups this way.
- **Read a whole reply, and drop a connection whose exchange failed.** A
  client that reuses a connection after a timeout or a partial read pairs
  later requests with earlier replies.

## Validating an embedding

`kraft-validate` (see [../validation/README.md](../validation/README.md))
runs kraft's own suites: deterministic unit scenarios, randomized fuzzers, the
`kraft-sim` consistency simulator (membership churn, acknowledged-write
durability and ordering, off-thread readers), and multi-process clusters of
kraft-loopy under a linearizability checker. Use the same fault models for your
own embedding: crash and restart, partitions, unreachable members, and readers
on other threads.
