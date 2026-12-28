"""The `kraft-validate` command.

    kraft-validate run quick                 build what the level needs, run it
    kraft-validate run standard --profile tsan
    kraft-validate run quick --only '^sim'   cases whose id matches a regex
    kraft-validate list extended             what a level runs
    kraft-validate build asan tsan           build profiles only
    kraft-validate docs-check                docs naming things the code lacks
    kraft-validate crash kraft-loopy --pid N why a process died (OS crash report)
    kraft-validate cluster scenario smoke    run kraft-loopy end to end (registry-backed)
    kraft-validate cluster scenario --list   every scenario: smoke, failover, pause-leader, ...
    kraft-validate cluster start|status|client|kill|pause|resume|logs|stop|list|strays

Exit status: 0 every case passed; 1 a case did not pass; 2 usage, toolchain
or (without --keep-going) build failure.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

import json

from kraft_validate import (build, cluster, crashes, determinism, docs,
                            profiles, results, runner, scenarios, suites,
                            toolchain)

PACKAGE_DIR = Path(__file__).resolve().parent
DEFAULT_REPO = PACKAGE_DIR.parents[3]  # tools/validate/src/kraft_validate -> repo
DEFAULT_SUITES = DEFAULT_REPO / "tools" / "validate" / "suites.toml"


def log(msg: str) -> None:
    print(f"[kraft-validate] {msg}", file=sys.stderr, flush=True)


def git_commit(repo: Path) -> str:
    def out(*args: str) -> str:
        r = subprocess.run(["git", "-C", str(repo), *args],
                           capture_output=True, text=True)
        return r.stdout.strip() if r.returncode == 0 else ""

    commit = out("rev-parse", "--short", "HEAD") or "unknown"
    dirty = subprocess.run(["git", "-C", str(repo), "diff", "--quiet"]).returncode
    return commit + ("+dirty" if dirty else "")


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="kraft-validate",
        description="Build kraft in named profiles and run hierarchical "
        "validation suites with structured results.",
    )
    p.add_argument("--repo", type=Path, default=DEFAULT_REPO,
                   help="kraft checkout (default: the one containing this tool)")
    p.add_argument("--out", type=Path, default=None,
                   help="build + results root (default: <repo>/build-validate)")
    p.add_argument("--suites", type=Path, default=DEFAULT_SUITES,
                   help="suite file (default: tools/validate/suites.toml)")
    p.add_argument("--cc", default=None,
                   help="C compiler (default: $CC, else the first C23-capable one)")
    p.add_argument("--tls", action="store_true",
                   help="build loopy with TLS (default off: no test uses TLS, "
                   "and a TLS configure fetches Python packages from PyPI)")
    p.add_argument("--build-jobs", type=int, default=os.cpu_count() or 4)
    sub = p.add_subparsers(dest="command", required=True)

    def filters(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("level", nargs="?", default="quick")
        sp.add_argument("--profile", choices=sorted(profiles.PROFILES))
        sp.add_argument("--tier", choices=suites.TIERS)
        sp.add_argument("--only", metavar="REGEX",
                        help="only cases whose id matches REGEX")

    r = sub.add_parser("run", help="build what a level needs and run it")
    filters(r)
    r.add_argument("--seed", type=int, default=None,
                   help="seed base (default: derived from the clock)")
    r.add_argument("--seeds", type=int, default=None,
                   help="sweep N seeds for every seeded case instead of its "
                   "own count")
    r.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2),
                   help="cases run in parallel")
    r.add_argument("--keep-going", action="store_true",
                   help="record cases of a profile that failed to build as "
                   "build_failed and run the rest")

    ls = sub.add_parser("list", help="list the cases a level runs")
    filters(ls)

    b = sub.add_parser("build", help="configure and build profiles")
    b.add_argument("profiles", nargs="*", default=["debug"],
                   choices=sorted(profiles.PROFILES))

    cl = sub.add_parser("cluster", help="operate local kraft-loopy clusters "
                        "(registry-backed: start, status, client, faults, scenarios, stop)")
    cl.add_argument("--name", default="dev", help="cluster name (default: dev)")
    cl.add_argument("--profile", default="debug",
                    choices=sorted(profiles.PROFILES),
                    help="build profile whose kraft-loopy to run")
    csub = cl.add_subparsers(dest="cluster_command", required=True)
    cs = csub.add_parser("start", help="launch nodes and record the registry")
    cs.add_argument("--size", type=int, default=3)
    cs.add_argument("--base-port", type=int, default=None,
                    help="first node port (default: first free range from 25000)")
    csub.add_parser("status", help="verified state of every registered node")
    csub.add_parser("stop", help="stop the registered, verified processes")
    csub.add_parser("list", help="every registered cluster")
    st = csub.add_parser("strays", help="kraft-loopy processes of this repo "
                         "that no registry or harness owns")
    st.add_argument("--stop", action="store_true",
                    help="stop them (argv re-verified before each signal)")
    cc = csub.add_parser("client", help="send commands to one node")
    cc.add_argument("node", help="node id (its port), \"leader\", or 0 for the first")
    cc.add_argument("commands", nargs="+", help='e.g. "SET k v" "GET k"')
    for op, what in (("kill", "crash one node (SIGKILL)"),
                     ("pause", "freeze one node (SIGSTOP)"),
                     ("resume", "thaw a frozen node (SIGCONT)")):
        f = csub.add_parser(op, help=what)
        f.add_argument("node", help="node id (its port), \"leader\", or 0 for the first")
    lg = csub.add_parser("logs", help="the tail of one node's log")
    lg.add_argument("node", help="node id (its port), \"leader\", or 0 for the first")
    lg.add_argument("--lines", type=int, default=40)
    sc = csub.add_parser("scenario", help="start a cluster, run a named "
                         "end-to-end scenario, check it, stop")
    sc.add_argument("scenario", nargs="?", choices=sorted(scenarios.SCENARIOS),
                    help="which scenario (see --list)")
    sc.add_argument("--list", action="store_true",
                    help="list the scenarios and what each checks")
    sc.add_argument("--size", type=int, default=None,
                    help="cluster size (default: the scenario's own)")
    sc.add_argument("--base-port", type=int, default=None)
    sc.add_argument("--repeat", type=int, default=1,
                    help="run it N times, each on a fresh cluster; passes only "
                    "if every run passes (intermittent faults need this)")
    sc.add_argument("--json", type=Path, default=None,
                    help="also write the result to this file")

    dc = sub.add_parser("docs-check",
                        help="report kraft identifiers and headers the docs "
                        "name that exist nowhere in the sources")
    dc.add_argument("--verbose", action="store_true",
                    help="list every missing name, not just counts")

    ut = sub.add_parser("unit", help="build a profile and run kraft-test rows "
                        "by number (all rows when none is given)")
    ut.add_argument("tests", nargs="*", type=int,
                    help="row numbers, as printed by kraft-test ([TEST n])")
    ut.add_argument("--profile", default="debug",
                    choices=sorted(profiles.PROFILES))

    dt = sub.add_parser("determinism", help="run one case at one seed under "
                        "several profiles and compare the reports field by "
                        "field (the simulator drives kraft's clock, so a "
                        "seed must replay)")
    dt.add_argument("cases", nargs="+", help="suite case ids, e.g. sim-n5; "
                    "several compare variants that must agree "
                    "(sim-n5 sim-n5-readers)")
    dt.add_argument("--seed", type=int, nargs="+", required=True,
                    help="one seed (with --profiles), or several (with --binary)")
    dt.add_argument("--profiles", nargs="+", default=None,
                    choices=sorted(profiles.PROFILES),
                    help="build and run under these profiles (default: debug release)")
    dt.add_argument("--no-build", action="store_true",
                    help="with --profiles: use the existing builds, build nothing")
    dt.add_argument("--binary", type=Path, action="append", default=[],
                    help="a kraft-sim to run, by path (repeatable): compares "
                    "simulators built elsewhere; builds nothing")
    dt.add_argument("--readers", nargs="+", default=None,
                    help="with --binary: reader counts to run each binary at "
                    "(e.g. 0,4 or 0 4; default 0)")
    dt.add_argument("--json", type=Path, default=None,
                    help="also write the verdict to this file")
    dt.add_argument("--ignore", nargs="*", default=[],
                    help="report fields expected to differ (dotted paths), "
                    "e.g. stats.readerIterations readers")

    rp = sub.add_parser("report", help="a run's summary and every case's "
                        "status with its evidence (default: the latest run)")
    rp.add_argument("run", nargs="?", default="latest",
                    help="run id under build-validate/runs (default: latest)")
    rp.add_argument("--tier", choices=suites.TIERS)
    rp.add_argument("--not-passing", action="store_true",
                    help="only cases that did not pass")

    cr = sub.add_parser("crash", help="summarise the operating system's crash "
                        "report for a dead process")
    cr.add_argument("process", help="process name, e.g. kraft-loopy")
    cr.add_argument("--pid", type=int, default=None,
                    help="the dead process; default: its most recent crash")
    cr.add_argument("--since-hours", type=float, default=24.0,
                    help="only reports this recent")
    return p


def cmd_list(args, suite: suites.SuiteFile) -> int:
    specs = suites.select(suite, args.level, profile=args.profile,
                          only=args.only, tier=args.tier)
    for s in specs:
        print(f"{s.tier:<8} {s.profile:<8} {s.id:<28} seeds={s.seeds:<3} "
              f"timeout={s.timeout:<5} {' '.join(s.cmd)}")
    total = sum(max(1, s.seeds) for s in specs)
    print(f"# {len(specs)} specs, {total} cases at level {args.level}",
          file=sys.stderr)
    return 0


def cmd_build(args, out: Path) -> int:
    tc = toolchain.select(args.cc)
    ok = True
    for name in args.profiles:
        res = build.build_profile(args.repo, out, profiles.get(name), tc,
                                  tls=args.tls, jobs=args.build_jobs, log=log)
        for e in res.errors:
            log(f"  {e}")
        ok &= res.ok
    return 0 if ok else 2


def cmd_run(args, out: Path, suite: suites.SuiteFile) -> int:
    specs = suites.select(suite, args.level, profile=args.profile,
                          only=args.only, tier=args.tier)
    if not specs:
        log(f"no cases at level {args.level} for the given filters")
        return 0

    # A stray node from an earlier run holds ports and answers whatever
    # later binds its peers' ports: process-tier results beside one are not
    # evidence of anything.  Refuse rather than run beside it.
    if any(s.tier == "process" for s in specs):
        found = cluster.strays(out / "clusters", args.repo)
        if found:
            for s in found:
                log(f"stray node pid {s['pid']}: {' '.join(s['argv'])}")
            log("process-tier cases refuse to run beside stray nodes; "
                "stop them with: kraft-validate cluster strays --stop")
            return 2

    tc = toolchain.select(args.cc)
    run_id = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    seed_base = args.seed if args.seed is not None else int(time.time()) % 1_000_000
    run_dir = out / "runs" / run_id
    cases = suites.expand(specs, seed_base, args.seeds)
    log(f"run {run_id}: level={args.level} cases={len(cases)} "
        f"seed_base={seed_base} -> {run_dir}")

    build_dirs: dict[str, Path] = {}
    failed: set[str] = set()
    for name in dict.fromkeys(s.profile for s in specs):
        res = build.build_profile(args.repo, out, profiles.get(name), tc,
                                  tls=args.tls, jobs=args.build_jobs, log=log)
        build_dirs[name] = res.build_dir
        if not res.ok:
            for e in res.errors:
                log(f"  {e}")
            if not args.keep_going:
                return 2
            failed.add(name)

    def progress(r: runner.CaseResult) -> None:
        log(f"{r.status:<12} {r.profile:<8} {r.id:<36} {r.duration_s:7.1f}s")

    res = runner.run_all(cases, run_id=run_id, run_dir=run_dir,
                         build_dirs=build_dirs, failed_profiles=failed,
                         jobs=args.jobs, on_result=progress)
    info = results.RunInfo(
        run_id=run_id, level=args.level, seed_base=seed_base, tls=args.tls,
        jobs=args.jobs, commit=git_commit(args.repo), toolchain=tc.describe(),
        filters={"profile": args.profile, "tier": args.tier, "only": args.only},
    )
    summary = results.write(run_dir, info, res)
    sys.stderr.write(results.render_text(summary))
    return 0 if summary["ok"] else 1


def cmd_cluster(args, out: Path) -> int:
    root = out / "clusters"
    binary = out / args.profile / "src" / "loopy-demo" / "kraft-loopy"
    # Nodes run with the profile's sanitizer options, as a suite case's
    # would; a value the caller set explicitly wins.
    for k, v in profiles.get(args.profile).env.items():
        os.environ.setdefault(k, v)
    c = args.cluster_command
    if c == "start":
        rec = cluster.start(root, args.name, binary, args.size,
                            base_port=args.base_port, log=log)
        print(json.dumps(cluster.status(root, rec.name), indent=2))
        return 0
    if c == "status":
        st = cluster.status(root, args.name)
        print(json.dumps(st, indent=2))
        return 0 if all(n["state"] == "alive" for n in st["nodes"]) else 1
    if c == "stop":
        cluster.stop(root, args.name, log=log)
        return 0
    if c == "list":
        for rec in cluster.list_clusters(root):
            alive = sum(cluster.node_state(n) == "alive" for n in rec.nodes)
            print(f"{rec.name:<16} {rec.state:<8} {alive}/{len(rec.nodes)} alive  "
                  f"{cluster.ClusterRecord.path(root, rec.name)}")
        return 0
    if c == "strays":
        found = cluster.strays(root, args.repo)
        print(json.dumps(found, indent=2))
        if args.stop and found:
            cluster.stop_strays(found, log=log)
            return 0
        return 1 if found else 0
    if c == "client":
        rec = cluster.ClusterRecord.load(root, args.name)
        node = cluster.node_by_id(rec, args.node)
        replies = cluster.client_session(node.client_port, args.commands)
        print(json.dumps({"node": node.node_id, "replies": replies}, indent=2))
        return 0
    if c in cluster.NODE_SIGNALS:
        cluster.signal_node(root, args.name, args.node, c, log=log)
        return 0
    if c == "logs":
        rec = cluster.ClusterRecord.load(root, args.name)
        node = cluster.node_by_id(rec, args.node)
        print("\n".join(cluster.tail_log(node, args.lines)))
        return 0
    if c == "scenario":
        if args.list or not args.scenario:
            print(scenarios.__doc__.split("\n\n")[2])
            return 0 if args.list else 2
        res = scenarios.repeat(root, args.name, binary, args.scenario,
                               times=args.repeat, size=args.size,
                               base_port=args.base_port, log=log)
        if args.json:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(res, indent=2) + "\n")
        print(json.dumps({k: v for k, v in res.items() if k != "steps"},
                         indent=2))
        return 0 if res["ok"] else 1
    raise cluster.ClusterError(f"unknown cluster command {c}")


def _reader_counts(values: list[str] | None) -> list[int]:
    """--readers 0,4 or --readers 0 4."""
    if not values:
        return [0]
    try:
        return [int(v) for item in values for v in item.split(",") if v]
    except ValueError as exc:
        raise suites.SuiteError(f"--readers: {exc}") from exc


def cmd_determinism(args, out: Path) -> int:
    """0: every compared run agrees; 1: a difference; 2: usage or launch
    error (raised as SuiteError)."""
    suite = suites.load(args.suites)
    if args.binary:
        if args.profiles or args.no_build:
            raise suites.SuiteError("--binary takes no --profiles/--no-build")
        if len(args.cases) != 1:
            raise suites.SuiteError("--binary compares one case")
        res = determinism.compare_binaries(
            out, suite, args.cases[0], args.seed,
            [b.resolve() for b in args.binary], _reader_counts(args.readers),
            log=log)
    else:
        if args.readers:
            raise suites.SuiteError("--readers needs --binary (with --profiles, "
                                    "name a readers case, e.g. sim-n5-readers)")
        if len(args.seed) != 1:
            raise suites.SuiteError("--profiles compares one seed")
        res = determinism.compare(
            args.repo, out, suite, args.cases, args.seed[0],
            args.profiles or ["debug", "release"], toolchain.select(args.cc),
            tls=args.tls, jobs=args.build_jobs, ignore=tuple(args.ignore),
            build_profiles=not args.no_build, log=log)
    text = json.dumps(res, indent=2)
    print(text)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(text + "\n")
    if not res["identical"]:
        first = (res.get("firstDifference")
                 or next((s["firstDifference"] for s in res.get("bySeed", {}).values()
                          if s["firstDifference"]), None))
        log(f"determinism: DIFFERENT; first differing field: {json.dumps(first)}")
    return 0 if res["identical"] else 1


def cmd_docs_check(args) -> int:
    reports = docs.check(args.repo)
    total = 0
    for r in reports:
        total += r.problems
        rel = r.path.relative_to(args.repo)
        print(f"{r.problems:4d}  {rel}")
        if args.verbose:
            for line, name in r.missing_idents:
                print(f"        {rel}:{line}: {name}")
            for line, hdr in r.missing_headers:
                print(f"        {rel}:{line}: #include \"{hdr}\"")
            for line, target in r.broken_links:
                print(f"        {rel}:{line}: broken link -> {target}")
            for line, what in r.bad_commands:
                print(f"        {rel}:{line}: command does not run: {what}")
    print(f"# {total} problems: names that exist nowhere in src/, broken links, "
          f"or documented commands that do not run",
          file=sys.stderr)
    return 0 if total == 0 else 1


def cmd_unit(args, out: Path) -> int:
    """Build the profile, then run the named kraft-test rows one by one,
    each to its own log under <out>/unit/, printing each row's output."""
    tc = toolchain.select(args.cc)
    res = build.build_profile(args.repo, out, profiles.get(args.profile), tc,
                              tls=args.tls, jobs=args.build_jobs, log=log)
    if not res.ok:
        for e in res.errors:
            log(f"  {e}")
        return 2
    exe = res.build_dir / "src" / "kraft-test"
    env = {**os.environ, **profiles.get(args.profile).env}
    logs = out / "unit" / time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    logs.mkdir(parents=True, exist_ok=True)
    failed = []
    for n in args.tests or [None]:
        argv = [str(exe)] + ([str(n)] if n is not None else [])
        r = subprocess.run(argv, cwd=exe.parent, env=env, capture_output=True,
                           text=True)
        name = f"row-{n}" if n is not None else "all"
        (logs / f"{name}.log").write_text(r.stdout + r.stderr)
        sys.stdout.write(r.stdout + r.stderr)
        if r.returncode != 0:
            failed.append(name)
    log(f"unit: {len(failed)} of {len(args.tests) or 1} failed; logs in {logs}")
    return 1 if failed else 0


def cmd_crash(args) -> int:
    since = time.time() - args.since_hours * 3600
    report = crashes.find_report(args.pid, args.process, since)
    if report is None:
        log(f"no crash report for {args.process}"
            + (f" pid {args.pid}" if args.pid else "")
            + f" in the last {args.since_hours:g}h")
        return 1
    sys.stdout.write(report.render())
    return 0


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    args.repo = args.repo.resolve()
    out = (args.out or args.repo / "build-validate").resolve()
    try:
        if args.command == "docs-check":
            return cmd_docs_check(args)
        if args.command == "crash":
            return cmd_crash(args)
        if args.command == "unit":
            return cmd_unit(args, out)
        if args.command == "determinism":
            return cmd_determinism(args, out)
        if args.command == "report":
            run_dir = out / "runs" / args.run
            if not (run_dir / "summary.json").exists():
                log(f"no run {args.run} under {out / 'runs'}")
                return 2
            sys.stdout.write(results.render_report(
                run_dir, tier=args.tier, only_not_passing=args.not_passing))
            return 0
        if args.command == "cluster":
            return cmd_cluster(args, out)
        if args.command == "build":
            return cmd_build(args, out)
        suite = suites.load(args.suites)
        if args.command == "list":
            return cmd_list(args, suite)
        return cmd_run(args, out, suite)
    except (toolchain.ToolchainError, suites.SuiteError, cluster.ClusterError,
            KeyError) as exc:
        log(f"ERROR: {exc}")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
