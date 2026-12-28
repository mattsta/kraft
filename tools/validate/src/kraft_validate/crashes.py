"""Find and summarise the operating system's crash report for a dead process.

A node that aborts leaves little in its own log: stdout is buffered and
the abort discards the buffer, so the log ends before the failing step.
The operating system's crash report keeps what the log loses: the signal,
the abort message, and the crashing thread's stack.  This module finds the
report for a pid and reduces it to those three things.

macOS writes one ``<process>-<timestamp>.ips`` per crash under
~/Library/Logs/DiagnosticReports: a JSON header line followed by a JSON
body.  On other platforms no reports are collected (a core dump needs
configuration this tool does not own), and ``find_report`` returns None.
"""

from __future__ import annotations

import json
import platform
from dataclasses import dataclass, field
from pathlib import Path

REPORT_DIRS = (
    Path.home() / "Library/Logs/DiagnosticReports",
    Path("/Library/Logs/DiagnosticReports"),
)
MAX_FRAMES = 40


@dataclass
class CrashReport:
    path: Path
    pid: int
    process: str
    signal: str
    abort_messages: list[str] = field(default_factory=list)
    frames: list[str] = field(default_factory=list)

    def render(self) -> str:
        lines = [f"crash report {self.path}",
                 f"process {self.process} pid {self.pid}: {self.signal}"]
        lines += [f"  message: {m}" for m in self.abort_messages]
        lines.append("crashing thread:")
        lines += [f"  {i:2d} {f}" for i, f in enumerate(self.frames)]
        return "\n".join(lines) + "\n"


def parse_report(path: Path) -> CrashReport | None:
    """A CrashReport from one .ips file, or None if it is not one."""
    try:
        header_line, body_text = path.read_text(errors="replace").split("\n", 1)
        header = json.loads(header_line)
        body = json.loads(body_text)
    except (OSError, ValueError):
        return None
    images = [img.get("name") or img.get("path", "?")
              for img in body.get("usedImages", [])]
    frames: list[str] = []
    for thread in body.get("threads", []):
        if not thread.get("triggered"):
            continue
        for fr in thread.get("frames", [])[:MAX_FRAMES]:
            idx = fr.get("imageIndex", -1)
            image = images[idx] if 0 <= idx < len(images) else "?"
            symbol = fr.get("symbol") or f"+{fr.get('imageOffset', 0):#x}"
            loc = ""
            if "sourceFile" in fr:
                loc = f" ({fr['sourceFile']}:{fr.get('sourceLine', '?')})"
            frames.append(f"{image}: {symbol}{loc}")
    exc = body.get("exception", {})
    messages = [m for msgs in body.get("asi", {}).values() for m in msgs]
    return CrashReport(
        path=path,
        pid=int(body.get("pid", header.get("pid", -1))),
        process=body.get("procName", header.get("app_name", "?")),
        signal=exc.get("signal") or exc.get("type", "?"),
        abort_messages=messages,
        frames=frames,
    )


def find_report(pid: int | None, process: str, since: float) -> CrashReport | None:
    """The crash report for ``pid`` (a ``process`` started at ``since``,
    seconds since the epoch), or None.  Reports are matched by pid, so a
    recycled pid from before ``since`` is never mistaken for this one.
    With no pid, the most recent report for ``process``."""
    if platform.system() != "Darwin":
        return None
    for d in REPORT_DIRS:
        if not d.is_dir():
            continue
        for path in sorted(d.glob(f"{process}*.ips"),
                           key=lambda p: p.stat().st_mtime, reverse=True):
            if path.stat().st_mtime < since:
                break
            report = parse_report(path)
            if report and (pid is None or report.pid == pid):
                return report
    return None
