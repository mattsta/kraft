"""Run cases in parallel with hard timeouts and collect structured results."""

from __future__ import annotations

import json
import os
import shlex
import signal
import subprocess
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from kraft_validate import profiles
from kraft_validate.suites import Case

# A tool's own JSON report larger than this is referenced, not embedded.
MAX_ARTIFACT_BYTES = 256 * 1024

STATUS_PASS = "pass"
STATUS_FAIL = "fail"          # exited non-zero
STATUS_CRASH = "crash"        # killed by a signal (abort, segfault, sanitizer)
STATUS_TIMEOUT = "timeout"    # exceeded its limit; process group killed
STATUS_MISSING = "missing"    # executable not found
STATUS_BUILD_FAILED = "build_failed"
STATUS_KNOWN_FAIL = "known_fail"        # failed, and tagged with a known defect
STATUS_UNEXPECTED_PASS = "unexpected_pass"  # tagged known defect, but passed

# Statuses that do not make a run fail.  unexpected_pass is reported, not
# failed: a seed-dependent defect passes on some seeds, and a real fix
# shows as every seed of the case reading unexpected_pass.
OK_STATUSES = frozenset({STATUS_PASS, STATUS_KNOWN_FAIL, STATUS_UNEXPECTED_PASS})


@dataclass
class CaseResult:
    run: str
    id: str
    case: str
    level: str
    tier: str
    profile: str
    seed: int | None
    status: str
    exit: int | None
    duration_s: float
    log: str
    replay: str
    artifacts: dict[str, Any] = field(default_factory=dict)
    known_defect: str | None = None

    def to_json(self) -> str:
        return json.dumps(asdict(self), sort_keys=False)


def replay_command(cwd: Path, env: dict[str, str], argv: list[str]) -> str:
    env_part = " ".join(f"{k}={shlex.quote(v)}" for k, v in env.items())
    cmd = shlex.join(argv)
    return f"cd {shlex.quote(str(cwd))} && {env_part + ' ' if env_part else ''}{cmd}"


def collect_artifacts(work: Path) -> dict[str, Any]:
    """Embed the JSON reports a tool wrote into its work directory."""
    found: dict[str, Any] = {}
    for path in sorted(work.glob("*.json")):
        if path.stat().st_size > MAX_ARTIFACT_BYTES:
            found[path.name] = {"path": str(path), "embedded": False}
            continue
        try:
            found[path.name] = json.loads(path.read_text())
        except (OSError, json.JSONDecodeError) as exc:
            found[path.name] = {"path": str(path), "error": str(exc)}
    return found


def run_case(
    case: Case,
    *,
    run_id: str,
    run_dir: Path,
    build_dir: Path,
) -> CaseResult:
    profile = profiles.get(case.spec.profile)
    work = run_dir / "work" / case.id
    work.mkdir(parents=True, exist_ok=True)
    log_path = run_dir / "logs" / f"{case.id}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    cwd = build_dir / "src"
    argv = case.argv(work, out=build_dir.parent)
    env = {**os.environ, **profile.env}

    start = time.monotonic()
    status, code = STATUS_PASS, None
    with log_path.open("w") as log:
        try:
            proc = subprocess.Popen(
                argv, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT,
                start_new_session=True,  # own process group: kill spawned nodes too
            )
        except FileNotFoundError:
            status = STATUS_MISSING
        else:
            try:
                code = proc.wait(timeout=case.spec.timeout)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    pass  # the group emptied itself just as the limit hit
                code = proc.wait()
                status = STATUS_TIMEOUT
            else:
                if code < 0:
                    status = STATUS_CRASH
                elif code != 0:
                    status = STATUS_FAIL
            # Anything the case left running in its group goes with it.  An
            # empty group answers ESRCH, or EPERM on macOS while its last
            # members are exiting; either way nothing is left to kill.
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass

    known = case.spec.known_defect
    if known:
        status = STATUS_UNEXPECTED_PASS if status == STATUS_PASS else (
            STATUS_KNOWN_FAIL if status in (STATUS_FAIL, STATUS_CRASH) else status)

    return CaseResult(
        run=run_id,
        id=case.id,
        case=case.spec.id,
        level=case.spec.level,
        tier=case.spec.tier,
        profile=case.spec.profile,
        seed=case.seed,
        status=status,
        exit=code,
        duration_s=round(time.monotonic() - start, 3),
        log=str(log_path),
        replay=replay_command(cwd, profile.env, argv),
        artifacts=collect_artifacts(work),
        known_defect=known,
    )


def build_failed_result(case: Case, run_id: str, build_dir: Path) -> CaseResult:
    return CaseResult(
        run=run_id, id=case.id, case=case.spec.id, level=case.spec.level,
        tier=case.spec.tier, profile=case.spec.profile, seed=case.seed,
        status=STATUS_BUILD_FAILED, exit=None, duration_s=0.0,
        log=str(build_dir), replay="",
    )


def run_all(
    cases: list[Case],
    *,
    run_id: str,
    run_dir: Path,
    build_dirs: dict[str, Path],
    failed_profiles: set[str],
    jobs: int,
    on_result=None,
) -> list[CaseResult]:
    (run_dir / "logs").mkdir(parents=True, exist_ok=True)
    (run_dir / "work").mkdir(parents=True, exist_ok=True)
    results: list[CaseResult] = []
    lock = threading.Lock()

    def one(case: Case) -> CaseResult:
        if case.spec.profile in failed_profiles:
            r = build_failed_result(case, run_id, build_dirs[case.spec.profile])
        else:
            r = run_case(case, run_id=run_id, run_dir=run_dir,
                         build_dir=build_dirs[case.spec.profile])
        with lock:
            results.append(r)
            if on_result:
                on_result(r)
        return r

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        list(pool.map(one, cases))
    order = {c.id: i for i, c in enumerate(cases)}
    results.sort(key=lambda r: order[r.id])
    return results
