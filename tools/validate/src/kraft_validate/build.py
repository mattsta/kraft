"""Configure and build one profile into its own tree."""

from __future__ import annotations

import re
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

from kraft_validate.profiles import Profile
from kraft_validate.toolchain import Toolchain

# EVERY KRAFT-OWNED TARGET, built by name in every profile.  Not just the
# executables a suite runs: a target nothing builds rots unnoticed (the old
# libuv kraft-demo stopped compiling for that reason and was removed).
# Built by name rather than `all` because `all` also builds the
# dependencies' own examples, which are theirs to keep compiling.
TARGETS = (
    # libraries consumers link
    "kraft-static",
    "kraft-library",
    "kraft-demo-impl-static",  # the reference codecs embedders link
    # executables the suites run
    "kraft-test",
    "kraft-fuzz",
    "kraft-fuzz-multi",
    "kraft-fuzz-combo",
    "kraft-fuzz-chaos",
    "kraft-fuzz-crdt",
    "kraft-bench",
    "kraft-sim",
    "kraft-linearizability",
    "kraft-loopy",
    # loopy-demo's own test programs
    "loopy-echo-test",
    "loopy-handshake-test",
)

ERROR_LINE = re.compile(r"\berror\b|^ld: ", re.IGNORECASE)


@dataclass
class BuildResult:
    profile: str
    build_dir: Path
    ok: bool
    failed_targets: list[str] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)


def configure_args(
    repo: Path, build_dir: Path, profile: Profile, tc: Toolchain, tls: bool
) -> list[str]:
    cflags = " ".join(profile.cflags)
    ldflags = " ".join((*profile.cflags, *tc.ldflags))
    return [
        "cmake",
        "-S", str(repo),
        "-B", str(build_dir),
        f"-DCMAKE_C_COMPILER={tc.cc}",
        f"-DCMAKE_BUILD_TYPE={profile.build_type}",
        "-DKRAFT_BUILD_TESTS=ON",
        "-DKRAFT_BUILD_DEMOS=ON",
        f"-DUSE_TLS={'ON' if tls else 'OFF'}",
        f"-DCMAKE_C_FLAGS={cflags}",
        f"-DCMAKE_EXE_LINKER_FLAGS={ldflags}",
        # Libraries link through their own variables: the toolchain's
        # linker choice must reach them too, or a shared kraft library
        # links with the system linker while executables do not.
        f"-DCMAKE_SHARED_LINKER_FLAGS={ldflags}",
        f"-DCMAKE_MODULE_LINKER_FLAGS={ldflags}",
    ]


def _errors(log: Path, limit: int = 12) -> list[str]:
    seen: list[str] = []
    for line in log.read_text(errors="replace").splitlines():
        if ERROR_LINE.search(line) and line not in seen:
            seen.append(line.strip())
            if len(seen) >= limit:
                break
    return seen


def stale_compiler(build_dir: Path, cc: str) -> str | None:
    """The compiler a build tree's CMake cache was configured with, when
    it is not `cc` (CMake refuses to switch compilers in an existing cache,
    and a removed compiler, e.g. after a package upgrade, fails every
    configure there).  None when the cache is absent or matches."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(errors="replace").splitlines():
        if line.startswith("CMAKE_C_COMPILER:"):
            cached = line.split("=", 1)[1].strip()
            if not cached:
                return None

            def real(p: str) -> Path | None:
                found = shutil.which(p) or p
                return Path(found).resolve() if Path(found).exists() else None
            was, now = real(cached), real(cc)
            return cached if was is None or was != now else None
    return None


def drop_cache(build_dir: Path) -> None:
    """Remove CMake's cache and its per-compiler state, keeping the built
    objects' directory tree (the next build rebuilds what changed)."""
    (build_dir / "CMakeCache.txt").unlink(missing_ok=True)
    shutil.rmtree(build_dir / "CMakeFiles", ignore_errors=True)


def build_profile(
    repo: Path,
    out: Path,
    profile: Profile,
    tc: Toolchain,
    *,
    tls: bool = False,
    jobs: int = 8,
    targets: tuple[str, ...] = TARGETS,
    log=print,
) -> BuildResult:
    build_dir = out / profile.name
    build_dir.mkdir(parents=True, exist_ok=True)
    result = BuildResult(profile.name, build_dir, ok=True)

    stale = stale_compiler(build_dir, tc.cc)
    if stale:
        log(f"{profile.name}: cache was configured with {stale}, now {tc.cc}; "
            "configuring fresh")
        drop_cache(build_dir)
    log(f"configure {profile.name} ({profile.build_type}, {tc.describe()}, "
        f"TLS={'ON' if tls else 'OFF'}) -> {build_dir}")
    cfg_log = build_dir / "configure.log"
    with cfg_log.open("w") as fh:
        rc = subprocess.run(
            configure_args(repo, build_dir, profile, tc, tls),
            stdout=fh, stderr=subprocess.STDOUT,
        ).returncode
    if rc != 0:
        result.ok = False
        result.errors = _errors(cfg_log) or [f"configure failed, see {cfg_log}"]
        log(f"configure FAILED for {profile.name}: see {cfg_log}")
        return result

    for target in targets:
        tlog = build_dir / f"build-{target}.log"
        with tlog.open("w") as fh:
            rc = subprocess.run(
                ["cmake", "--build", str(build_dir), "--target", target,
                 "-j", str(jobs)],
                stdout=fh, stderr=subprocess.STDOUT,
            ).returncode
        if rc != 0:
            result.ok = False
            result.failed_targets.append(target)
            result.errors += [f"{target}: {e}" for e in _errors(tlog, 4)]
            log(f"build FAILED: {profile.name}/{target} (see {tlog})")
    if result.ok:
        log(f"build ok: {profile.name}")
    return result
