# kraft documentation

kraft is a Raft consensus library in C. It implements consensus (elections,
replication, commit, membership changes, snapshots, leadership transfer,
ReadIndex) and leaves threads, sockets, timers and durable storage to the
program that embeds it.

Every page here names only functions, types and constants that exist in
`src/`; `kraft-validate docs-check` enforces it. The headers
(`src/kraft.h`, `src/rpc.h` and the feature headers) carry the full
contract of each function and remain the reference.

## Start here

| page                                       | for                                                                                           |
| ------------------------------------------ | --------------------------------------------------------------------------------------------- |
| [getting-started.md](getting-started.md)   | build kraft, run its tests, run a three-node example cluster                                  |
| [guides/embedding.md](guides/embedding.md) | embed kraft: the hooks it calls, the entry points you call, threading, restart, observability |
| [architecture.md](architecture.md)         | how the source is organised and how a request flows through it                                |

## Concepts and features

| page                                                               | covers                                                         |
| ------------------------------------------------------------------ | -------------------------------------------------------------- |
| [concepts/raft-fundamentals.md](concepts/raft-fundamentals.md)     | Raft itself: terms, elections, log matching, commit            |
| [concepts/multi-raft.md](concepts/multi-raft.md)                   | many Raft groups in one process (`multiRaft.h`)                |
| [features/leadership-transfer.md](features/leadership-transfer.md) | handing leadership to a chosen member (`leadershipTransfer.h`) |
| [features/read-index.md](features/read-index.md)                   | linearizable reads without a log write (`readIndex.h`)         |
| [features/snapshots.md](features/snapshots.md)                     | snapshot install and log compaction (`snapshot.h`)             |
| [features/crdt.md](features/crdt.md)                               | CRDT types and compaction hooks (`crdt.h`)                     |

## Reference

| page                                                     | covers                                                     |
| -------------------------------------------------------- | ---------------------------------------------------------- |
| [guides/custom-protocols.md](guides/custom-protocols.md) | the wire and entry codec hooks, and the codecs kraft ships |
| [reference/messages.md](reference/messages.md)           | RPC commands, statuses and the fields a frame carries      |

## Validation

| page                                         | covers                                                                   |
| -------------------------------------------- | ------------------------------------------------------------------------ |
| [validation/README.md](validation/README.md) | `kraft-validate`: profiles, hierarchical suites, results, local clusters |

## The example: kraft-loopy

`src/loopy-demo/` is a complete, runnable embedding of kraft on loopy (the
project's event loop): a cluster node with a replicated key-value store and a
client port. It uses the library's own codecs and shows every hook in
working code. It is a demonstration, not a production server; see
[guides/embedding.md](guides/embedding.md#what-kraft-loopy-does-not-do).
