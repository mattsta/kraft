"""The `kraft-release` command.

    kraft-release plan                 what a release of `source` would hold;
                                       every leak, by file and line
    kraft-release cut                  write the release commit to `branch`
                                       (refused while any leak stands)
    kraft-release verify               build the release commit's tree alone,
                                       its dependencies fetched from their
                                       public repositories, and run a level

`source`, `branch` and the stripped paths come from release.toml; --source
and --branch override them.  Nothing is pushed: `cut` prints the push.

Exit status: 0 done; 1 leaks, or a verify that did not pass; 2 usage or a
refused cut.
"""

from __future__ import annotations

import argparse
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time
from pathlib import Path

from kraft_release import config, history, release

PACKAGE_DIR = Path(__file__).resolve().parent
DEFAULT_REPO = PACKAGE_DIR.parents[3]  # tools/release/src/kraft_release -> repo


def log(msg: str) -> None:
    print(f"[kraft-release] {msg}", file=sys.stderr, flush=True)


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="kraft-release", description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--repo", type=Path, default=DEFAULT_REPO)
    p.add_argument("--config", type=Path, default=None,
                   help="release.toml (default: <repo>/release.toml)")
    sub = p.add_subparsers(dest="command", required=True)

    pl = sub.add_parser("plan", help="what a release would hold, and its leaks")
    pl.add_argument("--source", default=None)
    pl.add_argument("--list", action="store_true",
                    help="also list every stripped path")

    c = sub.add_parser("cut", help="write the release commit to the branch")
    c.add_argument("--source", default=None)
    c.add_argument("--branch", default=None)
    c.add_argument("--message", default=None,
                   help="commit message (default: release.toml's, with {date})")

    hc = sub.add_parser("history-check",
                        help="leaks in EVERY commit's public files and messages")
    hc.add_argument("--ref", action="append", default=None,
                    help="only history reachable from these (default: all refs)")
    hc.add_argument("--limit", type=int, default=60, help="hits to print")

    hs = sub.add_parser("history-scrub",
                        help="rewrite every commit to remove the leaks (filter-repo)")
    hs.add_argument("--backport", action="append", default=[], metavar="BASE..TIP",
                    help="a hand cleanup (repeatable): each block it changed that "
                         "held a leak is applied to every older version of the file")
    hs.add_argument("--bundle", type=Path, default=None,
                    help="backup of every ref (default: <repo>/build-release/"
                         "pre-scrub-<time>.bundle)")
    hs.add_argument("--messages", type=Path, action="append", default=[],
                    help="JSON {original commit id: new message} (repeatable); "
                         "other messages pass through [history] message_rules")
    hs.add_argument("--write", action="store_true",
                    help="rewrite (default: report what the rules would leave)")

    he = sub.add_parser("history-export",
                        help="every commit's message and files, as JSON, for a "
                             "message map")
    he.add_argument("out", type=Path)

    hr = sub.add_parser("history-remap",
                        help="rewrite commit ids in files after a history scrub")
    hr.add_argument("--map", type=Path, required=True,
                    help="the .commit-map history-scrub wrote")
    hr.add_argument("files", nargs="+", type=Path)

    v = sub.add_parser("verify", help="build and validate the release alone")
    v.add_argument("--branch", default=None)
    v.add_argument("--level", default="smoke")
    v.add_argument("--dir", type=Path, default=None,
                   help="where to export it (default: <repo>/build-release/<commit>)")
    return p


def cmd_plan(repo: Path, cfg: config.Config, args) -> int:
    p = release.plan(repo, cfg, args.source or cfg.source)
    print(f"source {p.source} ({p.commit[:12]}): {len(p.kept)} files "
          f"released, {len(p.stripped)} stripped")
    if args.list:
        for e in p.stripped:
            print(f"  stripped {e.path}")
    for s in cfg.strip:
        if any(config.Config(strip=(s,)).stripped(e.path) for e in p.stripped):
            continue
        print(f"  (strip rule {s!r} matches nothing in this source)")
    leaks = release.scan(repo, cfg, p)
    for leak in leaks:
        print(f"LEAK {leak}")
    print(f"{len(leaks)} leak(s)")
    return 1 if leaks else 0


def cmd_cut(repo: Path, cfg: config.Config, args) -> int:
    branch = args.branch or cfg.branch
    p = release.plan(repo, cfg, args.source or cfg.source)
    message = args.message or cfg.message.format(date=time.strftime("%Y-%m-%d"))
    result = release.cut(repo, cfg, p, branch, message)
    if not result.changed:
        print(f"{branch} already holds this release ({result.commit[:12]}); "
              "nothing written")
        return 0
    print(f"{branch} -> {result.commit[:12]} (one parentless commit, tree "
          f"{result.tree[:12]}; {len(p.kept)} files from {p.source} "
          f"{p.commit[:12]}, {len(p.stripped)} stripped)")
    if result.previous:
        print(f"  previous {branch}: {result.previous[:12]} "
              f"(restore: git branch -f {branch} {result.previous[:12]})")
    remote_tip = release.rev(repo, f"refs/remotes/{cfg.remote}/{branch}")
    lease = f"={branch}:{remote_tip}" if remote_tip else ""
    print("Push it when ready (kraft-release never pushes):")
    print(f"  git push --force-with-lease{lease} {cfg.remote} {branch}")
    return 0


def export(repo: Path, commit: str, dest: Path) -> None:
    """The commit's tree, written to `dest` (replaced if present)."""
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    archive = release.git(repo, "archive", "--format=tar", commit)
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(dest, filter="data")


def cmd_verify(repo: Path, cfg: config.Config, args) -> int:
    branch = args.branch or cfg.branch
    commit = release.rev(repo, f"refs/heads/{branch}")
    if commit is None:
        log(f"no branch {branch!r}; run `kraft-release cut` first")
        return 2
    if release.git(repo, "rev-list", "--count", commit).strip() != b"1":
        log(f"{branch} ({commit[:12]}) has history; a release is one "
            "parentless commit")
        return 1
    dest = (args.dir or repo / "build-release" / commit[:12]).resolve()
    log(f"exporting {branch} ({commit[:12]}) to {dest}")
    export(repo, commit, dest)
    present = [s for s in cfg.strip if (dest / s.rstrip("/")).exists()]
    if present:
        log(f"stripped paths present in the export: {present}")
        return 1
    # DEPS_MODE=remote: every dependency comes from its public repository,
    # as it does for anyone who clones the release.
    env = {k: v for k, v in os.environ.items() if k != "VIRTUAL_ENV"}
    env["DEPS_MODE"] = "remote"
    validate = ["uv", "run", "--project", str(dest / "tools" / "validate"),
                "kraft-validate", "--repo", str(dest)]
    for step in (["docs-check"], ["run", args.level]):
        log(f"verify: kraft-validate {' '.join(step)}")
        if subprocess.run([*validate, *step], env=env).returncode != 0:
            log(f"verify FAILED at kraft-validate {' '.join(step)} ({dest})")
            return 1
    log(f"verify passed: {branch} ({commit[:12]}) builds and passes "
        f"{args.level} on its own")
    return 0


def cmd_history_check(repo: Path, cfg: config.Config, args) -> int:
    hits, blobs, commits = history.check(repo, cfg, cfg.message_patterns,
                                         args.ref)
    for h in hits[:args.limit]:
        print(f"LEAK {h}")
    if len(hits) > args.limit:
        print(f"... and {len(hits) - args.limit} more")
    print(f"{len(hits)} leak(s) in {blobs} public blobs and {commits} commit "
          "messages")
    return 1 if hits else 0


def cmd_history_scrub(repo: Path, cfg: config.Config, args) -> int:
    ranges = []
    for spec in args.backport:
        base, sep, tip = spec.partition("..")
        if not sep or not base or not tip:
            log(f"--backport {spec!r}: expected BASE..TIP")
            return 2
        ranges.append((base, tip))
    rules = history.Rules(
        blocks=history.backport_blocks(repo, ranges, cfg.leak_patterns),
        line_rules=list(cfg.line_rules), message_rules=list(cfg.message_rules),
        leak_patterns=cfg.leak_patterns, exempt=cfg)
    nblocks = sum(len(v) for v in rules.blocks.values())
    print(f"backport: {nblocks} block(s) from {len(rules.blocks)} file(s); "
          f"{len(rules.line_rules)} line rule(s); "
          f"{len(rules.message_rules)} message rule(s)")
    pv = history.preview(repo, rules)
    print(f"preview: {pv.rewritten} historical blob(s) would change; "
          f"{len(pv.code_changed)} with a C code change")
    for where in pv.code_changed[:20]:
        print(f"  CODE CHANGE {where}")
    if pv.code_changed:
        log("refused: a rule would change C code, not only comments and literals")
        return 1
    if not args.write:
        print("(nothing rewritten; add --write, with every other writer of "
              "this repository stopped)")
        return 0
    if release.git(repo, "status", "--porcelain", "--untracked-files=no").strip():
        log("the working tree has uncommitted changes; commit or stash them first")
        return 2
    dest = (args.bundle or repo / "build-release" /
            f"pre-scrub-{time.strftime('%Y%m%dT%H%M%S')}.bundle").resolve()
    history.bundle(repo, dest)
    log(f"every ref bundled to {dest} (restore: git clone {dest})")
    remotes = {}
    for line in release.git(repo, "remote", "-v").decode().splitlines():
        name, url, kind = line.split()
        if kind == "(fetch)":
            remotes[name] = url
    messages = {}
    for path in args.messages:
        messages.update(json.loads(path.read_text()))
    if args.messages:
        print(f"messages: {len(messages)} replacement(s) from "
              f"{len(args.messages)} file(s)")
    history.scrub(repo, rules, cfg.history_remove, messages)
    for name, url in remotes.items():
        if release.git(repo, "remote", "get-url", name, check=False).strip() == b"":
            release.git(repo, "remote", "add", name, url)
    mapping = history.commit_map(repo)
    map_path = dest.with_suffix(".commit-map")
    map_path.write_text("".join(f"{o} {n}\n" for o, n in sorted(mapping.items())))
    print(f"rewritten: {len(mapping)} commit(s); old -> new in {map_path}")
    print("Next: kraft-release history-check (must report 0), then build and "
          "validate the tip.")
    return 0


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    repo = args.repo.resolve()
    try:
        cfg = config.load(args.config or repo / "release.toml")
        if args.command == "plan":
            return cmd_plan(repo, cfg, args)
        if args.command == "cut":
            return cmd_cut(repo, cfg, args)
        if args.command == "history-check":
            return cmd_history_check(repo, cfg, args)
        if args.command == "history-scrub":
            return cmd_history_scrub(repo, cfg, args)
        if args.command == "history-export":
            commits = history.export_messages(repo, cfg.history_remove)
            args.out.write_text(json.dumps(commits, indent=1) + "\n")
            kept = sum(1 for c in commits if not c["pruned"])
            print(f"{len(commits)} commit(s) written to {args.out}; {kept} survive "
                  f"the removal of {len(cfg.history_remove)} path(s)")
            return 0
        if args.command == "history-remap":
            mapping = dict(line.split() for line in args.map.read_text().splitlines()
                           if line.strip())
            for f in args.files:
                text, moved = history.remap_text(f.read_text(), mapping)
                f.write_text(text)
                print(f"{f}: {moved} commit id(s) remapped")
            return 0
        return cmd_verify(repo, cfg, args)
    except (release.ReleaseError, OSError) as e:
        log(str(e))
        return 2


if __name__ == "__main__":
    sys.exit(main())
