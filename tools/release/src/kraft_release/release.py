"""The release tree: list the source, strip, scan for leaks, write one commit.

Everything here is git plumbing over object ids.  A release is built in a
private index file, so the working tree, the real index and the current
branch are never touched.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

from kraft_release.config import Config

ZERO = "0" * 40


class ReleaseError(Exception):
    """A release that must not be written; the message says why."""


def git(repo: Path, *args: str, data: bytes | None = None,
        env: dict[str, str] | None = None, check: bool = True) -> bytes:
    proc = subprocess.run(["git", "-C", str(repo), *args], input=data,
                          capture_output=True,
                          env={**os.environ, **env} if env else None)
    if check and proc.returncode != 0:
        raise ReleaseError(f"git {' '.join(args)}: "
                           f"{proc.stderr.decode(errors='replace').strip()}")
    return proc.stdout


def rev(repo: Path, ref: str) -> str | None:
    out = git(repo, "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}",
              check=False).decode().strip()
    return out or None


@dataclass(frozen=True)
class Entry:
    mode: str
    kind: str
    oid: str
    path: str


def entries(repo: Path, commit: str) -> list[Entry]:
    out = git(repo, "ls-tree", "-r", "-z", "--full-tree", commit)
    result = []
    for rec in out.split(b"\0"):
        if not rec:
            continue
        meta, path = rec.split(b"\t", 1)
        mode, kind, oid = meta.decode().split()
        result.append(Entry(mode, kind, oid, path.decode()))
    return result


@dataclass(frozen=True)
class Plan:
    source: str
    commit: str
    kept: list[Entry]
    stripped: list[Entry]


def plan(repo: Path, cfg: Config, source: str) -> Plan:
    commit = rev(repo, source)
    if commit is None:
        raise ReleaseError(f"no commit named {source!r}")
    kept, stripped = [], []
    for e in entries(repo, commit):
        (stripped if cfg.stripped(e.path) else kept).append(e)
    return Plan(source, commit, kept, stripped)


@dataclass(frozen=True)
class Leak:
    path: str
    line: int
    text: str
    why: str

    def __str__(self) -> str:
        return f"{self.path}:{self.line}: {self.why}: {self.text.strip()[:160]}"


def leak_terms(cfg: Config, p: Plan) -> list[str]:
    """The literal names a released file may not contain: each stripped
    file's path and file name (a stripped directory adds none; its
    contents are matched by the configured patterns instead)."""
    terms: set[str] = set()
    for e in p.stripped:
        if e.path in cfg.strip:
            terms.add(e.path)
            terms.add(PurePosixPath(e.path).name)
    return sorted(terms)


def blobs(repo: Path, oids: list[str]) -> dict[str, bytes]:
    """Every object's bytes, read through one `git cat-file --batch`."""
    out = git(repo, "cat-file", "--batch",
              data="".join(f"{o}\n" for o in oids).encode())
    result, pos = {}, 0
    for oid in oids:
        nl = out.index(b"\n", pos)
        size = int(out[pos:nl].split()[2])
        start = nl + 1
        result[oid] = out[start:start + size]
        pos = start + size + 1
    return result


def scan(repo: Path, cfg: Config, p: Plan) -> list[Leak]:
    """Released text files that name a stripped file or match a leak
    pattern.  Binary files (holding a NUL) and symlinks are not read."""
    terms = leak_terms(cfg, p)
    files = [e for e in p.kept if e.kind == "blob" and e.mode != "120000"]
    data = blobs(repo, sorted({e.oid for e in files}))
    leaks = []
    for e in files:
        raw = data[e.oid]
        if b"\0" in raw:
            continue
        for n, line in enumerate(raw.decode(errors="replace").splitlines(), 1):
            for t in terms:
                if t in line:
                    leaks.append(Leak(e.path, n, line, f"names stripped {t}"))
            for pat in cfg.leak_patterns:
                if pat.search(line):
                    leaks.append(Leak(e.path, n, line,
                                      f"matches {pat.pattern}"))
    return leaks


def write_tree(repo: Path, kept: list[Entry]) -> str:
    """The tree object holding exactly `kept`, built in a private index."""
    with tempfile.TemporaryDirectory(prefix="kraft-release-") as tmp:
        env = {"GIT_INDEX_FILE": str(Path(tmp) / "index")}
        git(repo, "read-tree", "--empty", env=env)
        info = "".join(f"{e.mode} {e.oid}\t{e.path}\0" for e in kept)
        git(repo, "update-index", "-z", "--index-info", data=info.encode(),
            env=env)
        return git(repo, "write-tree", env=env).decode().strip()


def tree_of(repo: Path, commit: str) -> str:
    return git(repo, "rev-parse", f"{commit}^{{tree}}").decode().strip()


def checked_out_branch(repo: Path) -> str | None:
    out = git(repo, "symbolic-ref", "--quiet", "--short", "HEAD",
              check=False).decode().strip()
    return out or None


@dataclass(frozen=True)
class Cut:
    commit: str
    tree: str
    previous: str | None
    changed: bool


def cut(repo: Path, cfg: Config, p: Plan, branch: str, message: str) -> Cut:
    """Write the release commit to `branch`.  Refuses a tree with leaks and
    a branch that is checked out; a tree equal to the branch's own is
    reported unchanged and writes nothing."""
    leaks = scan(repo, cfg, p)
    if leaks:
        raise ReleaseError(f"{len(leaks)} leak(s); run `kraft-release plan`")
    if checked_out_branch(repo) == branch:
        raise ReleaseError(f"{branch!r} is checked out here; switch to the "
                           "source branch first")
    tree = write_tree(repo, p.kept)
    previous = rev(repo, f"refs/heads/{branch}")
    if previous and tree_of(repo, previous) == tree:
        return Cut(previous, tree, previous, changed=False)
    commit = git(repo, "commit-tree", tree, "-m", message).decode().strip()
    git(repo, "update-ref", "-m", "kraft-release", f"refs/heads/{branch}",
        commit, previous or ZERO)
    return Cut(commit, tree, previous, changed=True)
