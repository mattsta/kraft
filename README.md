# kraft: Kit (for) Raft

kraft is a Raft consensus library in C, meant to be the testable, verifiable
core of strongly consistent distributed systems. It implements consensus and
leaves threads, sockets, timers and durable storage to the program that
embeds it, through a table of hooks.

What it provides:

- **Raft consensus:** pre-vote and elections, log replication with bounded
  catch-up repair, commit, check-quorum.
- **Membership changes:** one member at a time through joint consensus, with
  voters and learners, and rollback on log truncation. Every configuration
  entry is seated whole, so all nodes at one configuration agree on its
  members.
- **Snapshots:** install with digest-checked chunks, and log compaction.
- **Leadership transfer:** handle-based episodes with definite outcomes.
- **ReadIndex:** linearizable reads, including reads forwarded by followers.
- **Forwarded proposals:** followers forward writes to the leader.
- **Multi-raft:** many groups per process.
- **Thread-safe reads:** a published membership view and other documented
  read functions are safe from threads other than the owner.
- **Reference codecs:** a wire codec (`src/demo/protocolBinary.h`) and an
  entry codec (`src/demo/entryCoder.h`).

## Quick start

```
uv run --project tools/validate kraft-validate run quick               # build + validate
uv run --project tools/validate kraft-validate cluster scenario smoke  # run the example cluster
```

kraft needs a C23 compiler (clang >= 18 or gcc >= 14) and CMake >= 4.1.
Its dependencies (datakit, kvidxkit, loopy) are fetched by CMake on the
first configure. [docs/getting-started.md](docs/getting-started.md) covers
building by hand, using local checkouts of the dependencies, and running a
cluster.

## Documentation

- [docs/getting-started.md](docs/getting-started.md): build, test, run an example cluster.
- [docs/guides/embedding.md](docs/guides/embedding.md): how to embed kraft. The contract between kraft and your program.
- [docs/architecture.md](docs/architecture.md): how the source is organised.
- [docs/README.md](docs/README.md): every page, including feature guides and reference.
- [docs/validation/](docs/validation/README.md): the validation tooling.

## Layout

| path                                                                                                        | contents                                                                                                    |
| ----------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| `src/kraft.{c,h}`, `src/rpc*.{c,h}`                                                                         | the consensus core: state, elections, replication, membership, commit                                       |
| `src/leadershipTransfer.*`, `src/readIndex.*`, `src/snapshot.*`, `src/proposalForward.*`, `src/multiRaft.*` | features built on the core                                                                                  |
| `src/demo/`                                                                                                 | the reference codecs: `entryCoder` (entries) and `protocolBinary` (wire)                                    |
| `src/loopy-demo/`                                                                                           | **kraft-loopy**, a runnable example node on the loopy event loop                                            |
| `src/kraftTest*.c`                                                                                          | the deterministic simulator harness and ~330 unit scenarios                                                 |
| `src/kraftFuzz*.c`, `src/kraftSim.c`                                                                        | randomized fuzzers and the consistency simulator                                                            |
| `src/kraftLinearizability*.c`                                                                               | the multi-process linearizability harness                                                                   |
| `tools/validate/`                                                                                           | `kraft-validate`: builds, suites, results, local clusters, fault scenarios, crash summaries, the docs check |

## Status

kraft's own suites run through `kraft-validate`:

- **Unit:** ~330 deterministic scenarios.
- **Fuzz:** randomized faults on a fixed membership.
- **Sim:** `kraft-sim`, with membership churn, acknowledged-write durability,
  real-time order and exactly-once checks, and off-thread readers under
  ThreadSanitizer.
- **Process:** multi-process kraft-loopy clusters: a linearizability
  checker under crash and partition faults, and checked end-to-end
  scenarios (failover, a frozen leader, follower and quorum loss, stale
  reads).

Each runs in debug, AddressSanitizer/UBSan, ThreadSanitizer and release
builds.
