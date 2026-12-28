# Validation

`kraft-validate` (in [`tools/validate`](../../tools/validate)) builds and
validates kraft. Local runs and CI use the same command:

```
uv run --project tools/validate kraft-validate run quick
uv run --project tools/validate kraft-validate run standard --profile tsan
uv run --project tools/validate kraft-validate run quick --only '^sim'
uv run --project tools/validate kraft-validate list extended
uv run --project tools/validate kraft-validate build asan tsan
uv run --project tools/validate kraft-validate cluster scenario smoke
uv run --project tools/validate kraft-validate docs-check
uv run --project tools/validate kraft-validate crash kraft-loopy
uv run --project tools/validate kraft-validate report
uv run --project tools/validate kraft-validate unit 119 121 --profile debug
```

`unit` builds a profile and runs the named `kraft-test` rows, each to its
own log under `build-validate/unit/<time>/`. With no numbers it runs every
row. A row number selects the function in `kraft-test`'s run order, while
the `[TEST n]` printed inside the output is a runtime counter.

`determinism` replays one seed several ways and compares every field of
the JSON reports, across all of those runs. kraft-sim's report holds two
digests:

- **`nodeDigest`:** per node, the final term, role, commit index, last
  applied, and the log chain digest at commit, which folds every committed
  entry. Two runs agree only if every node ended with the same committed
  log.
- **`trace`:** one digest of every node's state at 64 evenly spaced steps
  and once after the settle. The first differing point says _where_ two
  replays stopped agreeing, and it catches a difference that converges
  again before the end.

Differences are listed `nodeDigest` first, then `trace`, then the rest.
The verdict names the first differing field with two runs' values
(`firstDifference`) and the first differing trace point (`firstDivergence`,
with its step). Exit status: 0 all agree, 1 a difference, 2 a usage or
launch error. `--json FILE` also writes the verdict to a file.

Because the simulator drives kraft's clock, a sim seed gives identical
reports on every build. Comparing a case with its reader-thread variant
checks that readers do not perturb consensus; `--ignore` names the
fields that describe the readers themselves.

```
uv run --project tools/validate kraft-validate determinism sim-n5 --seed 735256
uv run --project tools/validate kraft-validate determinism sim-n7-churn10 --seed 735256 --profiles debug release asan tsan
uv run --project tools/validate kraft-validate determinism sim-n5 sim-n5-readers --seed 735256 --ignore stats.readerIterations readers
```

**Simulators built elsewhere.** `--binary PATH` (repeatable) runs a suite
case's kraft-sim command on each given binary, at every `--seed` and every
`--readers` count (`0,4` or `0 4`), and compares each seed's runs. It
builds nothing, so it compares kraft-sim builds made with another
project's flags and dependencies. Across reader counts it ignores
`readers` and `stats.readerIterations` by itself.

```
uv run --project tools/validate kraft-validate determinism sim-n5 --binary build-validate/asan/src/kraft-sim --binary build-validate/release/src/kraft-sim --seed 735256 --readers 0,4 --json build-validate/determinism.json
```

`--no-build` uses the profiles' existing builds. The suites run
determinism that way, inside a run that already built them:
`determinism-sim-n5` and `determinism-sim-readers` at standard, and
`determinism-sim-n7-churn` (with release) at extended.

`kraft-validate --help` and `kraft-validate run --help` list every option.
The tool is plain Python (3.11+, standard library only). Its own tests:

```
uv run --project tools/validate python -m unittest discover -s tools/validate/tests
```

Exit status: 0 when every case passed, 1 when any case did not pass, and 2
on usage, toolchain or build errors.

## Levels and tiers

Suites are declared in [`tools/validate/suites.toml`](../../tools/validate/suites.toml).
Levels are hierarchical: running a level runs every level below it.

| level    | intent                                       | typical wall time |
| -------- | -------------------------------------------- | ----------------- |
| smoke    | the deterministic unit suite                 | < 1 min           |
| quick    | + short fuzz/sim seed sweeps, process smoke  | minutes           |
| standard | + ASan/UBSan and TSan builds, longer sweeps  | tens of minutes   |
| extended | + large clusters, long chaos, release builds | hours             |
| stress   | + 30-minute soak runs                        | hours             |

Each case belongs to a tier, which is the layer of the system it exercises:

| tier    | tool(s)                                             | checks                                                                                                                                                           |
| ------- | --------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| unit    | `kraft-test`                                        | ~330 deterministic scenarios, each pinned to a defect or invariant                                                                                               |
| fuzz    | `kraft-fuzz`, `-chaos`, `-multi`, `-combo`, `-crdt` | Raft safety invariants under randomized faults on a fixed membership                                                                                             |
| sim     | `kraft-sim`                                         | membership churn through the real API; acknowledged-write durability, real-time order and exactly-once; liveness after heal; off-thread readers (run under TSan) |
| process | `kraft-linearizability` + `kraft-loopy`             | real multi-process cluster, client-history linearizability checker                                                                                               |

Filters compose: `--profile`, `--tier` and `--only REGEX` all narrow the
selected level.

A process-tier PASS has to carry evidence. Each `lin-*` case writes, in
its work directory:

- `lin.json`, the checker's verdict;
- `lin.json.stats.json`: completed writes, completed reads, reads that
  observed a write, and the incomplete operations by cause (`send`,
  `recv`, `errorReply`, `redirectUnknown`, `redirectConnect`,
  `redirectDepth`) with the first error reply;
- `history.txt`, one operation per line.

A run with no completed write, or no read that observed one, is reported
`VACUOUS` and fails, whatever the checker says.

## Profiles

| profile | flags                                         |
| ------- | --------------------------------------------- |
| debug   | `-O0 -g`                                      |
| asan    | AddressSanitizer + UndefinedBehaviorSanitizer |
| tsan    | ThreadSanitizer                               |
| release | `-O2`                                         |

Each profile builds into `build-validate/<profile>/`. The build compiles
every kraft-owned target by name: the libraries embedders link, the
executables the suites run, and loopy-demo's test programs. A target
nothing builds rots unnoticed. Dependencies' own examples are not built.
Validation builds use `USE_TLS=OFF` (`--tls` to change). No test
exercises TLS, and a TLS configure fetches Python packages for mbedtls
from PyPI.

The compiler is `--cc`, else `$CC`, else the first one found that compiles
a C23 probe (`-std=gnu23` with `<stdckdint.h>`: clang >= 18, gcc >= 14;
Apple clang 16 does not qualify). With a non-Apple clang on macOS the tool
links with an LLVM `ld64.lld`, taken from the compiler's own toolchain or
else the newest Homebrew `lld` keg. The system linker cannot read some
objects that newer LLVM emits under the sanitizers.

## Results

Every run writes `build-validate/runs/<run-id>/`, and `runs/latest` points
at the newest run:

- `results.jsonl` has one JSON object per case, with these fields:
  - `id`, `case`, `level`, `tier`, `profile`, `seed`
  - `status`: one of `pass`, `fail`, `crash` (killed by a signal), `timeout`, `missing`, `build_failed`, `known_fail` or `unexpected_pass` (see below)
  - `exit`, `duration_s`, `log`
  - `replay`: the exact command, with environment, to rerun the case
  - `artifacts`: any JSON report the tool wrote, embedded (e.g. `kraft-sim`'s statistics)
- `summary.json` / `summary.txt` hold counts by tier and status, and every non-passing case with its log and replay command.
- `logs/<case>.log` holds the full output of each case.
- `work/<case>/` is per-case scratch: cluster data dirs, histories and reports.

`report` reads a run back: the summary, then every case's status with the
evidence its own reports carry. For a lin case that is the completed
operations, writes, reads that observed a write, and incomplete operations
by cause. For a scenario it is the failed checks, the nodes it killed, and
every unplanned death with its cause.

```
uv run --project tools/validate kraft-validate report
uv run --project tools/validate kraft-validate report 20261104T194607Z --tier process
uv run --project tools/validate kraft-validate report --not-passing
```

A case may be tagged `known_defect = "<id>"` in the suite file when it
exposes an open defect. A tagged case that fails or crashes reports
`known_fail`; one that passes reports `unexpected_pass`. Neither fails the
run: a seed-dependent defect passes on some seeds, and a real fix shows as
every seed of the case reading `unexpected_pass`, at which point the tag is
removed.

Seeded cases sweep `BASE, BASE+1, ...`. `--seed N` fixes `BASE`, so a run
can be repeated exactly. On a timeout the case's whole process group is
killed, so spawned cluster nodes never outlive it.

## Local clusters

`kraft-validate cluster` runs kraft-loopy clusters on this machine without
ad-hoc process handling. Options before the subcommand select the cluster
(`--name`, default `dev`) and the build (`--profile`, default `debug`).

```
uv run --project tools/validate kraft-validate cluster --name dev start --size 3
uv run --project tools/validate kraft-validate cluster --name dev status
uv run --project tools/validate kraft-validate cluster --name dev client leader "SET k v" "GET k"
uv run --project tools/validate kraft-validate cluster --name dev kill leader
uv run --project tools/validate kraft-validate cluster --name dev pause 25001
uv run --project tools/validate kraft-validate cluster --name dev resume 25001
uv run --project tools/validate kraft-validate cluster --name dev logs 0 --lines 80
uv run --project tools/validate kraft-validate cluster --name dev stop
uv run --project tools/validate kraft-validate cluster list
uv run --project tools/validate kraft-validate cluster strays
uv run --project tools/validate kraft-validate cluster strays --stop
```

A node is named by its id (its listen port), by `leader` (the node that
accepts a write), or by `0` (the first node).

Each cluster is recorded in `build-validate/clusters/<name>/cluster.json`:
every node's pid, exact argv, ports, log file and start time. Every
operation acts only on processes whose pid and argv both match the
registry, so a reused pid is never mistaken for a node. Ports are checked
before launch; by default the first free range from 25000 is used.

### Scenarios

`cluster scenario NAME` starts its own cluster, drives it through the
client API and injected faults, checks the outcome, writes
`scenario-NAME.json` beside the registry (and to `--json PATH`), and stops
the cluster. The suites run each one as a `scenario-*` case.

```
uv run --project tools/validate kraft-validate cluster scenario --list
uv run --project tools/validate kraft-validate cluster scenario smoke
uv run --project tools/validate kraft-validate cluster --profile release scenario failover --size 5
uv run --project tools/validate kraft-validate cluster --profile release scenario failover --size 5 --repeat 10
```

`--repeat N` runs the scenario N times, each on a fresh cluster, and passes
only if every run passes. The result adds a `runs` summary: how many
passed, and each failing run's failed checks and unplanned deaths.
Intermittent faults (a node killed by a write to a closed peer on some
startups) show only this way.

| scenario        | checks                                                                                                                                                   |
| --------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `smoke`         | exactly one node accepts a write, the others redirect to it, the leader reads it back                                                                    |
| `client-api`    | SET, GET, INCR and DEL semantics on the leader                                                                                                           |
| `admin`         | STATUS, INFO and SNAPSHOT fields; TRANSFER, ADD and REMOVE refuse                                                                                        |
| `failover`      | crash the leader: a new leader is elected and still holds the acknowledged write                                                                         |
| `pause-leader`  | freeze the leader until a new one is elected, then thaw it: it acknowledges nothing the new leader lacks, steps down, and writes from both terms survive |
| `stale-read`    | a follower read issued after an acknowledged write returns it                                                                                            |
| `half-close`    | a client that sends its commands and half-closes still gets every reply                                                                                  |
| `follower-loss` | crash a follower: the majority still acknowledges writes                                                                                                 |
| `quorum-loss`   | crash a majority: the survivor acknowledges no write                                                                                                     |

Every scenario also checks `no_unplanned_node_death`: no node died that it
did not kill on purpose. No scenario restarts a node: kraft-loopy keeps its
log in memory, and a node restarted without its log and vote is unsafe.

### When a node dies

When a node dies, `status`, `stop` and every scenario record why:

- the **exit status** when this process launched the node
  (`signal SIGPIPE`, `exit 0`, ...), with the last lines of its log;
- the operating system's **crash report** when one exists, summarised
  beside the node's log as `<log>.crash.txt`: the signal, the abort
  message and the crashing thread.

A node that is alive but never opens its client port gets its stacks
sampled to `<log>.stacks.txt`. The crash summary is also available for any
process:

```
uv run --project tools/validate kraft-validate crash kraft-loopy --pid 12345
uv run --project tools/validate kraft-validate crash kraft-loopy
```

Crash reports are read on macOS. Elsewhere the command reports none.

### Strays

A stray is a kraft-loopy process of this repository's builds that no
registry records and no live parent owns: left behind by a killed run.
`run` refuses to run process-tier cases while any exists, because a stray
holds ports and answers whatever binds its peers' ports.

Suite commands may use `{python}` (the interpreter running kraft-validate),
`{out}` (the build and results root) and `{profile}` to run one of the tool's
own workflows as a case.

## Documentation check

```
uv run --project tools/validate kraft-validate docs-check --verbose
```

It covers every Markdown file kraft owns: the README, `docs/`, and the
READMEs under `src/` and `tools/`. It reports:

- every kraft identifier (`kraftFoo`, `KRAFT_FOO`) or `#include`d header a
  doc names that exists nowhere in `src/` or the CMake files (not checked
  in `docs/validation/`, which quotes historical names);
- every relative link to a file that does not exist;
- **every documented command that does not run.** Each `kraft-validate`
  command line is parsed by kraft-validate's own argument parser, so a
  renamed subcommand, a removed option or a wrong choice is reported with
  the parser's message. Each `--long` option given to a kraft executable
  (`kraft-loopy`, `kraft-sim`, `kraft-linearizability`, the fuzzers) must
  exist in that executable's own sources, found from CMake's
  `add_executable`. An inline mention of a command without its arguments
  is accepted; a fenced command must be complete.

CI runs it.
