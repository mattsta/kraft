# Architecture

kraft is a library. It holds consensus state and logic, and calls out to its
embedder for everything that touches the outside world: transport, timers,
durable term/vote storage, the state machine, and the wire and entry codecs.
The embedder calls in with received frames, timer expiries and client
commands, all on the state's owner thread. [guides/embedding.md](guides/embedding.md)
is the contract; this page is the map of the source.

```
   embedder (event loop, owner thread)
      │ frames            │ timer expiries          │ client commands
      ▼                   ▼                         ▼
  kraftRpcProcess    election.vote /           kraftSubmitEx,
  (rpc.c)            kraftRpcHeartbeatTimerFired kraftSubmitMembershipChange
      │                   │                         │
      ├── rpcFollower.c ──┤── rpcCandidate.c ───────┤── rpcLeader.c
      │   AppendEntries,  │   pre-vote, ballots,    │   replication, catch-up,
      │   conflicts,      │   the election tally    │   heartbeats, commit
      │   follower commit │                         │   advance, control appends
      ▼                   ▼                         ▼
  ┌───────────────────────────────────────────────────────────────┐
  │ kraft.c / rpc.c: kraftState, nodes and membership,            │
  │  the membership section and published view, configuration     │
  │  folds (joint consensus, undo on truncation), commit and apply│
  └───────────────────────────────────────────────────────────────┘
      │ sendRpc  │ timers  │ persistState  │ data.apply  │ codecs
      ▼          ▼         ▼               ▼             ▼
   embedder hooks (kraftState.internals, kraftState.config)
```

## The core

| file                | responsibility                                                                                                                                                                                                 |
| ------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `kraft.h`           | `kraftState`, `kraftNode`, `kraftRpc`, the hook table (`kraftInternals`), invariants and counters. Most contracts are documented here.                                                                         |
| `kraft.c`           | construction and teardown, node lifetime and reader holds, the membership section (`kraftMembershipMutateBegin` / `End`) and the published membership view, submit (`kraftSubmitEx`), ownership.               |
| `rpc.c`, `rpc.h`    | RPC dispatch (`kraftRpcProcess`), vote and pre-vote handling, configuration folds (genesis, joint START / END, forced configurations, undo on truncation), commit and apply, the log chain and snapshot bound. |
| `rpcLeader.c`       | leader replication: per-peer records, bounded catch-up repair, the heartbeat pass, the guarded commit advance, the farewell frame to removed members.                                                          |
| `rpcFollower.c`     | follower AppendEntries: log matching, truncation, committed-conflict detection, follower commit.                                                                                                               |
| `rpcCandidate.c`    | elections: the single-owner vote tally over both runs of a joint configuration.                                                                                                                                |
| `serverKit.c`       | GOAWAY, sent to a node a configuration change left out. Connection admission is the embedder's.                                                                                                                |
| `kraftLogTxnWake.c` | the log-transaction terminal, pushed to the embedder's one observer; nothing in kraft waits on it.                                                                                                             |

## Features

| file                                               | feature                                                                             |
| -------------------------------------------------- | ----------------------------------------------------------------------------------- |
| `leadershipTransfer.c`                             | handle-based leadership transfer episodes ([doc](features/leadership-transfer.md))  |
| `readIndex.c`                                      | ReadIndex rounds and forwarded reads ([doc](features/read-index.md))                |
| `snapshot.c`                                       | snapshot install assembly and verification ([doc](features/snapshots.md))           |
| `proposalForward.c`                                | followers forwarding write proposals to the leader                                  |
| `multiRaft.c`                                      | many groups in one process ([doc](concepts/multi-raft.md))                          |
| `crdt.c`, `bufferPool.c`, `metrics.c`, `profile.c` | standalone helpers; see each header for what is wired into the core and what is not |

## Codecs and the example

| path                            | contents                                                                    |
| ------------------------------- | --------------------------------------------------------------------------- |
| `src/demo/entryCoder.{c,h}`     | the entry codec: AppendEntries payloads (`internals.entry`)                 |
| `src/demo/protocolBinary.{c,h}` | the wire codec: complete, portable `kraftRpc` frames (`internals.protocol`) |
| `src/protoKit.{c,h}`            | PDU accumulation for stream transports                                      |
| `src/loopy-demo/`               | kraft-loopy: an example node on the loopy event loop using both codecs      |

## Threading model

One owner thread mutates a state; the owner can be registered
(`kraftStateOwnerSet`) so off-owner mutation is detected. Membership is
changed only inside a membership section, which publishes an immutable view
on exit. Other threads read that view and a few documented scalars
(guides/embedding.md, section 8), never the live node vectors. Node objects
outlive every reader hold on them. Reads of the log from other threads hold
`logReadLock`.

## Testing layers

| layer   | where                                                         | what it checks                                                                                                     |
| ------- | ------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------ |
| unit    | `kraftTest.c` (simulator), `kraftTestRunner.c`                | ~330 deterministic scenarios on a virtual-time cluster                                                             |
| fuzz    | `kraftFuzz*.c`, `chaos.c`                                     | Raft safety invariants under randomized faults                                                                     |
| sim     | `kraftSim.c`                                                  | membership churn; acknowledged-write durability, order, exactly-once; liveness; off-thread readers; view agreement |
| process | `kraftLinearizability*.c`, `tools/validate` cluster scenarios | real kraft-loopy processes: client histories under crash and partition faults, and checked fault scenarios         |

All four run through `kraft-validate` ([validation/README.md](validation/README.md)).
