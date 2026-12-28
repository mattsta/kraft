"""The whole history, not only the tip: find and remove embedder ids.

`check` scans every commit reachable from any ref: each public file blob
(paths release.toml strips are internal and exempt) against the leak
patterns, and each commit message against the message patterns.

`scrub` rewrites every commit (git filter-repo's library API):
  1. BACKPORT.  A cleaned tip (a branch whose last commits removed the
     ids carefully, by hand) is diffed against its base; every changed
     block of lines becomes an exact (old -> new) replacement, applied to
     every historical version of the same path that still holds the old
     block.  Comments rarely change, so most of history receives the
     tip's own wording.
  2. FALLBACK.  What the backport cannot reach (a comment edited or
     deleted before the tip) is removed by the [history] line rules, and
     only on a line where the match sits inside a comment or a string:
     code is never rewritten.
  3. MESSAGES.  Commit messages pass the [history] message rules.
Nothing is pushed.  A bundle of every ref is written first.
"""

from __future__ import annotations

import difflib
import re
import subprocess
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath

from kraft_release import release
from kraft_release.config import Config

TEXT_SUFFIXES = {".c", ".h", ".md", ".py", ".toml", ".txt", ".yml", ".yaml",
                 ".cmake", ".sh", ".in", ""}


def is_text_path(path: str) -> bool:
    p = PurePosixPath(path)
    return p.suffix in TEXT_SUFFIXES or p.name == "CMakeLists.txt"


# ---------------------------------------------------------------------------
# Where a match may be rewritten: inside a comment or a string, never code.
# ---------------------------------------------------------------------------

def in_comment_or_string(line: str, start: int, in_block: bool) -> bool:
    """Is column `start` of `line` inside a comment or a string literal?
    `in_block` says a /* ... */ comment is open at the line's start."""
    i, n = 0, len(line)
    block, quote = in_block, None
    while i < n:
        if i == start:
            return block or quote is not None
        c = line[i]
        if block:
            if line.startswith("*/", i):
                block = False
                i += 2
                continue
        elif quote:
            if c == "\\":
                i += 2
                continue
            if c == quote:
                quote = None
        else:
            if line.startswith("//", i):
                return start > i
            if line.startswith("/*", i):
                block = True
                i += 2
                continue
            if c in "\"'":
                quote = c
        i += 1
    return block or quote is not None


def block_state_after(line: str, in_block: bool) -> bool:
    """Whether a /* ... */ comment is open after `line`."""
    i, n, block, quote = 0, len(line), in_block, None
    while i < n:
        if block:
            if line.startswith("*/", i):
                block = False
                i += 2
                continue
        elif quote:
            if line[i] == "\\":
                i += 2
                continue
            if line[i] == quote:
                quote = None
        else:
            if line.startswith("//", i):
                return False
            if line.startswith("/*", i):
                block = True
                i += 2
                continue
            if line[i] in "\"'":
                quote = line[i]
        i += 1
    return block


def code_only(text: str) -> str:
    """C source with every comment and every string or character literal's
    contents removed: what the compiler sees, give or take whitespace.  Two
    versions of a file whose code_only() agree differ in comments and
    literals only."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        elif text.startswith("//", i):
            end = text.find("\n", i)
            i = n if end < 0 else end
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(c + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    code = " ".join("".join(out).split())
    # Adjacent string literals are one literal to the compiler, so a
    # message rewrapped across more or fewer pieces is the same code.
    return re.sub(r'""(?:\s*"")+', '""', code)


@dataclass
class Rules:
    """Everything a rewrite applies, per path and per message."""
    blocks: dict[str, list[tuple[bytes, bytes]]] = field(default_factory=dict)
    line_rules: list[tuple[re.Pattern[str], str]] = field(default_factory=list)
    message_rules: list[tuple[re.Pattern[str], str]] = field(default_factory=list)
    leak_patterns: tuple[re.Pattern[str], ...] = ()
    exempt: Config | None = None

    def exempt_path(self, path: str) -> bool:
        return bool(self.exempt) and (self.exempt.stripped(path) or
                                      path in self.exempt.history_exempt)

    def rewrite_text(self, path: str, data: bytes) -> bytes:
        if self.exempt_path(path):
            return data
        if not is_text_path(path) or b"\0" in data:
            return data
        out = data
        for old, new in self.blocks.get(path, ()):
            if old in out:
                out = out.replace(old, new)
        if not self.line_rules:
            return out
        text = out.decode("utf-8", errors="surrogateescape")
        code_like = PurePosixPath(path).suffix in (".c", ".h")
        lines = text.split("\n")
        in_block = False
        for k, line in enumerate(lines):
            if any(p.search(line) for p in self.leak_patterns):
                new = line
                for pat, repl in self.line_rules:
                    def sub(m: re.Match[str]) -> str:
                        if code_like and not in_comment_or_string(
                                new, m.start(), in_block):
                            return m.group(0)
                        return m.expand(repl)
                    new = pat.sub(sub, new)
                lines[k] = new
            if code_like:
                in_block = block_state_after(lines[k], in_block)
        return "\n".join(lines).encode("utf-8", errors="surrogateescape")

    def rewrite_message(self, msg: bytes) -> bytes:
        text = msg.decode("utf-8", errors="surrogateescape")
        for pat, repl in self.message_rules:
            text = pat.sub(repl, text)
        return text.encode("utf-8", errors="surrogateescape")


def backport_blocks(repo: Path, ranges: list[tuple[str, str]],
                    leak_patterns: tuple[re.Pattern[str], ...] = ()
                    ) -> dict[str, list[tuple[bytes, bytes]]]:
    """Every block of lines the commits (base, tip] of each range changed,
    per path, as an exact (old, new) pair, each old block whole lines with
    its newline.  With `leak_patterns`, only a block whose old text holds a
    leak is kept, so a cleanup commit that also changed code or build
    files backports its cleanup and nothing else."""
    blocks: dict[str, list[tuple[bytes, bytes]]] = {}
    for base, tip in ranges:
        for path, pairs in _range_blocks(repo, base, tip).items():
            for old, new in pairs:
                text = old.decode("utf-8", errors="replace")
                if leak_patterns and not any(p.search(text) for p in leak_patterns):
                    continue
                blocks.setdefault(path, []).append((old, new))
    # Longest first, so a block is never pre-empted by a shorter one it
    # contains.
    return {p: sorted(set(v), key=lambda b: -len(b[0])) for p, v in blocks.items()}


def _range_blocks(repo: Path, base: str, tip: str) -> dict[str, list[tuple[bytes, bytes]]]:
    names = release.git(repo, "diff", "--name-only", base, tip).decode().split()
    blocks: dict[str, list[tuple[bytes, bytes]]] = {}
    for path in names:
        old = release.git(repo, "show", f"{base}:{path}", check=False)
        new = release.git(repo, "show", f"{tip}:{path}", check=False)
        if not old or not new:
            continue
        a = old.splitlines(keepends=True)
        b = new.splitlines(keepends=True)
        pairs = []
        for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(
                None, a, b, autojunk=False).get_opcodes():
            if tag in ("replace", "delete") and i2 > i1:
                pairs.append((b"".join(a[i1:i2]), b"".join(b[j1:j2])))
        blocks[path] = pairs
    return blocks


# ---------------------------------------------------------------------------
# check
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class Hit:
    where: str      # "path@blob" or "commit <sha>"
    line: str
    why: str

    def __str__(self) -> str:
        return f"{self.where}: {self.why}: {self.line.strip()[:160]}"


def check(repo: Path, cfg: Config, message_patterns: tuple[re.Pattern[str], ...],
          refs: list[str] | None = None) -> tuple[list[Hit], int, int]:
    """Leaks in every public blob and every message reachable from `refs`
    (default: all).  Returns (hits, blobs scanned, commits scanned)."""
    which = refs or ["--all"]
    objs = release.git(repo, "rev-list", "--objects", *which).decode().splitlines()
    pairs = {}
    for row in objs:
        oid, _, path = row.partition(" ")
        if (path and not cfg.stripped(path) and path not in cfg.history_exempt
                and is_text_path(path)):
            pairs.setdefault(oid, path)
    kinds = release.git(repo, "cat-file", "--batch-check=%(objectname) %(objecttype)",
                        data="".join(f"{o}\n" for o in pairs).encode()).decode()
    blob_ids = [ln.split()[0] for ln in kinds.splitlines() if ln.endswith(" blob")]
    data = release.blobs(repo, blob_ids)
    hits = []
    for oid in blob_ids:
        raw = data[oid]
        if b"\0" in raw:
            continue
        for line in raw.decode(errors="replace").splitlines():
            for pat in cfg.leak_patterns:
                if pat.search(line):
                    hits.append(Hit(f"{pairs[oid]}@{oid[:10]}", line,
                                    f"matches {pat.pattern}"))
                    break
    log = release.git(repo, "log", *which, "--format=%H%x00%B%x01").decode(
        errors="replace")
    commits = 0
    for rec in log.split("\x01"):
        if "\x00" not in rec:
            continue
        sha, _, body = rec.partition("\x00")
        commits += 1
        for line in body.splitlines():
            for pat in message_patterns:
                if pat.search(line):
                    hits.append(Hit(f"commit {sha.strip()[:10]}", line,
                                    f"message matches {pat.pattern}"))
                    break
    return hits, len(blob_ids), commits


# ---------------------------------------------------------------------------
# scrub
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class Preview:
    rewritten: int                  # historical blobs the rules would change
    code_changed: list[str]         # "path@blob" whose C code would change


def preview(repo: Path, rules: Rules) -> Preview:
    """Every historical blob the rewrite would change, without rewriting:
    and for C sources, proof that only comments and literals change."""
    objs = release.git(repo, "rev-list", "--objects", "--all").decode().splitlines()
    pairs = {}
    for row in objs:
        oid, _, path = row.partition(" ")
        if path and is_text_path(path) and not rules.exempt_path(path):
            pairs.setdefault(oid, path)
    kinds = release.git(repo, "cat-file", "--batch-check=%(objectname) %(objecttype)",
                        data="".join(f"{o}\n" for o in pairs).encode()).decode()
    ids = [ln.split()[0] for ln in kinds.splitlines() if ln.endswith(" blob")]
    data = release.blobs(repo, ids)
    rewritten, code_changed = 0, []
    for oid in ids:
        path = pairs[oid]
        new = rules.rewrite_text(path, data[oid])
        if new == data[oid]:
            continue
        rewritten += 1
        if PurePosixPath(path).suffix in (".c", ".h"):
            before = data[oid].decode("utf-8", errors="replace")
            after = new.decode("utf-8", errors="replace")
            cb, ca = code_only(before), code_only(after)
            if cb != ca:
                k = next((i for i, (x, y) in enumerate(zip(cb, ca)) if x != y),
                         min(len(cb), len(ca)))
                code_changed.append(f"{path}@{oid[:10]}: was ...{cb[max(0, k-60):k+40]}... "
                                    f"now ...{ca[max(0, k-60):k+40]}...")
    return Preview(rewritten, code_changed)


def bundle(repo: Path, dest: Path) -> None:
    """Every ref, so the rewrite can be undone (git clone the bundle)."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    release.git(repo, "bundle", "create", str(dest), "--all")


def export_messages(repo: Path, remove: tuple[str, ...]) -> list[dict]:
    """Every commit reachable from any ref, oldest first, with its message
    and the files it changed, and whether it touches only `remove` paths
    (a scrub that removes them prunes it).  The input to a message map."""
    out = release.git(repo, "log", "--all", "--reverse", "--format=%x01%H%x00%B%x00",
                      "--name-only").decode(errors="replace")
    commits = []
    for rec in out.split("\x01")[1:]:
        sha, _, rest = rec.partition("\x00")
        body, _, files = rest.partition("\x00")
        paths = [f for f in files.split("\n") if f.strip()]
        commits.append({
            "commit": sha.strip(),
            "message": body.rstrip("\n") + "\n",
            "files": paths,
            "pruned": bool(paths) and all(p in remove for p in paths),
        })
    return commits


def scrub(repo: Path, rules: Rules, remove: tuple[str, ...] = (),
          messages: dict[str, str] | None = None) -> None:
    """Rewrite every ref's history in place through filter-repo.  `remove`
    paths leave every commit (a commit left empty is pruned); `messages`
    maps an original commit id to its new message, and a commit not in it
    passes through the message rules.  The caller has bundled the refs and
    holds every other writer off."""
    import git_filter_repo as fr
    removed = {p.encode() for p in remove}
    new_messages = {k.encode(): v.encode() for k, v in (messages or {}).items()}

    def filename(name):
        return None if name in removed else name

    def commit_cb(commit, metadata):
        if commit.original_id in new_messages:
            commit.message = new_messages[commit.original_id]

    def file_info(filename, mode, blob_id, value):
        if mode == b"160000":                     # submodule: no blob
            return (filename, mode, blob_id)
        path = filename.decode("utf-8", errors="surrogateescape")
        data = value.get_contents_by_identifier(blob_id)
        new = rules.rewrite_text(path, data)
        if new == data:
            return (filename, mode, blob_id)
        return (filename, mode, value.insert_file_with_contents(new))

    def message(msg):
        return rules.rewrite_message(msg)

    # A repository filter-repo rewrote before carries a marker that makes
    # it ask, interactively, whether to run again; --force does not cover
    # that question.  The caller bundled every ref first, so the answer is
    # yes: the marker goes.
    (repo / ".git" / "filter-repo" / "already_ran").unlink(missing_ok=True)
    args = fr.FilteringOptions.parse_args(["--force", "--quiet"])
    old = Path.cwd()
    try:
        import os
        os.chdir(repo)
        fr.RepoFilter(args, filename_callback=filename, file_info_callback=file_info,
                      message_callback=message, commit_callback=commit_cb).run()
    finally:
        os.chdir(old)


SHORT_SHA = re.compile(r"\b[0-9a-f]{7,40}\b")


def remap_text(text: str, mapping: dict[str, str]) -> tuple[str, int]:
    """Every commit id in `text` (7 to 40 hex digits) that is a prefix of
    exactly one rewritten commit becomes the new commit's id at the same
    length.  Returns the text and how many ids moved."""
    olds = sorted(mapping)
    moved = 0

    def sub(m: re.Match[str]) -> str:
        nonlocal moved
        token = m.group(0)
        hits = [o for o in olds if o.startswith(token)]
        if len(hits) != 1:
            return token
        moved += 1
        return mapping[hits[0]][:len(token)]
    return SHORT_SHA.sub(sub, text), moved


def commit_map(repo: Path) -> dict[str, str]:
    """old sha -> new sha, from filter-repo's record of the last rewrite."""
    path = repo / ".git" / "filter-repo" / "commit-map"
    out = {}
    if path.is_file():
        for line in path.read_text().splitlines()[1:]:
            old, _, new = line.partition(" ")
            if old and new and old != new:
                out[old] = new
    return out
