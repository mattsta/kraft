# kraft-loopy: an example kraft node on the loopy event loop

kraft-loopy is a small replicated key-value server. It shows a complete
embedding of kraft on [loopy](https://github.com/mattsta/loopy), the project's event loop:
the reference wire codec (`src/demo/protocolBinary.h`) and entry codec
(`src/demo/entryCoder.h`), timers, peer transport, the membership
section, identity by port, and a client API. The multi-process
linearizability tests and the `kraft-validate cluster` scenarios run it.

It is an example, not a production server. Read
[What it does not do](#what-it-does-not-do) before relying on any
behaviour.

## Build

kraft-loopy is built when `KRAFT_BUILD_DEMOS=ON`. Every `kraft-validate`
profile builds it:

```
uv run --project tools/validate kraft-validate build debug
# binary: build-validate/debug/src/loopy-demo/kraft-loopy
```

## Run a cluster

Run clusters through `kraft-validate cluster`, which records every node in
a registry and acts only on processes it can prove it launched:

```
uv run --project tools/validate kraft-validate cluster --name dev start --size 3
uv run --project tools/validate kraft-validate cluster --name dev status
uv run --project tools/validate kraft-validate cluster --name dev client leader "SET k v" "GET k"
uv run --project tools/validate kraft-validate cluster --name dev pause leader
uv run --project tools/validate kraft-validate cluster --name dev logs 0
uv run --project tools/validate kraft-validate cluster --name dev stop
```

Or run one of the checked end-to-end scenarios (smoke, client-api, admin,
failover, pause-leader, stale-read, half-close, deposed-read,
forward-refused, client-reset, follower-loss, quorum-loss):

```
uv run --project tools/validate kraft-validate cluster scenario --list
uv run --project tools/validate kraft-validate cluster scenario failover --size 5
```

See [docs/validation/README.md](../../docs/validation/README.md#local-clusters).

To start a node by hand:

```
./kraft-loopy --listen 127.0.0.1:5001 --client 5101 --daemon \
    --cluster 127.0.0.1:5001,127.0.0.1:5002,127.0.0.1:5003
```

## Options

| option                                                     | meaning                                                                |
| ---------------------------------------------------------- | ---------------------------------------------------------------------- |
| `--listen ADDR:PORT`                                       | peer address and port (required). **The port is the node's id.**       |
| `--node ID`                                                | optional; must equal the listen port                                   |
| `--cluster ADDRS`                                          | the static initial membership, comma-separated `addr:port`             |
| `--client PORT`                                            | enable the client API on PORT                                          |
| `--data DIR`                                               | a per-node directory (used for process identity; the log is in memory) |
| `--cluster-id ID`                                          | cluster id (default 1)                                                 |
| `--election-min MS`, `--election-max MS`, `--heartbeat MS` | Raft timing (defaults 150, 300, 50)                                    |
| `--no-prevote`                                             | disable kraft's PreVote                                                |
| `--daemon`                                                 | do not read commands from stdin                                        |
| `-v`, `--verbose`                                          | verbose output                                                         |

`--join` is parsed but not implemented. `kraft-loopy --help` is the
authority.

## Client API

A line protocol on the `--client` port, one command per newline-terminated
line:

| command                     | reply                                                                        |
| --------------------------- | ---------------------------------------------------------------------------- |
| `SET key value`             | `+OK` once committed and applied on the leader                               |
| `GET key`                   | `$N` and the value, or `$-1` if absent; linearizable on every node (below)   |
| `INCR key`                  | `:N`, the new value                                                          |
| `DEL key`                   | `+OK`                                                                        |
| `STAT`                      | key-value store statistics                                                   |
| `STATUS`, `INFO`            | bulk text, `key:value` lines, one per field below                            |
| `SNAPSHOT`                  | bulk text with `size` and `last_index` (the snapshot is built and discarded) |
| `TRANSFER`, `ADD`, `REMOVE` | `-ERR ... not implemented`; nothing changes                                  |

A write sent to a follower is answered `-REDIRECT <leader-id>` (the
leader's port), or `-REDIRECT 0` while no leader is known.

Commands may be pipelined: they run one at a time in arrival order and are
answered in that order, so one connection completes at most one write per
commit round trip and one `GET` per confirming round; a client that wants
concurrency opens more connections. A client that half-closes (shuts down
its write side, as `printf ... | nc` does) still gets every answer, and the
node closes the connection after the last one is flushed.

`GET` is linearizable on every node. A leader answers it from its own
ReadIndex round, begun after the read arrived, once a quorum confirmed the
round and the node has applied through the round's index. A follower
forwards it to the leader (never redirects it) and answers once it has
applied through the index the leader certified. See
[docs/features/read-index.md](../../docs/features/read-index.md).

The named refusals, each an `-ERR` reply:

| reply                      | meaning                                                                                                                                |
| -------------------------- | -------------------------------------------------------------------------------------------------------------------------------------- |
| `READ_UNCONFIRMED ...`     | no leader confirmed the read within the read window (kraft's `KRAFT_READINDEX_TIMEOUT`); nothing was read, and the read may be retried |
| `NOT_COMMITTED ...`        | another leader's entry took the write's index; the write did not apply                                                                 |
| `UNKNOWN ...`              | the leader stopped leading before the write committed; it may or may not apply                                                         |
| `REFUSED ...`              | the leader refused the write (a leadership transfer's write freeze); nothing was appended                                              |
| `INCOMPLETE ...`           | the input ended inside a command line; the line was not executed                                                                       |
| `Line too long (max 64KB)` | a line can never complete; it was not executed, and the connection finishes                                                            |

The `STATUS` fields:

| field                          | meaning                                                                                                                               |
| ------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------- |
| `node_id`, `cluster_id`        | this node and its cluster                                                                                                             |
| `role`, `is_leader`            | the role as of the last kraft event; `is_leader` is kraft's role now                                                                  |
| `term`, `leader_id`            | the term, and the leader this node knows of (0: none)                                                                                 |
| `commit_index`, `last_applied` | the commit and apply frontiers                                                                                                        |
| `kv_keys`, `kv_memory`         | the key-value store's size                                                                                                            |
| `reads_parked`                 | gauge: the `GET`s this node holds now, waiting for a leader's confirmation or for apply                                               |
| `read_forwards_refused`        | counter: refusals of a forwarded `GET` this node received, each sending its read back to be forwarded again or refused at its window  |
| `replies_dropped`              | counter: answers that completed after their client's connection had closed (a reset with a command in flight), and so were never sent |

## What it does not do

- **No durable state.** The log and the term/vote record are in memory. A
  restarted node rejoins empty under the same identity, which is unsafe:
  it may vote twice in a term. No scenario restarts a node. A real
  embedding persists term and vote before replying (see
  [docs/guides/embedding.md](../../docs/guides/embedding.md), sections 5 and 9).
- **No membership changes or leadership transfer.** The commands refuse.
- **No snapshot install** between nodes.

## Source

| file                                                                         | role                                                                                 |
| ---------------------------------------------------------------------------- | ------------------------------------------------------------------------------------ |
| `main.c`                                                                     | options, signals, stdin commands, startup                                            |
| `loopyServer.c`                                                              | the kraft embedding: hooks, codecs, membership seating, the receive loop             |
| `loopyPlatform.c`, `loopyTransport.c`, `loopyConnection.c`, `loopySession.c` | event loop ownership, TCP listen and connect, per-connection I/O, the peer handshake |
| `loopyTimers.c`                                                              | election and heartbeat timers                                                        |
| `loopyCluster.c`                                                             | static membership bookkeeping                                                        |
| `loopyKV.c`                                                                  | the key-value state machine                                                          |
| `loopyClientAPI.c`                                                           | the client API                                                                       |
| `loopyEchoTest.c`, `loopyHandshakeTest.c`                                    | transport self-tests (`loopy-echo-test`, `loopy-handshake-test`)                     |
