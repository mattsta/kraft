"""Suite definitions: load, select by level, expand into runnable cases.

The suite file is TOML:

    levels = ["smoke", "quick", "standard", "extended", "stress"]

    [[case]]
    id      = "fuzz-n3"
    level   = "quick"        # runs at this level and every level above it
    profile = "debug"        # build profile it runs against
    tier    = "fuzz"         # unit | fuzz | sim | process
    seeds   = 4              # sweep this many seeds (0: takes no seed)
    timeout = 120            # seconds, hard limit (the process group is killed)
    cmd     = ["./kraft-fuzz", "-n", "3", "-s", "{seed}"]

Commands run from <build>/<profile>/src with no shell.  Placeholders:
{seed} the case's seed, {work} its scratch directory, {port} the first of
PORT_SPAN ports reserved for it.
"""

from __future__ import annotations

import re
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path

from kraft_validate import profiles

TIERS = ("unit", "fuzz", "sim", "process", "bench")
# Tiers that measure rather than validate: selected only when asked for by
# name (`--tier bench`), never as part of a level.
OPT_IN_TIERS = ("bench",)
PORT_BASE = 30000
PORT_SPAN = 200
PORT_SLOTS = 150


class SuiteError(ValueError):
    pass


@dataclass(frozen=True)
class CaseSpec:
    id: str
    level: str
    profile: str
    tier: str
    seeds: int
    timeout: int
    cmd: tuple[str, ...]
    # The id of an open defect this case is known to
    # expose: a failure is then reported as known_fail and does not fail
    # the run; a pass is reported as unexpected_pass so a fix is noticed.
    known_defect: str | None = None


@dataclass(frozen=True)
class Case:
    """One runnable instance of a CaseSpec (one seed)."""

    spec: CaseSpec
    seed: int | None
    port: int

    @property
    def id(self) -> str:
        return self.spec.id if self.seed is None else f"{self.spec.id}@{self.seed}"

    def argv(self, work: Path, out: Path | None = None) -> list[str]:
        # Only the named placeholders are substituted; any other brace in
        # an argument is passed through untouched.  {python} is the
        # interpreter running this tool, so a case can run one of the
        # tool's own workflows (e.g. `cluster scenario smoke`); {out} is the build
        # and results root, {profile} the case's build profile.
        values = {
            "{seed}": "" if self.seed is None else str(self.seed),
            "{work}": str(work),
            "{port}": str(self.port),
            "{python}": sys.executable,
            "{out}": str(out) if out is not None else "",
            "{profile}": self.spec.profile,
        }
        out = []
        for arg in self.spec.cmd:
            for key, value in values.items():
                arg = arg.replace(key, value)
            out.append(arg)
        return out


@dataclass(frozen=True)
class SuiteFile:
    levels: tuple[str, ...]
    specs: tuple[CaseSpec, ...]

    def rank(self, level: str) -> int:
        try:
            return self.levels.index(level)
        except ValueError:
            raise SuiteError(
                f"unknown level {level!r} (one of: {', '.join(self.levels)})"
            ) from None


def load(path: Path) -> SuiteFile:
    data = tomllib.loads(path.read_text())
    levels = tuple(data.get("levels", ()))
    if not levels:
        raise SuiteError(f"{path}: no levels declared")
    specs = []
    ids = set()
    for i, raw in enumerate(data.get("case", [])):
        where = f"{path}: case #{i + 1}"
        missing = {"id", "level", "profile", "tier", "cmd"} - raw.keys()
        if missing:
            raise SuiteError(f"{where}: missing {', '.join(sorted(missing))}")
        spec = CaseSpec(
            id=raw["id"],
            level=raw["level"],
            profile=raw["profile"],
            tier=raw["tier"],
            seeds=int(raw.get("seeds", 0)),
            timeout=int(raw.get("timeout", 300)),
            cmd=tuple(str(a) for a in raw["cmd"]),
            known_defect=raw.get("known_defect") or None,
        )
        if spec.id in ids:
            raise SuiteError(f"{where}: duplicate id {spec.id!r}")
        ids.add(spec.id)
        if spec.level not in levels:
            raise SuiteError(f"{where}: unknown level {spec.level!r}")
        if spec.profile not in profiles.PROFILES:
            raise SuiteError(f"{where}: unknown profile {spec.profile!r}")
        if spec.tier not in TIERS:
            raise SuiteError(f"{where}: unknown tier {spec.tier!r}")
        if spec.seeds < 0 or spec.timeout <= 0 or not spec.cmd:
            raise SuiteError(f"{where}: seeds >= 0, timeout > 0, cmd non-empty")
        if spec.seeds and not any("{seed}" in a for a in spec.cmd):
            raise SuiteError(f"{where}: seeds > 0 but cmd never uses {{seed}}")
        specs.append(spec)
    return SuiteFile(levels, tuple(specs))


def select(
    suite: SuiteFile,
    level: str,
    *,
    profile: str | None = None,
    only: str | None = None,
    tier: str | None = None,
) -> list[CaseSpec]:
    """Every spec at `level` or below, optionally filtered.  Specs of an
    opt-in tier (OPT_IN_TIERS) are selected only when `tier` names it."""
    top = suite.rank(level)
    pattern = re.compile(only) if only else None
    return [
        s
        for s in suite.specs
        if suite.rank(s.level) <= top
        and (profile is None or s.profile == profile)
        and (s.tier == tier if tier is not None
             else s.tier not in OPT_IN_TIERS)
        and (pattern is None or pattern.search(s.id))
    ]


def expand(specs: list[CaseSpec], seed_base: int,
           seeds_override: int | None = None) -> list[Case]:
    """One Case per seed (or one per spec when it takes no seed), each with
    a private port range.  `seeds_override` replaces the seed count of
    every seeded spec (a sweep); unseeded specs still run once."""
    cases = []
    slot = 0
    for spec in specs:
        count = spec.seeds
        if spec.seeds and seeds_override is not None:
            count = seeds_override
        seeds = [seed_base + i for i in range(count)] if count else [None]
        for seed in seeds:
            port = PORT_BASE + PORT_SPAN * (slot % PORT_SLOTS)
            slot += 1
            cases.append(Case(spec, seed, port))
    return cases
