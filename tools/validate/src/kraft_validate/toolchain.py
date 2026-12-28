"""Compiler and linker discovery.

kraft compiles at gnu23 and includes datakit, which needs <stdckdint.h>.
A compiler qualifies only if it compiles a probe that uses both; the
version string is not trusted (Apple clang 16 accepts -std=c2x but has no
<stdckdint.h>).

On macOS with a non-Apple clang, objects that newer LLVM emits under the
sanitizers can be unreadable to the system linker ("invalid r_symbolnum"),
so such a compiler is paired with an LLVM ld64.lld when one is installed.
"""

from __future__ import annotations

import glob
import os
import platform
import re
import shutil
import subprocess
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

PROBE_SOURCE = (
    "#include <stdckdint.h>\n"
    "int main(void) { int r; return ckd_add(&r, 1, 2); }\n"
)

# Tried in order when $CC is not set.
CANDIDATES = (
    "clang-22", "clang-21", "clang-20", "clang-19", "clang-18",
    "/opt/homebrew/opt/llvm/bin/clang", "/usr/local/opt/llvm/bin/clang",
    "gcc-15", "gcc-14", "clang", "gcc", "cc",
)


class ToolchainError(RuntimeError):
    pass


@dataclass(frozen=True)
class Toolchain:
    cc: str
    version: str
    ldflags: tuple[str, ...] = field(default=())

    def describe(self) -> str:
        link = " ".join(self.ldflags) or "default linker"
        return f"{self.cc} ({self.version}; {link})"


def resolve(cmd: str) -> str | None:
    if os.path.sep in cmd:
        return cmd if os.access(cmd, os.X_OK) else None
    return shutil.which(cmd)


def compiler_version(cc: str) -> str:
    out = subprocess.run([cc, "--version"], capture_output=True, text=True)
    return out.stdout.splitlines()[0].strip() if out.stdout else "unknown"


def compiles_c23(cc: str) -> bool:
    with tempfile.TemporaryDirectory(prefix="kraft-cc-probe-") as tmp:
        src = Path(tmp, "probe.c")
        src.write_text(PROBE_SOURCE)
        result = subprocess.run(
            [cc, "-std=gnu23", "-c", str(src), "-o", str(Path(tmp, "probe.o"))],
            capture_output=True,
        )
        return result.returncode == 0


def _lld_version(path: str) -> tuple[int, ...]:
    m = re.search(r"lld@?(\d+)", path)
    return (int(m.group(1)),) if m else (0,)


def find_ld64_lld(cc: str) -> str | None:
    """An ld64.lld from the compiler's own toolchain, else the newest
    Homebrew lld keg."""
    beside = Path(cc).resolve().parent / "ld64.lld"
    if beside.exists():
        return str(beside)
    found = []
    for prefix in ("/opt/homebrew/opt", "/usr/local/opt"):
        found += glob.glob(f"{prefix}/lld*/bin/ld64.lld")
    found = [p for p in found if os.access(p, os.X_OK)]
    if not found:
        return None
    return max(found, key=_lld_version)


def linker_flags(cc: str, version: str) -> tuple[str, ...]:
    if platform.system() != "Darwin":
        return ()
    if "Apple clang" in version or "clang" not in version:
        return ()
    lld = find_ld64_lld(cc)
    if not lld:
        return ()
    return ("-fuse-ld=lld", f"--ld-path={lld}")


def select(cc_override: str | None = None) -> Toolchain:
    """The toolchain to build with: $CC (or the override) if it qualifies,
    else the first qualifying candidate."""
    requested = cc_override or os.environ.get("CC")
    if requested:
        path = resolve(requested)
        if not path or not compiles_c23(path):
            raise ToolchainError(
                f"CC={requested} cannot compile C23 (-std=gnu23 with <stdckdint.h>)"
            )
        candidates = [path]
    else:
        candidates = [p for p in (resolve(c) for c in CANDIDATES) if p]
        candidates = [c for c in candidates if compiles_c23(c)]
        if not candidates:
            raise ToolchainError(
                "no C23-capable compiler found; install clang >= 18 or "
                "gcc >= 14, or set CC"
            )
    cc = candidates[0]
    version = compiler_version(cc)
    return Toolchain(cc=cc, version=version, ldflags=linker_flags(cc, version))
