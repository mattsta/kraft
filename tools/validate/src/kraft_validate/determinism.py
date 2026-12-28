"""Does one seed replay the same everywhere?

Runs one suite case at one seed under several build profiles, or under
several kraft-sim binaries given by path and several reader counts, and
compares the JSON reports each run wrote (kraft-sim's sim.json) field by
field.  A deterministic simulation gives identical reports in every run;
any difference is listed with each run's value, the per-node final
digests first.  kraft-sim's `trace` (a digest of every node's state at
evenly spaced steps) names the first step at which two runs diverge.
This is the check that the simulator drives kraft's clock, so a seed
replays, kept as a command so it can be rerun after any change that could
reintroduce host time into a simulated run.
"""

from __future__ import annotations

import dataclasses
import json
import subprocess
import time
from pathlib import Path
from typing import Any

from kraft_validate import build, profiles, runner, suites

# Fields that report the reader threads themselves; runs that differ only
# in reader count must agree on everything else.
READER_FIELDS = ("readers", "stats.readerIterations")

# The fields compared first: the per-node final state, then the trajectory.
FIRST = ("nodeDigest", "trace")


def _rank(field: str) -> int:
    for i, p in enumerate(FIRST):
        if field == p or field.startswith(p + "."):
            return i
    return len(FIRST)


def ordered(diffs: list[dict]) -> list[dict]:
    """Differences, the per-node digests first, then the trace, then the
    rest, each group in field order."""
    return sorted(diffs, key=lambda d: (_rank(d["field"]), d["field"]))


def first_divergence(diffs: list[dict]) -> dict | None:
    """The earliest trace point whose digest differs: where two replays
    stopped agreeing, as {"index", "step"} (step from the first run)."""
    points = []
    for d in diffs:
        parts = d["field"].split(".")
        if len(parts) == 3 and parts[0] == "trace" and parts[2] == "digest":
            points.append(int(parts[1]))
    if not points:
        return None
    return {"index": min(points)}


def _with_step(point: dict | None, by_run: dict[str, dict]) -> dict | None:
    """The trace point's step and virtual time, from the first run."""
    if point is None or not by_run:
        return point
    trace = next(iter(by_run.values())).get("trace", [])
    if point["index"] < len(trace):
        point = {**point, "step": trace[point["index"]].get("step"),
                 "us": trace[point["index"]].get("us")}
    return point


def first_difference(diffs: list[dict]) -> dict | None:
    """The first differing field, with two runs that disagree on it."""
    if not diffs:
        return None
    d = diffs[0]
    runs = list(d["values"].items())
    a_key, a_val = runs[0]
    b_key, b_val = next(((k, v) for k, v in runs[1:]
                         if json.dumps(v, sort_keys=True)
                         != json.dumps(a_val, sort_keys=True)), runs[1])
    return {"field": d["field"], a_key: a_val, b_key: b_val}


def flatten(value: Any, prefix: str = "") -> dict[str, Any]:
    """{dotted.path: leaf} for a JSON value; list items by index."""
    out: dict[str, Any] = {}
    if isinstance(value, dict):
        for k, v in value.items():
            out.update(flatten(v, f"{prefix}{k}."))
    elif isinstance(value, list):
        for i, v in enumerate(value):
            out.update(flatten(v, f"{prefix}{i}."))
    else:
        out[prefix.rstrip(".")] = value
    return out


def differences(reports: dict[str, dict]) -> list[dict]:
    """Every leaf whose value is not the same in all profiles' reports."""
    flat = {p: flatten(r) for p, r in reports.items()}
    keys = sorted(set().union(*(f.keys() for f in flat.values()))) if flat else []
    diffs = []
    for k in keys:
        values = {p: f.get(k, "<absent>") for p, f in flat.items()}
        if len({json.dumps(v, sort_keys=True) for v in values.values()}) > 1:
            diffs.append({"field": k, "values": values})
    return diffs


def _without(diffs: list[dict], ignore: tuple[str, ...]) -> list[dict]:
    return [d for d in diffs
            if not any(d["field"] == p or d["field"].startswith(p + ".")
                       for p in ignore)]


def compare(repo: Path, out: Path, suite: suites.SuiteFile,
            case_ids: list[str], seed: int, profile_names: list[str], tc, *,
            tls: bool = False, jobs: int = 4, ignore: tuple[str, ...] = (),
            build_profiles: bool = True, log=print) -> dict:
    """Run every case in `case_ids` at `seed` under every profile and
    compare the reports field by field, across all of those runs.  Several
    cases compare variants that must not change the outcome (kraft-sim at
    -R 0 and -R 4: reader threads must not perturb consensus).  `ignore`
    names fields expected to differ (dotted path prefixes).  Without
    `build_profiles`, each profile's existing build is used as it stands
    (a suite case inside a run, whose profiles the run built)."""
    specs = []
    for cid in case_ids:
        spec = next((s for s in suite.specs if s.id == cid), None)
        if spec is None:
            raise suites.SuiteError(f"no case {cid!r} in the suite")
        specs.append(spec)
    run_id = "determinism-" + time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    run_dir = out / "runs" / run_id
    statuses: dict[str, str] = {}
    reports: dict[str, dict] = {}
    build_dirs = {}
    for name in profile_names:
        if not build_profiles:
            build_dirs[name] = out / name
            if not (out / name / "CMakeCache.txt").exists():
                raise suites.SuiteError(
                    f"profile {name} is not built under {out} (--no-build "
                    "uses existing builds)")
            continue
        res = build.build_profile(repo, out, profiles.get(name), tc, tls=tls,
                                  jobs=jobs, log=log)
        if not res.ok:
            raise suites.SuiteError(f"profile {name} failed to build")
        build_dirs[name] = res.build_dir
    for spec in specs:
        for name in profile_names:
            key = f"{spec.id}/{name}"
            variant = dataclasses.replace(spec, id=f"{spec.id}-{name}",
                                          profile=name)
            case = suites.Case(variant, seed, suites.PORT_BASE)
            r = runner.run_case(case, run_id=run_id, run_dir=run_dir,
                                build_dir=build_dirs[name])
            statuses[key] = r.status
            for fname, body in (r.artifacts or {}).items():
                if isinstance(body, dict):
                    reports.setdefault(fname, {})[key] = body
            log(f"determinism: {spec.id}@{seed} on {name}: {r.status}")
    diffs = {fname: ordered(_without(differences(by_run), ignore))
             for fname, by_run in reports.items()}
    case_id = ",".join(case_ids)
    sim = diffs.get("sim.json", [])
    result = {
        "case": case_id, "seed": seed, "profiles": profile_names,
        "ignored": list(ignore),
        "statuses": statuses,
        "reports": sorted(reports),
        "identical": bool(reports) and not any(diffs.values())
        and len(set(statuses.values())) == 1,
        "firstDifference": first_difference(sim),
        "firstDivergence": _with_step(first_divergence(sim),
                                      reports.get("sim.json", {})),
        "differences": diffs,
        "run_dir": str(run_dir),
    }
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "determinism.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def _sim_argv(spec: suites.CaseSpec, binary: Path, seed: int, readers: int,
              work: Path) -> list[str]:
    """The case's kraft-sim command on `binary`, at `seed`, with `readers`
    reader threads (any -R the case names is replaced)."""
    cmd = list(spec.cmd)
    if not cmd or Path(cmd[0]).name != "kraft-sim":
        raise suites.SuiteError(f"case {spec.id!r} does not run kraft-sim")
    argv = [str(binary)]
    rest = iter(cmd[1:])
    for arg in rest:
        if arg in ("-R", "--readers"):
            next(rest, None)
            continue
        argv.append(arg.replace("{seed}", str(seed)).replace("{work}", str(work)))
    return argv + ["-R", str(readers)]


def compare_binaries(out: Path, suite: suites.SuiteFile, case_id: str,
                     seeds: list[int], binaries: list[Path], readers: list[int],
                     *, log=print) -> dict:
    """Run one kraft-sim case on every (binary, reader count) at every seed
    and compare the runs of each seed field by field.  For simulators built
    elsewhere (another project's flavours, compiled with its flags and its
    dependencies): the binaries are given by path and nothing is built.

    Raises SuiteError for a binary that cannot run or writes no report;
    otherwise "identical" says whether every seed's runs agree."""
    spec = next((s for s in suite.specs if s.id == case_id), None)
    if spec is None:
        raise suites.SuiteError(f"no case {case_id!r} in the suite")
    for b in binaries:
        if not b.is_file():
            raise suites.SuiteError(f"no kraft-sim at {b}")
    run_id = "determinism-" + time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    run_dir = out / "runs" / run_id
    ignore = READER_FIELDS if len(set(readers)) > 1 else ()
    runs, by_seed = [], {}
    for seed in seeds:
        reports: dict[str, dict] = {}
        for bi, binary in enumerate(binaries):
            for r in readers:
                key = f"binary{bi}/R{r}"
                work = run_dir / f"seed{seed}" / f"binary{bi}-R{r}"
                work.mkdir(parents=True, exist_ok=True)
                argv = _sim_argv(spec, binary, seed, r, work)
                with (work / "run.log").open("w") as f:
                    try:
                        rc = subprocess.run(argv, cwd=work, stdout=f,
                                            stderr=subprocess.STDOUT,
                                            timeout=spec.timeout).returncode
                    except (OSError, subprocess.TimeoutExpired) as exc:
                        raise suites.SuiteError(f"{binary}: {exc}") from exc
                report = work / "sim.json"
                if not report.is_file():
                    raise suites.SuiteError(
                        f"{binary} -R {r} at seed {seed} wrote no report "
                        f"(exit {rc}; log {work / 'run.log'})")
                body = json.loads(report.read_text())
                reports[key] = body
                trace = body.get("trace") or [{}]
                runs.append({"seed": seed, "run": key, "binary": str(binary),
                             "readers": r, "exit": rc,
                             "passed": body.get("passed"),
                             "failures": body.get("failures"),
                             "maxCommitIndex": body.get("stats", {}).get("maxCommitIndex"),
                             "finalDigest": trace[-1].get("digest"),
                             "report": str(report)})
                log(f"determinism: {case_id}@{seed} {key}: exit {rc}, "
                    f"passed={body.get('passed')}")
        diffs = ordered(_without(differences(reports), ignore))
        by_seed[str(seed)] = {
            "identical": not diffs,
            "firstDifference": first_difference(diffs),
            "firstDivergence": _with_step(first_divergence(diffs), reports),
            "differences": diffs,
        }
    result = {
        "case": case_id, "seeds": seeds,
        "binaries": [str(b) for b in binaries], "readers": readers,
        "ignored": list(ignore),
        "identical": all(s["identical"] for s in by_seed.values()),
        "bySeed": by_seed, "runs": runs, "run_dir": str(run_dir),
    }
    run_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "determinism.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
