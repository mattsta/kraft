"""Named build profiles."""

from __future__ import annotations

import platform
from dataclasses import dataclass, field


@dataclass(frozen=True)
class Profile:
    name: str
    build_type: str
    cflags: tuple[str, ...] = ()
    # Runtime environment for every case run against this profile.
    env: dict[str, str] = field(default_factory=dict)


def _asan_env() -> dict[str, str]:
    # LeakSanitizer is supported on Linux only; asking for it elsewhere
    # aborts the process at startup.
    leaks = "1" if platform.system() == "Linux" else "0"
    return {
        "ASAN_OPTIONS": f"detect_leaks={leaks}:abort_on_error=1",
        "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
    }


SANITIZE_COMMON = ("-fno-omit-frame-pointer",)

PROFILES: dict[str, Profile] = {
    "debug": Profile("debug", "Debug"),
    "asan": Profile(
        "asan",
        "Debug",
        ("-fsanitize=address,undefined", *SANITIZE_COMMON),
        _asan_env(),
    ),
    "tsan": Profile(
        "tsan",
        "Debug",
        ("-fsanitize=thread", *SANITIZE_COMMON),
        {"TSAN_OPTIONS": "halt_on_error=1:second_deadlock_stack=1"},
    ),
    "release": Profile("release", "Release"),
}


def get(name: str) -> Profile:
    try:
        return PROFILES[name]
    except KeyError:
        raise KeyError(
            f"unknown profile {name!r} (one of: {', '.join(PROFILES)})"
        ) from None
