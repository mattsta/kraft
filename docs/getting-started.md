# Getting started

kraft is a Raft consensus library in C. This page builds it, runs its test
suites, and starts a three-node cluster of **kraft-loopy**, the in-repo
example server. To embed kraft in your own program, continue with
[guides/embedding.md](guides/embedding.md).

## Requirements

- A C23 compiler: clang >= 18 or gcc >= 14. It must accept `-std=gnu23` and
  provide `<stdckdint.h>` (Apple clang 16 does not; use Homebrew LLVM on
  macOS).
- CMake >= 4.1.
- [uv](https://docs.astral.sh/uv/), for the validation tool.
- git and network access on the first configure: CMake fetches the
  dependencies (datakit, kvidxkit, and loopy for the example) from their
  public repositories' `main` branches into the build tree, and links each
  as `deps/<name>`.

Dependencies resolve through DepsManager
([`cmake/deps-manager/DepsManager.cmake`](../cmake/deps-manager/DepsManager.cmake),
whose header documents every mode). To build against your own checkouts,
put them (or symlinks to them) at `deps/<name>`, point `DEPS_<NAME>_PATH` at
them, or keep them under `DEPS_LOCAL_ROOT` (default `~/repos`).
`DEPS_MODE=remote` fetches every one. The declarations are in
[`deps/deps.cmake`](../deps/deps.cmake).

## Build and test

The simplest path is the validation tool, which picks a C23 compiler,
configures a build tree per profile and builds every kraft target:

```
uv run --project tools/validate kraft-validate build debug
uv run --project tools/validate kraft-validate run smoke     # unit suite
uv run --project tools/validate kraft-validate run quick     # + fuzz/sim sweeps
```

Results land in `build-validate/runs/latest/` (see
[validation/README.md](validation/README.md)).

To build by hand:

```
CC=clang-18 cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug \
    -DKRAFT_BUILD_TESTS=ON -DKRAFT_BUILD_DEMOS=ON -DUSE_TLS=OFF
cmake --build build -j
./build/src/kraft-test            # ~330 deterministic scenarios
```

| CMake option        | default | effect                                                                                                         |
| ------------------- | ------- | -------------------------------------------------------------------------------------------------------------- |
| `KRAFT_BUILD_TESTS` | ON      | unit tests, fuzzers, `kraft-sim`, `kraft-linearizability`, `kraft-bench`                                       |
| `KRAFT_BUILD_DEMOS` | OFF     | `src/loopy-demo`: the `kraft-loopy` server and its test programs                                               |
| `USE_TLS` (loopy)   | ON      | TLS in the loopy dependency; its configure step fetches Python packages for mbedtls. Nothing in kraft needs it |

The libraries an embedder links are `kraft-static` (or the shared
`kraft-library`) and `kraft-demo-impl`, the entry coder.

## Run a three-node cluster

`kraft-loopy` names every node by its listen port and takes the full member
list with `--cluster`. In three terminals:

```
./build/src/loopy-demo/kraft-loopy --listen 127.0.0.1:5001 --client 5101 \
    --cluster 127.0.0.1:5001,127.0.0.1:5002,127.0.0.1:5003
./build/src/loopy-demo/kraft-loopy --listen 127.0.0.1:5002 --client 5102 \
    --cluster 127.0.0.1:5001,127.0.0.1:5002,127.0.0.1:5003
./build/src/loopy-demo/kraft-loopy --listen 127.0.0.1:5003 --client 5103 \
    --cluster 127.0.0.1:5001,127.0.0.1:5002,127.0.0.1:5003
```

One node wins an election within a few hundred milliseconds and logs
`[KRAFT] ELECTION won: ... votes=2/2 cluster=3` (or `3/2`: the count of votes
received against the majority needed).

Each node's terminal accepts commands (`SET key value`, `GET key`,
`DEL key`, `INCR key`, `STAT`, `STATUS`, `QUIT`). The `--client` port speaks
a small Redis-like protocol: `+OK`, `$N` bulk values, `:N` integers, and
`-REDIRECT N` from a follower, where `N` is the leader's node id, i.e. its
port. [src/loopy-demo/README.md](../src/loopy-demo/README.md) lists every
command.

`kraft-validate cluster` does all of this for you, records each node in a
registry, and injects faults into verified processes:

```
uv run --project tools/validate kraft-validate cluster --name dev start --size 3
uv run --project tools/validate kraft-validate cluster --name dev client leader "SET greeting hello" "GET greeting"
uv run --project tools/validate kraft-validate cluster --name dev kill leader
uv run --project tools/validate kraft-validate cluster --name dev client leader "GET greeting"
uv run --project tools/validate kraft-validate cluster --name dev stop
```

kraft-loopy keeps its log and its term/vote record in memory: restart a node
and it rejoins empty. Its reads are served from local state, so they are not
linearizable. It demonstrates how to wire kraft, not how to
deploy it.
See [guides/embedding.md](guides/embedding.md) for what a production embedder
adds.

## Where to go next

- [guides/embedding.md](guides/embedding.md): the hooks kraft calls, the entry
  points you call, threading, restart and observability.
- [concepts/raft-fundamentals.md](concepts/raft-fundamentals.md): Raft itself.
- Features: [leadership transfer](features/leadership-transfer.md),
  [ReadIndex](features/read-index.md), [snapshots](features/snapshots.md),
  [multi-raft](concepts/multi-raft.md), [CRDT compaction](features/crdt.md).
- [guides/custom-protocols.md](guides/custom-protocols.md): wire and entry
  codecs.
- [reference/messages.md](reference/messages.md): RPC commands and statuses.
