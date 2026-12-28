"""release.toml: what a release is cut from, what it strips, what may not leak."""

from __future__ import annotations

import re
import tomllib
from dataclasses import dataclass, field
from pathlib import Path


@dataclass(frozen=True)
class Config:
    source: str = "next"
    branch: str = "main"
    remote: str = "origin"
    message: str = "release {date}"
    strip: tuple[str, ...] = ()
    leak_patterns: tuple[re.Pattern[str], ...] = field(default=())
    # [history]: what a commit message may not carry, and how a history
    # scrub rewrites a line (inside comments and strings) and a message.
    message_patterns: tuple[re.Pattern[str], ...] = field(default=())
    line_rules: tuple[tuple[re.Pattern[str], str], ...] = field(default=())
    message_rules: tuple[tuple[re.Pattern[str], str], ...] = field(default=())
    # Paths that existed only in history and were internal (no longer in
    # the tree, so not in [strip]); neither checked nor rewritten.
    history_exempt: tuple[str, ...] = ()
    # Paths removed from every commit by a history scrub.
    history_remove: tuple[str, ...] = ()

    def stripped(self, path: str) -> bool:
        """True when `path` (a repository path) is left out of a release."""
        for s in self.strip:
            if s.endswith("/"):
                if path.startswith(s):
                    return True
            elif path == s:
                return True
        return False


def load(path: Path) -> Config:
    data = tomllib.loads(path.read_text())
    rel = data.get("release", {})
    strip = tuple(data.get("strip", {}).get("paths", ()))
    patterns = tuple(re.compile(p, re.MULTILINE)
                     for p in data.get("leaks", {}).get("patterns", ()))
    hist = data.get("history", {})

    def rules(key: str) -> tuple[tuple[re.Pattern[str], str], ...]:
        return tuple((re.compile(pat), repl) for pat, repl in hist.get(key, ()))
    return Config(
        source=rel.get("source", Config.source),
        branch=rel.get("branch", Config.branch),
        remote=rel.get("remote", Config.remote),
        message=rel.get("message", Config.message),
        strip=strip,
        leak_patterns=patterns,
        message_patterns=tuple(re.compile(p)
                               for p in hist.get("message_patterns", ())),
        line_rules=rules("line_rules"),
        message_rules=rules("message_rules"),
        history_exempt=tuple(hist.get("exempt", ())),
        history_remove=tuple(hist.get("remove", ())),
    )
