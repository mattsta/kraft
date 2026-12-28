"""Write a run's results: results.jsonl, summary.json, summary.txt."""

from __future__ import annotations

import json
import os
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

from kraft_validate.runner import OK_STATUSES, STATUS_PASS, CaseResult


@dataclass
class RunInfo:
    run_id: str
    level: str
    seed_base: int
    tls: bool
    jobs: int
    commit: str
    toolchain: str
    filters: dict[str, str | None]


def summarize(info: RunInfo, results: list[CaseResult]) -> dict:
    by_status = Counter(r.status for r in results)
    by_tier: dict[str, dict[str, int]] = {}
    for r in results:
        by_tier.setdefault(r.tier, Counter())[r.status] += 1
    not_passing = [
        {"id": r.id, "status": r.status, "exit": r.exit, "log": r.log,
         "replay": r.replay, "known_defect": r.known_defect}
        for r in results
        if r.status != STATUS_PASS
    ]
    failing = [x for x in not_passing if x["status"] not in OK_STATUSES]
    return {
        "run": info.run_id,
        "level": info.level,
        "seed_base": info.seed_base,
        "tls": info.tls,
        "jobs": info.jobs,
        "commit": info.commit,
        "toolchain": info.toolchain,
        "filters": info.filters,
        "cases": len(results),
        "passed": by_status.get(STATUS_PASS, 0),
        "by_status": dict(by_status),
        "by_tier": {t: dict(c) for t, c in sorted(by_tier.items())},
        "not_passing": not_passing,
        "failing": len(failing),
        "ok": len(failing) == 0,
    }


def render_text(summary: dict) -> str:
    lines = [
        f"kraft validation run {summary['run']}",
        f"level={summary['level']} seed_base={summary['seed_base']} "
        f"tls={'on' if summary['tls'] else 'off'} jobs={summary['jobs']}",
        f"commit={summary['commit']}",
        f"toolchain={summary['toolchain']}",
        "",
        f"cases: {summary['cases']}  pass: {summary['passed']}  "
        f"not-pass: {summary['cases'] - summary['passed']}  "
        f"failing: {summary['failing']} "
        f"(known_fail and unexpected_pass are reported, not failing)",
        "",
        "by tier:",
    ]
    for tier, counts in summary["by_tier"].items():
        parts = "  ".join(f"{s}={n}" for s, n in sorted(counts.items()))
        lines.append(f"  {tier:<8} {parts}")
    if summary["not_passing"]:
        lines += ["", "not passing:"]
        for item in summary["not_passing"]:
            tag = f"  [{item['known_defect']}]" if item.get("known_defect") else ""
            lines.append(f"  {item['status']:<15} {item['id']}  (exit {item['exit']}){tag}")
            lines.append(f"      log:    {item['log']}")
            if item["replay"]:
                lines.append(f"      replay: {item['replay']}")
    return "\n".join(lines) + "\n"


def evidence(artifacts: dict) -> list[str]:
    """What a case's own reports say, in a line or two each: the evidence
    behind its status, read from the JSON the case wrote (embedded in
    results.jsonl by the runner)."""
    out: list[str] = []
    stats = artifacts.get("lin.json.stats.json")
    if isinstance(stats, dict) and "invocations" in stats:
        failures = {k: v for k, v in (stats.get("failures") or {}).items() if v}
        out.append(
            f"completed {stats['completions']}/{stats['invocations']}, "
            f"writes {stats.get('completedWrites', '?')}, reads observing a "
            f"write {stats.get('readsObservingWrites', '?')}"
            + (", VACUOUS" if stats.get("vacuous") else "")
            + (f", incomplete by cause {failures}" if failures else ""))
    sim = artifacts.get("sim.json")
    if isinstance(sim, dict) and sim.get("tool") == "kraft-sim":
        st = sim.get("stats") or {}
        counters = {k: v for k, v in (st.get("kraftCounters") or {}).items() if v}
        out.append(
            f"sim seed {sim.get('seed')} n={sim.get('nodes')}: failures "
            f"{sim.get('failures')}, submits {st.get('submitsAccepted')}/"
            f"{st.get('submitsTried')}, acked {st.get('acked')}, crashes "
            f"{st.get('crashes')}, partitions {st.get('partitions')}, "
            f"membership changes tried {st.get('membershipTried')}, "
            f"max commit {st.get('maxCommitIndex')}"
            + (f", kraft counters {counters}" if counters else ""))
    scen = artifacts.get("scenario.json")
    if isinstance(scen, dict) and "checks" in scen:
        failed = [k for k, ok in scen["checks"].items() if not ok]
        out.append(f"scenario {scen.get('scenario')} ({scen.get('size')} nodes): "
                   + (f"failed {failed}" if failed
                      else f"{len(scen['checks'])} checks hold")
                   + (f", killed {scen['killed']}" if scen.get("killed") else ""))
        for node, why in (scen.get("dead_nodes") or {}).items():
            why = why or {}
            out.append(f"  node {node} died unplanned: "
                       f"{why.get('exit') or why.get('signal') or 'cause unknown'}")
    return out


def load(run_dir: Path) -> tuple[dict, list[dict]]:
    summary = json.loads((run_dir / "summary.json").read_text())
    rows = [json.loads(line) for line in
            (run_dir / "results.jsonl").read_text().splitlines() if line]
    return summary, rows


def render_report(run_dir: Path, *, tier: str | None = None,
                  only_not_passing: bool = False) -> str:
    """A run's summary followed by every case's status and evidence."""
    summary, rows = load(run_dir)
    lines = [render_text(summary).rstrip("\n"), "", "cases:"]
    for r in rows:
        if tier and r["tier"] != tier:
            continue
        if only_not_passing and r["status"] == STATUS_PASS:
            continue
        tag = f" [{r['known_defect']}]" if r.get("known_defect") else ""
        lines.append(f"  {r['status']:<15} {r['tier']:<8} {r['profile']:<8} "
                     f"{r['id']}  {r['duration_s']:.0f}s{tag}")
        lines += [f"      {e}" for e in evidence(r.get("artifacts") or {})]
    return "\n".join(lines) + "\n"


def write(run_dir: Path, info: RunInfo, results: list[CaseResult]) -> dict:
    run_dir.mkdir(parents=True, exist_ok=True)
    with (run_dir / "results.jsonl").open("w") as fh:
        for r in results:
            fh.write(r.to_json() + "\n")
    summary = summarize(info, results)
    (run_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    (run_dir / "summary.txt").write_text(render_text(summary))

    latest = run_dir.parent / "latest"
    tmp = run_dir.parent / f".latest-{os.getpid()}"
    tmp.unlink(missing_ok=True)
    tmp.symlink_to(run_dir.name)
    tmp.replace(latest)
    return summary
